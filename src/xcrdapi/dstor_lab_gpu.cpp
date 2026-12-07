// dstor_lab gdeflate: would a transcoded cache pay off? The title's zlib streams (as a game run listed them) are
// inflated with our decoder, encoded to GDeflate with the PC DirectStorage codec (dstorage.dll of the public SDK in
// C:\gulfstream-work\sdk, loaded at run time), written as ONE sample cache file outside the tree
// (C:\gulfstream-work\cache\dstor-sample), and read back through the PC DirectStorage runtime:
//   - file -> GPU buffer with GPU decompression (what a cache would do for GPU destinations),
//   - memory -> GPU buffer (decompression alone, no drive),
//   - file -> memory (the runtime's CPU decompression for CPU destinations),
// against our inflate of the original zlib streams. Prints ratio, encode cost, throughput, process CPU per MiB.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dstorage.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include "inflate.h"

namespace {
double g_freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return double(f.QuadPart);
}();
double now_s() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / g_freq;
}
double cpu_s() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto v = [](FILETIME f) { return double(uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 1e7; };
    return v(k) + v(u);
}
const char* arg(int argc, char** argv, const char* name, const char* fallback) {
    for (int i = 0; i + 1 < argc; ++i)
        if (!strcmp(argv[i], name)) return argv[i + 1];
    return fallback;
}

struct ZReq {
    std::wstring file;
    uint64_t offset;
    uint32_t src, dst, cls;
};
std::vector<ZReq> load(const char* path, const std::wstring& game) {
    std::vector<ZReq> out;
    std::map<int, std::wstring> files;
    FILE* f = fopen(path, "r");
    if (!f) return out;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "# file ", 7)) {
            int id = atoi(line + 7);
            std::string n(strchr(line + 7, ' ') + 1);
            while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
            if (n.rfind("G:\\", 0) == 0) n = n.substr(3);
            if (n.rfind(".\\", 0) == 0) n = n.substr(2);
            files[id] = game + L"\\" + std::wstring(n.begin(), n.end());
            continue;
        }
        if (line[0] == '#' || !strncmp(line, "enq_us", 6)) continue;
        double t[5];
        unsigned q, file, src, inter, dst, cls, place, direct, worker, hr;
        unsigned long long off, opt;
        if (sscanf(line, "%lf,%lf,%lf,%lf,%lf,%u,%u,%llu,%u,%u,%u,%llx,%u,%u,%u,%u,%x", &t[0], &t[1], &t[2], &t[3], &t[4], &q, &file, &off,
                   &src, &inter, &dst, &opt, &cls, &place, &direct, &worker, &hr) != 17)
            continue;
        if (file == 0xffff || !(opt & 1) || ((opt >> 1) & 15)) continue;
        out.push_back({files[int(file)], off, src, dst, cls});
    }
    fclose(f);
    return out;
}

template <class T>
struct Com {
    T* p = nullptr;
    ~Com() {
        if (p) p->Release();
    }
    T** put() { return &p; }
    T* operator->() { return p; }
};
}  // namespace

