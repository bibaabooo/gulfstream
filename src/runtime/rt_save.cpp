// Game saves (XGameSave*, XGameSaveFiles*; provider 704c3f58..., interface 1bfff3af...): ours, files on this PC.
//
// The host's game saves are bound to the PC's Xbox account and sync with the cloud (and show their own dialogs for
// sync conflicts and space). Ours keeps the console's model on local files only, never any UI:
//   <data>\saves\<XUID in hex, or "machine" for a null user>\<configuration id>\
//       c.<name>.<hash>\manifest      one per container: name, display name, time, and per blob: name, size, file
//       c.<name>.<hash>\g<N>.<i>.blob the blob data of generation N
//       files\                        the folder of XGameSaveFiles
// - a provider per (user, configuration id); a quota of 256 MB per provider (the console's default; GULFSTREAM_SAVE_MB);
// - a container exists once an update was submitted to it; its blobs change only all together:
//   SubmitUpdate writes every new blob to a new file of the next generation (flushed), then the new manifest to
//   `manifest.tmp` (flushed), then renames it over `manifest` (MoveFileEx, replace, write-through) - the one step
//   that commits. A crash before the rename leaves the old manifest and the old blob files untouched; files that no
//   manifest names (a crashed update's) are removed the next time the container is updated or the provider opened;
// - limits as documented: update at most 16 MB in all (E_GS_UPDATE_TOO_BIG), one change per blob per update,
//   container names of [A-Za-z0-9_/] path and [A-Za-z0-9_.-] file part (no "..", not ending in "."), blob names
//   up to 64 bytes, quota (E_GS_QUOTA_EXCEEDED);
// - reads lay the blobs out as the SDK's samples size them: the XGameSaveBlob array, then each blob's data, then
//   each name (sum of sizeof(XGameSaveBlob) + size + name + 1), pointers into the title's own buffer;
// - *Async calls run on the title's queue's worker (DoWork) on the host's XAsync; *WithUi calls never show UI.
// XCL (read-only reference) keeps one folder per container with a file per blob and writes in place; here an update
// is one rename, so a save is never half-written, and nothing is rescanned per call (used bytes are kept).
#include "rt.h"
#include "xl.h"
#include "xlrt.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <XGameSave.h>
#include <XGameSaveFiles.h>

namespace rt {
namespace {

std::atomic<long> g_providers{0}, g_containers{0}, g_updates{0};
std::atomic<long> g_commits{0}, g_commit_failures{0}, g_reads{0}, g_bytes_written{0}, g_bytes_read{0}, g_orphans_removed{0};
std::atomic<bool> g_fail_before_rename{false};  // rt_test: simulate a crash between the temporary manifest and the rename

uint64_t quota_bytes() {
    static uint64_t q = [] {
        wchar_t mb[16];
        uint64_t v = 256;
        if (GetEnvironmentVariableW(L"GULFSTREAM_SAVE_MB", mb, 16)) v = wcstoull(mb, nullptr, 10);
        return v << 20;
    }();
    return q;
}

std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n ? n - 1 : 0, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

void make_folders(const std::wstring& path) {
    for (size_t at = path.find(L'\\', 3);; at = path.find(L'\\', at + 1)) {
        CreateDirectoryW(path.substr(0, at).c_str(), nullptr);
        if (at == std::wstring::npos) break;
    }
}

uint32_t fnv32(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) h = (h ^ c) * 16777619u;
    return h;
}

// The configuration id becomes one folder name: letters, digits, '-', '_' kept, everything else '_'.
std::string safe(const std::string& s) {
    std::string r;
    for (char c : s) r += (isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ? c : '_';
    return r.empty() ? "_" : r;
}

bool valid_container_name(const char* name) {
    if (!name) return false;
    size_t n = strlen(name);
    if (!n || n > GS_MAX_CONTAINER_NAME_SIZE - 1) return false;
    const char* slash = strrchr(name, '/');
    const char* file = slash ? slash + 1 : name;
    for (const char* p = name; p < file; p++)
        if (!(isalnum(static_cast<unsigned char>(*p)) || *p == '_' || *p == '/')) return false;
    if (!*file || file[strlen(file) - 1] == '.' || strstr(file, "..")) return false;
    for (const char* p = file; *p; p++)
        if (!(isalnum(static_cast<unsigned char>(*p)) || *p == '_' || *p == '.' || *p == '-')) return false;
    return true;
}

bool valid_blob_name(const char* name) {
    if (!name || !*name || strlen(name) > GS_MAX_BLOB_NAME_SIZE - 1) return false;
    for (const char* p = name; *p; p++)
        if (static_cast<unsigned char>(*p) < 0x20) return false;
    return true;
}

// --- one container on disk ----------------------------------------------------------------------------------------
struct BlobEntry {
    std::string name;
    uint32_t size = 0;
    std::string file;  // in the container's folder
};

struct Manifest {
    bool exists = false;
    std::string name, display;
    uint64_t generation = 0;
    int64_t modified = 0;  // time_t
    std::vector<BlobEntry> blobs;
    uint64_t total() const {
        uint64_t t = 0;
        for (const BlobEntry& b : blobs) t += b.size;
        return t;
    }
};

// manifest (UTF-8 text):
//   gulfstream-save 1
//   name <container name>
//   display <display name>
//   generation <N>
//   modified <time_t>
//   blob <size> <file> <blob name to the end of the line>
bool read_manifest(const std::wstring& folder, Manifest* m) {
    *m = Manifest{};
    HANDLE f = CreateFileW((folder + L"\\manifest").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    std::string text(size_t(size.QuadPart), '\0');
    DWORD got = 0;
    BOOL ok = ReadFile(f, text.data(), DWORD(text.size()), &got, nullptr);
    CloseHandle(f);
    if (!ok || got != text.size() || text.compare(0, 14, "gulfstream-save 1\n") != 0) return false;
    size_t at = 14;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        auto rest = [&](size_t n) { return line.size() > n ? line.substr(n) : std::string(); };
        if (!line.compare(0, 5, "name ")) m->name = rest(5);
        else if (!line.compare(0, 8, "display ")) m->display = rest(8);
        else if (!line.compare(0, 11, "generation ")) m->generation = strtoull(rest(11).c_str(), nullptr, 10);
        else if (!line.compare(0, 9, "modified ")) m->modified = _strtoi64(rest(9).c_str(), nullptr, 10);
        else if (!line.compare(0, 5, "blob ")) {
            BlobEntry b;
            size_t s1 = line.find(' ', 5), s2 = s1 == std::string::npos ? s1 : line.find(' ', s1 + 1);
            if (s2 == std::string::npos) return false;
            b.size = uint32_t(strtoul(line.substr(5, s1 - 5).c_str(), nullptr, 10));
            b.file = line.substr(s1 + 1, s2 - s1 - 1);
            b.name = line.substr(s2 + 1);
            m->blobs.push_back(std::move(b));
        }
    }
    m->exists = !m->name.empty();
    return m->exists;
}

bool write_file(const std::wstring& path, const void* data, size_t size) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    BOOL ok = size ? WriteFile(f, data, DWORD(size), &put, nullptr) && put == size : TRUE;
    ok = ok && FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok) DeleteFileW(path.c_str());
    return ok != FALSE;
}

