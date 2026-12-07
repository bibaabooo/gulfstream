// d3d12_xs: where a pipeline's host shaders come from.
//
// The title's shaders are native code for the console's GPU; the translator (src\shader) makes host DXIL of them.
// A pipeline asks shader_ref(stage, bytes) and gets either the bytes themselves when they already are host DXIL (a
// DXBC container with a DXIL part and no console program: our test title), or the translator's record of the
// program (xs_translate.h), which a builder on the pool translates (a file read when the translator's cache has it).
// Nothing is compiled on the caller's thread.
#include "xs.h"
#include "xs_translate.h"

namespace xs {

static const char* const stage_names[] = {"vs", "ps", "gs", "hs", "ds", "cs", "ms", "as"};

// What a shader's bytes are. Both the host's and the console's shaders come in DXBC containers ("DXBC", 16 bytes of
// digest, version, total size, part count, part offsets; a part is fourcc, size, data). The console's carry the
// native program inside their DXIL part behind a directory tagged "XDAT" (src\shader\README.md); the bitcode there
// is a stub. A HASH part holds the 16-byte shader hash, the key translations are cached under.
struct ShaderKind {
    bool host_dxil = false, console = false, has_hash = false;
    uint8_t hash[16] = {};
};
static ShaderKind kind_of_shader(const void* code, size_t size) {
    ShaderKind kind;
    const uint8_t* p = (const uint8_t*)code;
    if (size < 32 || memcmp(p, "DXBC", 4) != 0) {
        return kind;
    }
    uint32_t parts = *(const uint32_t*)(p + 28);
    if (parts > 64 || 32 + (size_t)parts * 4 > size) {
        return kind;
    }
    bool dxil = false;
    for (uint32_t i = 0; i < parts; i++) {
        uint32_t at = *(const uint32_t*)(p + 32 + i * 4);
        if ((size_t)at + 8 > size) {
            continue;
        }
        uint32_t part_size = *(const uint32_t*)(p + at + 4);
        const uint8_t* data = p + at + 8;
        if ((size_t)at + 8 + part_size > size) {
            continue;
        }
        if (!memcmp(p + at, "DXIL", 4)) {
            dxil = true;
            kind.console |= part_size >= 0x1c && !memcmp(data + 0x18, "XDAT", 4);
        } else if (!memcmp(p + at, "HASH", 4) && part_size >= 20) {
            memcpy(kind.hash, data + 4, 16);
            kind.has_hash = true;
        }
    }
    kind.host_dxil = dxil && !kind.console;
    return kind;
}

uint64_t shader_hash(const void* code, size_t size) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; i++) {
        h = (h ^ ((const uint8_t*)code)[i]) * 0x100000001b3ull;
    }
    return h;
}

// The name a shader goes by in the dump folder and in the translation cache: the 16 bytes of its HASH part as hex,
// or (no such part) 16 hex digits of FNV-1a over its bytes.
static void shader_name(const ShaderKind& kind, const void* code, size_t size, char name[40]) {
    if (kind.has_hash) {
        for (int i = 0; i < 16; i++) {
            sprintf_s(name + i * 2, 3, "%02x", kind.hash[i]);
        }
    } else {
        sprintf_s(name, 40, "%016llx", shader_hash(code, size));
    }
}

// XL_SHADER_DUMP=<folder outside the tree>: every container a pipeline is made from is written there once, as
// <name>.<stage>.bin (the shader translator's census and batch runs read that folder). The title's shaders are game
// data: never into the tree.
static std::atomic<uint64_t> g_dumped, g_dump_bytes;
static void dump_shader(const char* name, Stage stage, const void* code, size_t size) {
    static wchar_t folder[MAX_PATH];
    static bool have_folder = GetEnvironmentVariableW(L"XL_SHADER_DUMP", folder, MAX_PATH) != 0;
    if (!have_folder) {
        return;
    }
    wchar_t path[MAX_PATH + 64];
    swprintf_s(path, L"%s/%hs.%hs.bin", folder, name, stage_names[(int)stage]);
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;   // there already (or the folder is missing)
    }
    DWORD written = 0;
    WriteFile(file, code, (DWORD)size, &written, nullptr);
    CloseHandle(file);
    g_dump_bytes += size;
    uint64_t count = g_dumped.fetch_add(1) + 1;
    if (count <= 4 || (count & (count - 1)) == 0) {
        xl::log("d3d12_xs: shader containers dumped so far: %llu (%.1f MiB) into XL_SHADER_DUMP", count,
                g_dump_bytes.load() / 1048576.0);
    }
}

void shader_dump_raw(const char* what, const void* bytes, size_t size, char name_out[40]) {
    sprintf_s(name_out, 40, "%016llx", shader_hash(bytes, size));
    static wchar_t folder[MAX_PATH];
    static bool have_folder = GetEnvironmentVariableW(L"XL_SHADER_DUMP", folder, MAX_PATH) != 0;
    if (!have_folder || !bytes || !size) {
        return;
    }
    wchar_t path[MAX_PATH + 80];
    swprintf_s(path, L"%s/%hs.%hs", folder, name_out, what);
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(file, bytes, (DWORD)size, &written, nullptr);
    CloseHandle(file);
    g_dump_bytes += size;
    g_dumped++;
}

ShaderRef shader_ref(Stage stage, const void* code, size_t size) {
    ShaderRef ref{};
    ShaderKind kind = kind_of_shader(code, size);
    if (kind.host_dxil) {
        ref.host_code = new uint8_t[size];
        memcpy(ref.host_code, code, size);
        ref.host_size = size;
        return ref;
    }
    static wchar_t folder[MAX_PATH];
    static bool dumping = GetEnvironmentVariableW(L"XL_SHADER_DUMP", folder, MAX_PATH) != 0;
    if (dumping) {
        char name[40];
        shader_name(kind, code, size, name);
        dump_shader(name, stage, code, size);
    }
    ref.program = xsb::program_container((uint8_t)stage, code, size);
    return ref;
}

}  // namespace xs