int cmd_gdeflate(int argc, char** argv) {
    std::wstring game = L"C:\\gulfstream-work\\game";
    if (const char* g = getenv("GULFSTREAM_GAME_DIR")) game = std::wstring(g, g + strlen(g));
    size_t max_out = size_t(atoi(arg(argc, argv, "--max", "512"))) << 20;
    unsigned threads = unsigned(atoi(arg(argc, argv, "--threads", "8")));
    std::wstring cache_dir = L"C:\\gulfstream-work\\cache\\dstor-sample";
    std::vector<ZReq> reqs = load(argv[2], game);
    // 1. The streams, read and inflated (our decoder: the reference for the comparison).
    std::vector<std::vector<uint8_t>> z, raw;
    std::vector<uint32_t> cls;
    std::map<std::wstring, HANDLE> handles;
    size_t total_out = 0, total_z = 0;
    for (const ZReq& r : reqs) {
        if (total_out + r.dst > max_out) break;
        HANDLE& h = handles[r.file];
        if (!h) h = CreateFileW(r.file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        std::vector<uint8_t> in(r.src), out(r.dst);
        OVERLAPPED o{};
        o.Offset = DWORD(r.offset);
        o.OffsetHigh = DWORD(r.offset >> 32);
        DWORD got = 0;
        if (!ReadFile(h, in.data(), r.src, &got, &o) || got != r.src) continue;
        auto res = xl_inflate::zlib(in.data(), in.size(), out.data(), out.size());
        if (res.result != xl_inflate::Ok) continue;
        out.resize(res.produced);
        total_out += out.size();
        total_z += in.size();
        z.push_back(std::move(in));
        raw.push_back(std::move(out));
        cls.push_back(r.cls);
    }
    for (auto& [k, h] : handles) CloseHandle(h);
    size_t n = raw.size();
    if (!n) return 1;
    printf("%zu zlib streams of the run: %.1f MiB zlib -> %.1f MiB (ratio %.3f)\n", n, total_z / 1048576.0, total_out / 1048576.0,
           double(total_out) / total_z);
    {  // our inflate, same streams, `threads` threads, in memory (the CPU path's decode cost)
        for (unsigned t : {1u, 4u}) {
            std::atomic<size_t> next{0};
            double w0 = now_s(), c0 = cpu_s();
            std::vector<std::thread> ts;
            for (unsigned k = 0; k < t; ++k)
                ts.emplace_back([&] {
                    std::vector<uint8_t> out(32u << 20);
                    for (size_t i; (i = next.fetch_add(1)) < n;) xl_inflate::zlib(z[i].data(), z[i].size(), out.data(), raw[i].size());
                });
            for (auto& th : ts) th.join();
            double wall = now_s() - w0, cpu = cpu_s() - c0;
            printf("  our inflate, %u thread(s): %.1f ms = %.0f MB/s out, CPU %.2f ms per MiB out\n", t, wall * 1e3, total_out / 1e6 / wall,
                   cpu * 1e3 / (total_out / 1048576.0));
        }
    }
    // 2. The PC runtime.
    std::wstring bin = L"C:\\gulfstream-work\\sdk\\directstorage\\native\\bin\\x64\\";
    SetDllDirectoryW(bin.c_str());  // dstorage.dll loads dstoragecore.dll by name
    HMODULE ds = LoadLibraryExW((bin + L"dstorage.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    printf("  dstoragecore.dll %s\n", LoadLibraryExW((bin + L"dstoragecore.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) ? "loaded" : "NOT loaded");
    if (!ds) {
        printf("dstorage.dll not loaded (%lu)\n", GetLastError());
        return 1;
    }
    auto create_codec = reinterpret_cast<decltype(&DStorageCreateCompressionCodec)>(GetProcAddress(ds, "DStorageCreateCompressionCodec"));
    auto get_factory = reinterpret_cast<decltype(&DStorageGetFactory)>(GetProcAddress(ds, "DStorageGetFactory"));
    // 3. Encode: one codec per thread, streams shared out; DEFAULT and BEST_RATIO.
    std::vector<std::vector<uint8_t>> g(n);
    for (DSTORAGE_COMPRESSION level : {DSTORAGE_COMPRESSION_DEFAULT, DSTORAGE_COMPRESSION_BEST_RATIO}) {
        std::atomic<size_t> next{0}, bytes{0}, failed{0};
        double w0 = now_s(), c0 = cpu_s();
        std::vector<std::thread> ts;
        for (unsigned k = 0; k < threads; ++k)
            ts.emplace_back([&] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
                IDStorageCompressionCodec* codec = nullptr;
                HRESULT hr = create_codec(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, 0, IID_PPV_ARGS(&codec));
                if (FAILED(hr)) {
                    static std::atomic<int> said{0};
                    if (!said++) printf("  codec refused: %#lx\n", hr);
                    ++failed;
                    return;
                }
                for (size_t i; (i = next.fetch_add(1)) < n;) {
                    std::vector<uint8_t> out(codec->CompressBufferBound(raw[i].size()));
                    size_t got = 0;
                    if (FAILED(codec->CompressBuffer(raw[i].data(), raw[i].size(), level, out.data(), out.size(), &got))) {
                        ++failed;
                        continue;
                    }
                    out.resize(got);
                    bytes += got;
                    if (level == DSTORAGE_COMPRESSION_BEST_RATIO || g[i].empty()) g[i] = std::move(out);
                }
                codec->Release();
            });
        for (auto& th : ts) th.join();
        double wall = now_s() - w0, cpu = cpu_s() - c0;
        printf("  GDeflate encode (%s, %u threads): %.1f MiB = %.3f of the zlib size (ratio %.3f to raw), %zu failed; %.0f ms wall, CPU %.1f ms per MiB raw "
               "(= %.1f s CPU per GiB raw)\n",
               level == DSTORAGE_COMPRESSION_DEFAULT ? "default" : "best ratio", threads, bytes / 1048576.0, double(bytes) / total_z,
               double(total_out) / bytes, size_t(failed), wall * 1e3, cpu * 1e3 / (total_out / 1048576.0),
               cpu / (total_out / 1073741824.0));
    }
    // Streams GDeflate does not shrink below the zlib payload by 3 % or whose raw is <= 4 KiB stay as they are best
    // stored: count what an "uncompressed for tiny ones" rule would cost.
    size_t tiny = 0, tiny_bytes = 0, worse = 0;
    for (size_t i = 0; i < n; ++i) {
        if (raw[i].size() <= 4096) ++tiny, tiny_bytes += raw[i].size();
        if (g[i].size() > z[i].size()) ++worse;
    }
    printf("  streams of <= 4 KiB raw: %zu (%.1f MiB raw); streams where GDeflate is larger than zlib: %zu of %zu\n", tiny, tiny_bytes / 1048576.0,
           worse, n);
    // GDeflate on the CPU (the codec's decoder, one thread), for comparison with our inflate.
    {
        IDStorageCompressionCodec* codec = nullptr;
        if (FAILED(create_codec(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE, 0, IID_PPV_ARGS(&codec)))) return 1;
        std::vector<uint8_t> out(32u << 20);
        size_t bad = 0;
        double w0 = now_s();
        for (size_t i = 0; i < n; ++i) {
            size_t got = 0;
            if (FAILED(codec->DecompressBuffer(g[i].data(), g[i].size(), out.data(), raw[i].size(), &got)) || got != raw[i].size() ||
                memcmp(out.data(), raw[i].data(), got))
                ++bad;
        }
        double wall = now_s() - w0;
        printf("  GDeflate decode on the CPU (codec, 1 thread): %.1f ms = %.0f MB/s out, %zu wrong\n", wall * 1e3, total_out / 1e6 / wall, bad);
        codec->Release();
    }
    // 4. The sample cache file: GDeflate payloads back to back, 16-byte aligned.
    CreateDirectoryW(L"C:\\gulfstream-work\\cache", nullptr);
    CreateDirectoryW(cache_dir.c_str(), nullptr);
    std::wstring cache = cache_dir + L"\\sample.gdf";
    std::vector<uint64_t> at(n);
    {
        HANDLE h = CreateFileW(cache.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        uint64_t pos = 0;
        static const uint8_t zero[16] = {};
        for (size_t i = 0; i < n; ++i) {
            at[i] = pos;
            DWORD w;
            WriteFile(h, g[i].data(), DWORD(g[i].size()), &w, nullptr);
            pos += g[i].size();
            if (pos & 15) {
                WriteFile(h, zero, DWORD(16 - (pos & 15)), &w, nullptr);
                pos = (pos + 15) & ~15ull;
            }
        }
        CloseHandle(h);
        printf("  sample cache %ls: %.1f MiB\n", cache.c_str(), pos / 1048576.0);
    }
    // 5. Device on the adapter with the most video memory, a GPU buffer for all outputs.
    Com<IDXGIFactory6> dxgi;
    CreateDXGIFactory2(0, IID_PPV_ARGS(dxgi.put()));
    Com<IDXGIAdapter1> adapter;
    dxgi->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.put()));
    DXGI_ADAPTER_DESC1 ad;
    adapter->GetDesc1(&ad);
    Com<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(adapter.p, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())))) {
        printf("no D3D12 device\n");
        return 1;
    }
    printf("  device: %ls\n", ad.Description);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, (total_out + 0xffff) & ~0xffffull, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    Com<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buffer.put())))) {
        printf("no buffer\n");
        return 1;
    }
    Com<ID3D12Fence> fence;
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put()));
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Com<IDStorageFactory> factory;
    if (FAILED(get_factory(IID_PPV_ARGS(factory.put())))) {
        printf("no DirectStorage factory\n");
        return 1;
    }
    Com<IDStorageFile> file;
    factory->OpenFile(cache.c_str(), IID_PPV_ARGS(file.put()));
    std::vector<uint8_t> host(total_out);
    UINT64 value = 0;
    auto run = [&](const char* what, DSTORAGE_REQUEST_SOURCE_TYPE src, bool to_gpu, int passes) {
        DSTORAGE_QUEUE_DESC qd{src, DSTORAGE_MAX_QUEUE_CAPACITY, DSTORAGE_PRIORITY_NORMAL, what, device.p};
        Com<IDStorageQueue2> queue;
        if (FAILED(factory->CreateQueue(&qd, IID_PPV_ARGS(queue.put())))) {
            printf("  %s: no queue\n", what);
            return;
        }
        DSTORAGE_COMPRESSION_SUPPORT support = queue->GetCompressionSupport(DSTORAGE_COMPRESSION_FORMAT_GDEFLATE);
        for (int pass = 0; pass < passes; ++pass) {
            double w0 = now_s(), c0 = cpu_s();
            uint64_t dst = 0;
            for (size_t i = 0; i < n; ++i) {
                DSTORAGE_REQUEST r{};
                r.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_GDEFLATE;
                r.Options.SourceType = src;
                r.Options.DestinationType = to_gpu ? DSTORAGE_REQUEST_DESTINATION_BUFFER : DSTORAGE_REQUEST_DESTINATION_MEMORY;
                if (src == DSTORAGE_REQUEST_SOURCE_FILE) {
                    r.Source.File.Source = file.p;
                    r.Source.File.Offset = at[i];
                    r.Source.File.Size = UINT32(g[i].size());
                } else {
                    r.Source.Memory.Source = g[i].data();
                    r.Source.Memory.Size = UINT32(g[i].size());
                }
                if (to_gpu) {
                    r.Destination.Buffer.Resource = buffer.p;
                    r.Destination.Buffer.Offset = dst;
                    r.Destination.Buffer.Size = UINT32(raw[i].size());
                } else {
                    r.Destination.Memory.Buffer = host.data() + dst;
                    r.Destination.Memory.Size = UINT32(raw[i].size());
                }
                r.UncompressedSize = UINT32(raw[i].size());
                queue->EnqueueRequest(&r);
                dst += raw[i].size();
            }
            queue->EnqueueSignal(fence.p, ++value);
            fence->SetEventOnCompletion(value, done);
            queue->Submit();
            DWORD wait = WaitForSingleObject(done, 60000);
            double wall = now_s() - w0, cpu = cpu_s() - c0;
            DSTORAGE_ERROR_RECORD er{};
            queue->RetrieveErrorRecord(&er);
            printf("  %s, pass %d: %.1f ms = %.0f MB/s out, process CPU %.1f ms = %.3f ms per MiB out, failures %u%s; support flags %#x\n", what,
                   pass, wall * 1e3, total_out / 1e6 / wall, cpu * 1e3, cpu * 1e3 / (total_out / 1048576.0), er.FailureCount,
                   wait == WAIT_OBJECT_0 ? "" : " (TIMED OUT)", unsigned(support));
        }
        if (!to_gpu) {  // check the CPU path's bytes
            size_t off = 0, bad = 0;
            for (size_t i = 0; i < n; ++i) {
                bad += memcmp(host.data() + off, raw[i].data(), raw[i].size()) != 0;
                off += raw[i].size();
            }
            printf("  %s: %zu streams wrong\n", what, bad);
        }
    };
    run("file -> GPU buffer (GPU decompression)", DSTORAGE_REQUEST_SOURCE_FILE, true, 3);
    run("memory -> GPU buffer (GPU decompression)", DSTORAGE_REQUEST_SOURCE_MEMORY, true, 3);
    run("file -> memory (the runtime's CPU decompression)", DSTORAGE_REQUEST_SOURCE_FILE, false, 2);
    // Check the GPU's output: copy the buffer back once and compare.
    {
        D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
        Com<ID3D12Resource> back;
        device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(back.put()));
        D3D12_COMMAND_QUEUE_DESC cq{D3D12_COMMAND_LIST_TYPE_COPY};
        Com<ID3D12CommandQueue> q;
        device->CreateCommandQueue(&cq, IID_PPV_ARGS(q.put()));
        Com<ID3D12CommandAllocator> al;
        device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(al.put()));
        Com<ID3D12GraphicsCommandList> list;
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, al.p, nullptr, IID_PPV_ARGS(list.put()));
        list->CopyResource(back.p, buffer.p);
        list->Close();
        ID3D12CommandList* lists[] = {list.p};
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence.p, ++value);
        fence->SetEventOnCompletion(value, done);
        WaitForSingleObject(done, 60000);
        uint8_t* p = nullptr;
        back->Map(0, nullptr, reinterpret_cast<void**>(&p));
        size_t off = 0, bad = 0;
        for (size_t i = 0; i < n; ++i) {
            bad += memcmp(p + off, raw[i].data(), raw[i].size()) != 0;
            off += raw[i].size();
        }
        back->Unmap(0, nullptr);
        printf("  GPU buffer checked against our inflate: %zu of %zu streams wrong\n", bad, n);
    }
    CloseHandle(done);
    return 0;
}