bool read_file(const std::wstring& path, void* data, uint32_t size) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    BOOL ok = size ? ReadFile(f, data, size, &got, nullptr) && got == size : TRUE;
    CloseHandle(f);
    return ok != FALSE;
}

// Files of a container's folder that its manifest does not name: a crashed update's, or replaced generations.
void remove_orphans(const std::wstring& folder, const Manifest& m) {
    WIN32_FIND_DATAW f;
    HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = f.cFileName;
        if (name == L"manifest") continue;
        bool named = false;
        for (const BlobEntry& b : m.blobs) named = named || widen(b.file) == name;
        if (!named) {
            DeleteFileW((folder + L"\\" + name).c_str());
            ++g_orphans_removed;
        }
    } while (FindNextFileW(find, &f));
    FindClose(find);
}

// --- handles ------------------------------------------------------------------------------------------------------
struct Provider {
    uint32_t magic = 0x56505358;  // 'XSPV'
    std::wstring root;            // ...\saves\<user>\<config>
    std::string config;
    uint64_t user = 0;            // XUID, 0: the machine's storage (null user)
    std::mutex mutex;             // every change and read of this provider's files
    uint64_t used = 0;            // bytes of all blobs of all containers
    std::atomic<long> refs{1};    // the title's handle + its open containers
    bool closed = false;

    std::wstring folder_of(const std::string& name) const {
        std::string enc = name;
        std::replace(enc.begin(), enc.end(), '/', '~');
        if (enc.size() > 200) enc.resize(200);  // a folder name has at most 255 characters; the hash keeps it unique
        char hash[16];
        sprintf_s(hash, ".%08x", fnv32(name));
        return root + L"\\c." + widen(enc) + widen(hash);
    }
};

struct Container {
    uint32_t magic = 0x4E435358;  // 'XSCN'
    Provider* provider;
    std::string name;
};

struct Change {
    std::string blob;
    bool remove = false;
    std::vector<uint8_t> data;
};

struct Update {
    uint32_t magic = 0x50555358;  // 'XSUP'
    Container* container;
    std::string display;
    std::vector<Change> changes;
    uint64_t bytes = 0;
    std::mutex mutex;
};

void release(Provider* p) {
    if (--p->refs == 0) {
        delete p;
        --g_providers;
    }
}

