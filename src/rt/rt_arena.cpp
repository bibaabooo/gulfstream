// rt_arena.cpp: see rt_arena.h.
#include "rt_arena.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdlib>
#include <cstring>

namespace xl::rt {

uint8_t* arena_map() {
    void* p = VirtualAlloc(reinterpret_cast<void*>(kArenaBase), kArenaReserve, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p != reinterpret_cast<void*>(kArenaBase)) {
        if (p) VirtualFree(p, 0, MEM_RELEASE);
        return nullptr;
    }
    return static_cast<uint8_t*>(p);
}

void arena_unmap() { VirtualFree(reinterpret_cast<void*>(kArenaBase), 0, MEM_RELEASE); }

std::string arena_dir() {
    char buf[512];
    DWORD n = GetEnvironmentVariableA("XL_RT_DATA", buf, sizeof buf);
    if (n && n < sizeof buf) return buf;
    return "C:\\gulfstream-work\\xl-scratch\\rt2\\bvh";
}

bool arena_save(const std::string& path, const ArenaInfo& info, const uint8_t* base) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") || !f) return false;
    fprintf(f, "xl-rt-arena 1\nscene %s\nvariant %s\nbase %llx\nused %llx\ntlas %llx %llx\nblas %zu\n", info.scene.c_str(),
            info.variant.c_str(), (unsigned long long)kArenaBase, (unsigned long long)info.used, (unsigned long long)info.tlas,
            (unsigned long long)info.tlas_size, info.blas.size());
    for (const ArenaBlas& b : info.blas) fprintf(f, "%llx %llx\n", (unsigned long long)b.address, (unsigned long long)b.size);
    fprintf(f, "data\n");
    bool ok = fwrite(base, 1, size_t(info.used), f) == info.used;
    return fclose(f) == 0 && ok;
}

bool arena_load(const std::string& path, ArenaInfo& info, uint8_t* base) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") || !f) return false;
    char line[512], word[64];
    unsigned long long a = 0, b = 0;
    size_t nb = 0;
    bool ok = fgets(line, sizeof line, f) && !strncmp(line, "xl-rt-arena 1", 13);
    auto field = [&](const char* name, std::string& out) {
        if (!ok || !fgets(line, sizeof line, f)) { ok = false; return; }
        size_t l = strlen(name);
        if (strncmp(line, name, l)) { ok = false; return; }
        out.assign(line + l + 1);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    };
    field("scene", info.scene);
    field("variant", info.variant);
    std::string s;
    field("base", s);
    if (ok && strtoull(s.c_str(), nullptr, 16) != kArenaBase) ok = false;
    field("used", s);
    info.used = strtoull(s.c_str(), nullptr, 16);
    if (ok && fgets(line, sizeof line, f) && sscanf_s(line, "%63s %llx %llx", word, unsigned(sizeof word), &a, &b) == 3) {
        info.tlas = a;
        info.tlas_size = b;
    } else ok = false;
    if (ok && fgets(line, sizeof line, f) && sscanf_s(line, "blas %zu", &nb) == 1) {
        info.blas.clear();
        for (size_t i = 0; ok && i < nb; ++i) {
            if (fgets(line, sizeof line, f) && sscanf_s(line, "%llx %llx", &a, &b) == 2) info.blas.push_back({a, b});
            else ok = false;
        }
    } else ok = false;
    if (ok && (!fgets(line, sizeof line, f) || strncmp(line, "data", 4))) ok = false;
    if (ok && info.used > kArenaReserve) ok = false;
    if (ok) ok = fread(base, 1, size_t(info.used), f) == info.used;
    fclose(f);
    return ok;
}

}  // namespace xl::rt