Provider* provider_of(XGameSaveProviderHandle h) {
    auto p = reinterpret_cast<Provider*>(h);
    return p && p->magic == 0x56505358 ? p : nullptr;
}
Container* container_of(XGameSaveContainerHandle h) {
    auto c = reinterpret_cast<Container*>(h);
    return c && c->magic == 0x4E435358 ? c : nullptr;
}
Update* update_of(XGameSaveUpdateHandle h) {
    auto u = reinterpret_cast<Update*>(h);
    return u && u->magic == 0x50555358 ? u : nullptr;
}

std::wstring user_root(XUserHandle user, HRESULT* hr) {
    *hr = S_OK;
    if (user && !is_our_user(user)) {
        *hr = E_INVALIDARG;
        return {};
    }
    wchar_t who[32];
    if (user) swprintf_s(who, L"%016llX", user_xuid());
    else lstrcpyW(who, L"machine");
    return std::wstring(XlrtFolder(1)) + L"\\saves\\" + who;
}

HRESULT open_provider(XUserHandle user, const char* config, XGameSaveProviderHandle* out) {
    if (out) *out = nullptr;
    if (!out || !config) return E_INVALIDARG;
    if (!*config) return E_GS_NO_SERVICE_CONFIGURATION;
    HRESULT hr;
    std::wstring root = user_root(user, &hr);
    if (FAILED(hr)) return hr;
    auto p = new Provider;
    // Long-path form: a container name may be 255 characters, more than MAX_PATH allows below the data folder.
    p->root = (root.size() > 2 && root[1] == L':' ? L"\\\\?\\" : L"") + root + L"\\" + widen(safe(config));
    p->config = config;
    p->user = user ? user_xuid() : 0;
    make_folders(p->root);
    // Used bytes, and what a crashed update left behind.
    WIN32_FIND_DATAW f;
    HANDLE find = FindFirstFileW((p->root + L"\\c.*").c_str(), &f);
    unsigned containers = 0;
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            std::wstring folder = p->root + L"\\" + f.cFileName;
            Manifest m;
            if (read_manifest(folder, &m)) {
                p->used += m.total();
                containers++;
            }
            remove_orphans(folder, m);
        } while (FindNextFileW(find, &f));
        FindClose(find);
    }
    ++g_providers;
    static std::atomic<long> said{0};
    if (said++ < 4)
        xl::log("runtime: XGameSaveInitializeProvider (ours) for %s, configuration '%s': %u containers, %llu of %llu bytes used, folder '%ls'",
                user ? "our user" : "the machine (null user)", config, containers, p->used, quota_bytes(), p->root.c_str());
    *out = reinterpret_cast<XGameSaveProviderHandle>(p);
    return S_OK;
}

void each_container(Provider* p, const char* prefix, bool exact, void* context, XGameSaveContainerInfoCallback* cb) {
    WIN32_FIND_DATAW f;
    HANDLE find = FindFirstFileW((p->root + L"\\c.*").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return;
    std::vector<Manifest> found;
    do {
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        Manifest m;
        if (!read_manifest(p->root + L"\\" + f.cFileName, &m)) continue;
        if (prefix && (exact ? m.name != prefix : m.name.compare(0, strlen(prefix), prefix) != 0)) continue;
        found.push_back(std::move(m));
    } while (FindNextFileW(find, &f));
    FindClose(find);
    std::sort(found.begin(), found.end(), [](const Manifest& a, const Manifest& b) { return a.name < b.name; });
    for (const Manifest& m : found) {
        XGameSaveContainerInfo info{};
        info.name = m.name.c_str();
        info.displayName = m.display.c_str();
        info.blobCount = uint32_t(m.blobs.size());
        info.totalSize = m.total();
        info.lastModifiedTime = time_t(m.modified);
        info.needsSync = false;
        if (!cb(&info, context)) break;
    }
}

// A read: the blobs asked for (all when names is null or count 0), laid out into one buffer.
struct ReadPlan {
    std::vector<BlobEntry> blobs;
    std::wstring folder;
    size_t size = 0;
};

HRESULT plan_read(Container* c, const char** names, uint32_t count, ReadPlan* plan) {
    Provider* p = c->provider;
    plan->folder = p->folder_of(c->name);
    Manifest m;
    read_manifest(plan->folder, &m);
    if (!names || !count) {
        plan->blobs = m.blobs;
    } else {
        for (uint32_t i = 0; i < count; i++) {
            if (!names[i]) return E_INVALIDARG;
            auto it = std::find_if(m.blobs.begin(), m.blobs.end(), [&](const BlobEntry& b) { return b.name == names[i]; });
            if (it == m.blobs.end()) return E_GS_BLOB_NOT_FOUND;
            plan->blobs.push_back(*it);
        }
    }
    for (const BlobEntry& b : plan->blobs) plan->size += sizeof(XGameSaveBlob) + b.size + b.name.size() + 1;
    return S_OK;
}

// Lays the plan out into `out` (plan.size bytes): the array, then the data of each, then the names.
HRESULT fill_read(const ReadPlan& plan, XGameSaveBlob* out) {
    uint8_t* cursor = reinterpret_cast<uint8_t*>(out + plan.blobs.size());
    for (size_t i = 0; i < plan.blobs.size(); i++) {
        const BlobEntry& b = plan.blobs[i];
        out[i].info.size = b.size;
        out[i].data = cursor;
        if (!read_file(plan.folder + L"\\" + widen(b.file), cursor, b.size)) return E_FAIL;
        cursor += b.size;
        g_bytes_read += b.size;
    }
    for (size_t i = 0; i < plan.blobs.size(); i++) {
        const std::string& n = plan.blobs[i].name;
        memcpy(cursor, n.c_str(), n.size() + 1);
        out[i].info.name = reinterpret_cast<const char*>(cursor);
        cursor += n.size() + 1;
    }
    ++g_reads;
    return S_OK;
}

HRESULT commit(Update* u) {
    Container* c = u->container;
    Provider* p = c->provider;
    std::lock_guard lock(p->mutex);
    if (u->bytes > GS_MAX_BLOB_SIZE) return E_GS_UPDATE_TOO_BIG;
    std::wstring folder = p->folder_of(c->name);
    Manifest old;
    read_manifest(folder, &old);
    Manifest next = old;
    next.name = c->name;
    if (!u->display.empty() || !old.exists) next.display = u->display;
    next.generation = old.generation + 1;
    next.modified = int64_t(time(nullptr));
    for (const Change& ch : u->changes) {
        auto it = std::find_if(next.blobs.begin(), next.blobs.end(), [&](const BlobEntry& b) { return b.name == ch.blob; });
        if (ch.remove) {
            if (it != next.blobs.end()) next.blobs.erase(it);
            continue;
        }
        BlobEntry b;
        b.name = ch.blob;
        b.size = uint32_t(ch.data.size());
        char file[48];
        sprintf_s(file, "g%llu.%zu.blob", next.generation, size_t(&ch - u->changes.data()));
        b.file = file;
        if (it != next.blobs.end()) *it = b;
        else next.blobs.push_back(b);
    }
    uint64_t used = p->used - old.total() + next.total();
    if (used > quota_bytes()) return E_GS_QUOTA_EXCEEDED;
    make_folders(folder);
    // 1. the new blobs, each in a file of the new generation
    for (const Change& ch : u->changes) {
        if (ch.remove) continue;
        char file[48];
        sprintf_s(file, "g%llu.%zu.blob", next.generation, size_t(&ch - u->changes.data()));
        if (!write_file(folder + L"\\" + widen(file), ch.data.data(), ch.data.size())) {
            ++g_commit_failures;
            ULARGE_INTEGER free_bytes{};
            GetDiskFreeSpaceExW(p->root.c_str(), &free_bytes, nullptr, nullptr);
            return free_bytes.QuadPart < ch.data.size() ? E_GS_OUT_OF_LOCAL_STORAGE : HRESULT_FROM_WIN32(GetLastError());
        }
        g_bytes_written += long(ch.data.size());
    }
    // 2. the new manifest beside the old one
    std::string text = "gulfstream-save 1\nname " + next.name + "\ndisplay " + next.display + "\ngeneration " + std::to_string(next.generation) +
                       "\nmodified " + std::to_string(next.modified) + "\n";
    for (const BlobEntry& b : next.blobs) text += "blob " + std::to_string(b.size) + " " + b.file + " " + b.name + "\n";
    std::wstring tmp = folder + L"\\manifest.tmp", final_path = folder + L"\\manifest";
    if (!write_file(tmp, text.data(), text.size())) {
        ++g_commit_failures;
        return HRESULT_FROM_WIN32(GetLastError());
    }
    if (g_fail_before_rename) {
        ++g_commit_failures;
        return E_FAIL;  // the test's "crash": new blob files and manifest.tmp stay, the old manifest is untouched
    }
    // 3. the commit: one rename
    if (!MoveFileExW(tmp.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ++g_commit_failures;
        return HRESULT_FROM_WIN32(GetLastError());
    }
    p->used = used;
    ++g_commits;
    remove_orphans(folder, next);  // the replaced generation's files
    if (next.blobs.empty()) {
        // An update that deleted every blob leaves an empty container, as on the console (it still exists).
    }
    return S_OK;
}

HRESULT delete_container(Provider* p, const char* name) {
    if (!valid_container_name(name)) return E_GS_INVALID_CONTAINER_NAME;
    std::lock_guard lock(p->mutex);
    std::wstring folder = p->folder_of(name);
    Manifest m;
    if (!read_manifest(folder, &m)) return S_OK;  // nothing there
    // The manifest goes first: from that moment the container does not exist, whatever is left of its files.
    if (!DeleteFileW((folder + L"\\manifest").c_str())) return HRESULT_FROM_WIN32(GetLastError());
    p->used -= (std::min)(p->used, m.total());
    remove_orphans(folder, Manifest{});
    RemoveDirectoryW(folder.c_str());
    return S_OK;
}

uint64_t folder_bytes(const std::wstring& folder) {
    uint64_t sum = 0;
    WIN32_FIND_DATAW f;
    HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &f);
    if (find == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..")) continue;
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) sum += folder_bytes(folder + L"\\" + f.cFileName);
        else sum += (uint64_t(f.nFileSizeHigh) << 32) | f.nFileSizeLow;
    } while (FindNextFileW(find, &f));
    FindClose(find);
    return sum;
}

std::wstring files_folder(XUserHandle user, const char* config, HRESULT* hr) {
    std::wstring root = user_root(user, hr);
    if (FAILED(*hr)) return {};
    if (!config || !*config) {
        *hr = E_GS_NO_SERVICE_CONFIGURATION;
        return {};
    }
    return root + L"\\" + widen(safe(config)) + L"\\files";
}

char kIdInit, kIdQuota, kIdDelete, kIdRead, kIdSubmit, kIdFolder;

// --- async work -----------------------------------------------------------------------------------------------------
struct InitWork final : Work {
    XUserHandle user;
    std::string config;
    XGameSaveProviderHandle handle = nullptr;
    bool given = false;
    InitWork(XUserHandle u, const char* c) : user(u), config(c ? c : "") {}
    ~InitWork() override {
        if (handle && !given) release(provider_of(handle));  // the title never took it
    }
    HRESULT run(size_t* size) override {
        *size = sizeof(XGameSaveProviderHandle);
        return open_provider(user, config.c_str(), &handle);
    }
    void result(void* buffer, size_t size) override {
        if (buffer && size >= sizeof handle) {
            memcpy(buffer, &handle, sizeof handle);
            given = true;
        }
    }
};

struct QuotaWork final : Work {
    Provider* p;
    int64_t remaining = 0;
    explicit QuotaWork(Provider* provider) : p(provider) { ++p->refs; }
    ~QuotaWork() override { release(p); }
    HRESULT run(size_t* size) override {
        std::lock_guard lock(p->mutex);
        remaining = int64_t(quota_bytes() - (std::min)(quota_bytes(), p->used));
        *size = sizeof remaining;
        return S_OK;
    }
    void result(void* buffer, size_t size) override {
        if (buffer && size >= sizeof remaining) memcpy(buffer, &remaining, sizeof remaining);
    }
};

struct DeleteWork final : Work {
    Provider* p;
    std::string name;
    DeleteWork(Provider* provider, const char* n) : p(provider), name(n ? n : "") { ++p->refs; }
    ~DeleteWork() override { release(p); }
    HRESULT run(size_t* size) override {
        *size = 0;
        return delete_container(p, name.c_str());
    }
};

// The work owns a copy of the container (provider reference + name), never the title's handle: the title may close
// the container before the async block's cleanup deletes this work (measured 2026-11-30: ~ReadWork read the provider
// through a freed Container and decremented a reference count inside a freed heap block, title exit 0xc0000005 and,
// under the debugger, "HEAP: Free Heap block modified after it was freed").
struct ReadWork final : Work {
    Container own;
    Container* c = &own;
    std::vector<std::string> names;
    bool all;
    ReadPlan plan;
    ReadWork(Container* container, const char** n, uint32_t count)
        : own{0x4E435358, container->provider, container->name}, all(!n || !count) {
        ++own.provider->refs;
        if (!all)
            for (uint32_t i = 0; i < count; i++) names.push_back(n[i] ? n[i] : "");
    }
    ReadWork(const ReadWork&) = delete;
    ReadWork& operator=(const ReadWork&) = delete;
    ~ReadWork() override { release(own.provider); }
    HRESULT run(size_t* size) override {
        std::vector<const char*> list;
        for (const std::string& s : names) list.push_back(s.c_str());
        std::lock_guard lock(c->provider->mutex);
        HRESULT hr = plan_read(c, all ? nullptr : list.data(), uint32_t(list.size()), &plan);
        *size = plan.size;
        return hr;
    }
    void result(void* buffer, size_t size) override {
        if (!buffer || size < plan.size) return;
        std::lock_guard lock(c->provider->mutex);
        fill_read(plan, static_cast<XGameSaveBlob*>(buffer));
    }
};

struct SubmitWork final : Work {
    Update* u;    // the title's update handle: valid until the operation completes (run), not until cleanup
    Provider* p;  // what the destructor releases, taken at the call (the same rule as ReadWork)
    explicit SubmitWork(Update* update) : u(update), p(update->container->provider) { ++p->refs; }
    ~SubmitWork() override { release(p); }
    HRESULT run(size_t* size) override {
        *size = 0;
        std::lock_guard lock(u->mutex);
        return commit(u);
    }
};

struct FolderWork final : Work {
    std::string folder;
    HRESULT hr;
    FolderWork(XUserHandle user, const char* config) {
        std::wstring w = files_folder(user, config, &hr);
        if (SUCCEEDED(hr)) {
            make_folders(w);
            folder = narrow(w);
        }
    }
    HRESULT run(size_t* size) override {
        *size = folder.size() + 1;
        return hr;
    }
    void result(void* buffer, size_t size) override {
        if (buffer && size >= folder.size() + 1) memcpy(buffer, folder.c_str(), folder.size() + 1);
    }
};

// --- the interface: slots 3..32 ---------------------------------------------------------------------------------------
class Saves {
public:
    virtual HRESULT QueryInterface(REFIID, void** out) {
        *out = this;
        return S_OK;
    }
    virtual ULONG AddRef() { return 2; }
    virtual ULONG Release() { return 1; }
    // 3
    virtual HRESULT InitializeProvider(XUserHandle user, const char* config, bool, XGameSaveProviderHandle* out) {
        return open_provider(user, config, out);
    }
    virtual HRESULT InitializeProviderAsync(XUserHandle user, const char* config, bool, XAsyncBlock* async) {
        if (user && !is_our_user(user)) return E_INVALIDARG;
        if (!config) return E_INVALIDARG;
        return async_run(async, &kIdInit, "XGameSaveInitializeProviderAsync", new InitWork(user, config));
    }
    virtual HRESULT InitializeProviderResult(XAsyncBlock* async, XGameSaveProviderHandle* out) {
        if (!out) return E_INVALIDARG;
        *out = nullptr;
        return async_get_result(async, &kIdInit, sizeof *out, out, nullptr);
    }
    virtual void CloseProvider(XGameSaveProviderHandle h) {
        Provider* p = provider_of(h);
        if (!p || p->closed) return;
        p->closed = true;
        release(p);
    }
    // 7
    virtual HRESULT GetRemainingQuota(XGameSaveProviderHandle h, int64_t* remaining) {
        Provider* p = provider_of(h);
        if (!p || !remaining) return E_INVALIDARG;
        std::lock_guard lock(p->mutex);
        *remaining = int64_t(quota_bytes() - (std::min)(quota_bytes(), p->used));
        return S_OK;
    }
    virtual HRESULT GetRemainingQuotaAsync(XGameSaveProviderHandle h, XAsyncBlock* async) {
        Provider* p = provider_of(h);
        if (!p) return E_INVALIDARG;
        return async_run(async, &kIdQuota, "XGameSaveGetRemainingQuotaAsync", new QuotaWork(p));
    }
    virtual HRESULT GetRemainingQuotaResult(XAsyncBlock* async, int64_t* remaining) {
        if (!remaining) return E_INVALIDARG;
        return async_get_result(async, &kIdQuota, sizeof *remaining, remaining, nullptr);
    }
    // 10
    virtual HRESULT DeleteContainer(XGameSaveProviderHandle h, const char* name) {
        Provider* p = provider_of(h);
        return p ? delete_container(p, name) : E_INVALIDARG;
    }
    virtual HRESULT DeleteContainerAsync(XGameSaveProviderHandle h, const char* name, XAsyncBlock* async) {
        Provider* p = provider_of(h);
        if (!p) return E_INVALIDARG;
        if (!valid_container_name(name)) return E_GS_INVALID_CONTAINER_NAME;
        return async_run(async, &kIdDelete, "XGameSaveDeleteContainerAsync", new DeleteWork(p, name));
    }
    virtual HRESULT DeleteContainerResult(XAsyncBlock* async) { return async_get_result(async, &kIdDelete, 0, nullptr, nullptr); }
    // 13
    virtual HRESULT GetContainerInfo(XGameSaveProviderHandle h, const char* name, void* context, XGameSaveContainerInfoCallback* cb) {
        Provider* p = provider_of(h);
        if (!p || !cb) return E_INVALIDARG;
        if (!valid_container_name(name)) return E_GS_INVALID_CONTAINER_NAME;
        std::lock_guard lock(p->mutex);
        // One folder by name (no scan): exactly that container, if it exists.
        Manifest m;
        if (read_manifest(p->folder_of(name), &m) && m.name == name) {
            XGameSaveContainerInfo info{m.name.c_str(), m.display.c_str(), uint32_t(m.blobs.size()), m.total(), time_t(m.modified), false};
            cb(&info, context);
        }
        return S_OK;
    }
    virtual HRESULT EnumerateContainerInfo(XGameSaveProviderHandle h, void* context, XGameSaveContainerInfoCallback* cb) {
        Provider* p = provider_of(h);
        if (!p || !cb) return E_INVALIDARG;
        std::lock_guard lock(p->mutex);
        each_container(p, nullptr, false, context, cb);
        return S_OK;
    }
    virtual HRESULT EnumerateContainerInfoByName(XGameSaveProviderHandle h, const char* prefix, void* context, XGameSaveContainerInfoCallback* cb) {
        Provider* p = provider_of(h);
        if (!p || !cb) return E_INVALIDARG;
        std::lock_guard lock(p->mutex);
        each_container(p, prefix && *prefix ? prefix : nullptr, false, context, cb);
        return S_OK;
    }
    // 16
    virtual HRESULT CreateContainer(XGameSaveProviderHandle h, const char* name, XGameSaveContainerHandle* out) {
        if (out) *out = nullptr;
        Provider* p = provider_of(h);
        if (!p || !out) return E_INVALIDARG;
        if (!valid_container_name(name)) return E_GS_INVALID_CONTAINER_NAME;
        auto c = new Container{0x4E435358, p, name};
        ++p->refs;
        ++g_containers;
        *out = reinterpret_cast<XGameSaveContainerHandle>(c);
        return S_OK;
    }
    virtual void CloseContainer(XGameSaveContainerHandle h) {
        Container* c = container_of(h);
        if (!c) return;
        c->magic = 0;
        release(c->provider);
        delete c;
        --g_containers;
    }
    // 18
    virtual HRESULT EnumerateBlobInfo(XGameSaveContainerHandle h, void* context, XGameSaveBlobInfoCallback* cb) {
        return EnumerateBlobInfoByName(h, nullptr, context, cb);
    }
    virtual HRESULT EnumerateBlobInfoByName(XGameSaveContainerHandle h, const char* prefix, void* context, XGameSaveBlobInfoCallback* cb) {
        Container* c = container_of(h);
        if (!c || !cb) return E_INVALIDARG;
        Manifest m;
        {
            std::lock_guard lock(c->provider->mutex);
            read_manifest(c->provider->folder_of(c->name), &m);
        }
        for (const BlobEntry& b : m.blobs) {
            if (prefix && b.name.compare(0, strlen(prefix), prefix) != 0) continue;
            XGameSaveBlobInfo info{b.name.c_str(), b.size};
            if (!cb(&info, context)) break;
        }
        return S_OK;
    }
    // 20
    virtual HRESULT ReadBlobData(XGameSaveContainerHandle h, const char** names, uint32_t* count, size_t size, XGameSaveBlob* out) {
        Container* c = container_of(h);
        if (!c || !count) return E_INVALIDARG;
        std::lock_guard lock(c->provider->mutex);
        ReadPlan plan;
        HRESULT hr = plan_read(c, names, *count, &plan);
        if (FAILED(hr)) return hr;
        if (size < plan.size || (plan.size && !out)) return E_GS_PROVIDED_BUFFER_TOO_SMALL;
        hr = fill_read(plan, out);
        if (SUCCEEDED(hr)) *count = uint32_t(plan.blobs.size());
        return hr;
    }
    virtual HRESULT ReadBlobDataAsync(XGameSaveContainerHandle h, const char** names, uint32_t count, XAsyncBlock* async) {
        Container* c = container_of(h);
        if (!c) return E_INVALIDARG;
        return async_run(async, &kIdRead, "XGameSaveReadBlobDataAsync", new ReadWork(c, names, count));
    }
    virtual HRESULT ReadBlobDataResult(XAsyncBlock* async, size_t size, XGameSaveBlob* out, uint32_t* count) {
        if (!count) return E_INVALIDARG;
        *count = 0;
        size_t needed = 0;
        HRESULT hr = async_get_result_size(async, &needed);
        if (FAILED(hr)) return hr;
        if (size < needed || (needed && !out)) return E_GS_PROVIDED_BUFFER_TOO_SMALL;
        size_t used = 0;
        hr = async_get_result(async, &kIdRead, size, out, &used);
        // The array comes first and the first blob's data right after it: that gives the count.
        if (SUCCEEDED(hr) && used) *count = uint32_t((out[0].data - reinterpret_cast<uint8_t*>(out)) / sizeof(XGameSaveBlob));
        return hr;
    }
    // 23
    virtual HRESULT CreateUpdate(XGameSaveContainerHandle h, const char* display, XGameSaveUpdateHandle* out) {
        if (out) *out = nullptr;
        Container* c = container_of(h);
        if (!c || !out) return E_INVALIDARG;
        if (display && strlen(display) > GS_MAX_CONTAINER_DISPLAY_NAME_SIZE - 1) return E_INVALIDARG;
        auto u = new Update;
        u->container = c;
        u->display = display ? display : "";
        ++g_updates;
        *out = reinterpret_cast<XGameSaveUpdateHandle>(u);
        return S_OK;
    }
    virtual void CloseUpdate(XGameSaveUpdateHandle h) {
        Update* u = update_of(h);
        if (!u) return;
        u->magic = 0;
        delete u;
        --g_updates;
    }
    virtual HRESULT SubmitBlobWrite(XGameSaveUpdateHandle h, const char* blob, const uint8_t* data, size_t size) {
        Update* u = update_of(h);
        if (!u || !valid_blob_name(blob) || (size && !data)) return E_INVALIDARG;
        if (size > GS_MAX_BLOB_SIZE) return E_GS_UPDATE_TOO_BIG;
        std::lock_guard lock(u->mutex);
        for (const Change& ch : u->changes)
            if (ch.blob == blob) return E_INVALIDARG;  // documented: one modification or deletion per blob in an update
        if (u->bytes + size > GS_MAX_BLOB_SIZE) return E_GS_UPDATE_TOO_BIG;
        u->changes.push_back({blob, false, std::vector<uint8_t>(data, data + size)});
        u->bytes += size;
        return S_OK;
    }
    virtual HRESULT SubmitBlobDelete(XGameSaveUpdateHandle h, const char* blob) {
        Update* u = update_of(h);
        if (!u || !valid_blob_name(blob)) return E_INVALIDARG;
        std::lock_guard lock(u->mutex);
        for (const Change& ch : u->changes)
            if (ch.blob == blob) return E_INVALIDARG;
        u->changes.push_back({blob, true, {}});
        return S_OK;
    }
    // 27
    virtual HRESULT SubmitUpdate(XGameSaveUpdateHandle h) {
        Update* u = update_of(h);
        if (!u) return E_INVALIDARG;
        std::lock_guard lock(u->mutex);
        return commit(u);
    }
    virtual HRESULT SubmitUpdateAsync(XGameSaveUpdateHandle h, XAsyncBlock* async) {
        Update* u = update_of(h);
        if (!u) return E_INVALIDARG;
        return async_run(async, &kIdSubmit, "XGameSaveSubmitUpdateAsync", new SubmitWork(u));
    }
    virtual HRESULT SubmitUpdateResult(XAsyncBlock* async) { return async_get_result(async, &kIdSubmit, 0, nullptr, nullptr); }
    // 30: XGameSaveFiles
    virtual HRESULT FilesGetFolderWithUiAsync(XUserHandle user, const char* config, XAsyncBlock* async) {
        auto w = new FolderWork(user, config);
        static std::atomic<long> said{0};
        if (said++ < 2) xl::log("runtime: XGameSaveFilesGetFolderWithUiAsync (ours, no UI) -> '%s' (%#lx)", w->folder.c_str(), w->hr);
        return async_now(async, &kIdFolder, "XGameSaveFilesGetFolderWithUiAsync", w);
    }
    virtual HRESULT FilesGetFolderWithUiResult(XAsyncBlock* async, size_t size, char* folder) {
        size_t needed = 0;
        HRESULT hr = async_get_result_size(async, &needed);
        if (FAILED(hr)) return hr;
        if (!folder || size < needed) return E_GS_PROVIDED_BUFFER_TOO_SMALL;
        return async_get_result(async, &kIdFolder, size, folder, nullptr);
    }
    virtual HRESULT FilesGetRemainingQuota(XUserHandle user, const char* config, int64_t* remaining) {
        if (!remaining) return E_INVALIDARG;
        HRESULT hr;
        std::wstring folder = files_folder(user, config, &hr);
        if (FAILED(hr)) return hr;
        uint64_t used = folder_bytes(folder);
        *remaining = int64_t(quota_bytes() - (std::min)(quota_bytes(), used));
        return S_OK;
    }
};

Saves g_saves;
constexpr GUID kProvider = {0x704c3f58, 0xe629, 0x4cc2, {0xb1, 0x97, 0x30, 0x51, 0x1b, 0x99, 0x6f, 0xe2}};
constexpr GUID kSaves = {0x1bfff3af, 0xf14a, 0x40a3, {0x8e, 0x35, 0x9a, 0xda, 0x90, 0x65, 0x93, 0xf9}};

}  // namespace

void* save_interface(const GUID& provider, const GUID& iid, bool* family) {
    *family = !memcmp(&provider, &kProvider, sizeof(GUID));
    // ab4ae4fb... (PFXGameSave*, the PlayFab cloud saves, slots 33..49) is of this family and stays refused.
    return *family && !memcmp(&iid, &kSaves, sizeof(GUID)) ? &g_saves : nullptr;
}

long save_handles_open() { return g_providers.load() + g_containers.load() + g_updates.load(); }
void save_test_fail_before_rename(bool on) { g_fail_before_rename = on; }

void save_summary() {
    xl::log("runtime: saves (ours): %ld commits (%ld failed), %ld reads, %ld bytes written, %ld read, %ld leftover files removed; open: %ld providers, "
            "%ld containers, %ld updates",
            g_commits.load(), g_commit_failures.load(), g_reads.load(), g_bytes_written.load(), g_bytes_read.load(), g_orphans_removed.load(),
            g_providers.load(), g_containers.load(), g_updates.load());
}

}  // namespace rt
