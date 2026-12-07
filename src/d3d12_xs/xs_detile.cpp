// d3d12_xs: de-tiling at memory speed with address tables read from the console SDK's layout library (see
// xs_detile.h for the form and why it holds).
#include "xs_detile.h"

#include <xg_xs.h>

#include <immintrin.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace xs::detile {

CreateComputerFn xg_create() {
    static CreateComputerFn create = [] {
        HMODULE library = LoadLibraryW(L"xg_xs.dll");
        return library ? (CreateComputerFn)GetProcAddress(library, "XGCreateTextureComputer") : (CreateComputerFn) nullptr;
    }();
    return create;
}

namespace {

uint32_t block_mask(XG_SWIZZLE_MODE mode) {
    switch ((unsigned)mode) {
    case XG_SWIZZLE_MODE_LINEAR:
        return 0;
    case XG_SWIZZLE_MODE_256B_S: case XG_SWIZZLE_MODE_256B_D: case XG_SWIZZLE_MODE_256B_R:
        return 0xFF;
    case XG_SWIZZLE_MODE_4KB_Z: case XG_SWIZZLE_MODE_4KB_S: case XG_SWIZZLE_MODE_4KB_D: case XG_SWIZZLE_MODE_4KB_R:
    case XG_SWIZZLE_MODE_4KB_Z_X: case XG_SWIZZLE_MODE_4KB_S_X: case XG_SWIZZLE_MODE_4KB_D_X: case XG_SWIZZLE_MODE_4KB_R_X:
        return 0xFFF;
    case XG_SWIZZLE_MODE_64KB_Z: case XG_SWIZZLE_MODE_64KB_S: case XG_SWIZZLE_MODE_64KB_D: case XG_SWIZZLE_MODE_64KB_R:
    case XG_SWIZZLE_MODE_64KB_Z_T: case XG_SWIZZLE_MODE_64KB_S_T: case XG_SWIZZLE_MODE_64KB_D_T: case XG_SWIZZLE_MODE_64KB_R_T:
    case XG_SWIZZLE_MODE_64KB_Z_X: case XG_SWIZZLE_MODE_64KB_S_X: case XG_SWIZZLE_MODE_64KB_D_X: case XG_SWIZZLE_MODE_64KB_R_X:
        return 0xFFFF;
    default:
        return ~0u;   // VAR modes: the library says "not yet supported"; no plan
    }
}

// An entry of a table: hi part as a difference to the origin's hi part, lo part XORed with the origin's lo part.
bool entry(uint64_t e, uint64_t c, uint32_t m, uint32_t* out) {
    const uint64_t hi_e = e & ~(uint64_t)m, hi_c = c & ~(uint64_t)m;
    if (hi_e < hi_c || hi_e - hi_c > 0xFFFFFFFFull) {
        return false;
    }
    *out = (uint32_t)(hi_e - hi_c) | (uint32_t)((e ^ c) & m);
    return true;
}

inline uint64_t combine(uint64_t hi, uint32_t lo, uint32_t e, uint32_t m) { return hi + (e & ~m) + ((e ^ lo) & m); }

}  // namespace

Plan* plan_make(const void* resource_desc, char* why, size_t why_size, uint32_t* checks_out) {
    auto fail = [&](const char* fmt, auto... args) -> Plan* {
        if (why && why_size) {
            _snprintf_s(why, why_size, _TRUNCATE, fmt, args...);
        }
        return nullptr;
    };
    CreateComputerFn create = xg_create();
    if (!create) {
        return fail("xg_xs.dll is not loaded");
    }
    XGTextureAddressComputer* c = nullptr;
    if (create(resource_desc, (void**)&c) < 0 || !c) {
        return fail("the layout library refuses the description");
    }
    struct Release { XGTextureAddressComputer* c; ~Release() { c->Release(); } } release{c};
    XG_RESOURCE_LAYOUT layout;
    if (FAILED(c->GetResourceLayout(&layout))) {
        return fail("no layout");
    }
    XG_RESOURCE_DESC desc;
    memcpy(&desc, resource_desc, sizeof desc);
    if (layout.Planes != 1) {
        return fail("%u planes", layout.Planes);
    }
    const XG_PLANE_LAYOUT& p = layout.Plane[0];
    const bool volume = desc.Dimension == XG_RESOURCE_DIMENSION_TEXTURE3D;
    const uint32_t mips = layout.MipLevels, slices = volume ? 1 : desc.DepthOrArraySize;
    const uint32_t bpe = p.BytesPerElement;
    if (!mips || mips > 15 || !slices || !bpe || bpe > 16 || desc.SampleDesc.Count > 1) {
        return fail("%u mips, %u slices, %u bytes per element, %u samples", mips, slices, bpe, desc.SampleDesc.Count);
    }
    // Table sizes.
    size_t words = 0;
    Mip m[15];
    for (uint32_t i = 0; i < mips; i++) {
        const XG_MIPLEVEL_LAYOUT& l = p.MipLayout[i];
        m[i] = {};
        m[i].w = l.WidthElements;
        m[i].h = l.HeightElements;
        m[i].d = volume ? l.DepthOrArraySize : 1;
        m[i].slices = slices;
        m[i].mode = (uint8_t)l.SwizzleMode;
        m[i].mask = block_mask(l.SwizzleMode);
        if (m[i].mask == ~0u) {
            return fail("mip %u has swizzle mode %u", i, (unsigned)l.SwizzleMode);
        }
        if (!m[i].w || !m[i].h || !m[i].d) {
            return fail("mip %u is %u x %u x %u elements", i, m[i].w, m[i].h, m[i].d);
        }
        m[i].x = (uint32_t)words;
        words += m[i].w;
        m[i].y = (uint32_t)words;
        words += m[i].h;
        m[i].z = (uint32_t)words;
        words += m[i].d;
        m[i].s = (uint32_t)words;
        words += slices;
    }
    const size_t bytes = sizeof(Plan) + words * sizeof(uint32_t);
    Plan* plan = (Plan*)malloc(bytes);
    if (!plan) {
        return fail("out of memory");
    }
    memset(plan, 0, sizeof *plan);
    plan->bpe = bpe;
    plan->mips = mips;
    plan->slices = slices;
    plan->dimension = (uint32_t)desc.Dimension;
    plan->size = layout.SizeBytes;
    plan->bytes = bytes;
    plan->table = (uint32_t*)(plan + 1);
    auto off = [&](uint32_t mip, uint64_t x, uint32_t y, uint32_t z, uint32_t s) {
        return c->GetTexelElementOffsetBytes(0, mip, x, y, volume ? z : s, 0, nullptr);
    };
    uint32_t checks = 0, exhaustive = 0;
    unsigned seed = 0x9E3779B9u;
    for (uint32_t i = 0; i < mips; i++) {
        Mip& q = m[i];
        uint32_t* t = plan->table;
        q.c = off(i, 0, 0, 0, 0);
        const uint32_t mk = q.mask;
        bool ok = true;
        for (uint32_t x = 0; x < q.w && ok; x++) ok = entry(off(i, x, 0, 0, 0), q.c, mk, &t[q.x + x]);
        for (uint32_t y = 0; y < q.h && ok; y++) ok = entry(off(i, 0, y, 0, 0), q.c, mk, &t[q.y + y]);
        for (uint32_t z = 0; z < q.d && ok; z++) ok = entry(off(i, 0, 0, z, 0), q.c, mk, &t[q.z + z]);
        for (uint32_t s = 0; s < slices && ok; s++) ok = entry(off(i, 0, 0, 0, s), q.c, mk, &t[q.s + s]);
        if (!ok) {
            plan_free(plan);
            return fail("mip %u: an offset lies below the origin's block or 4 GiB beyond it", i);
        }
        // Every entry is (hi difference | lo XOR) against the origin, so a row combines its Y/Z/S entries and the origin's
        // lo part once and then each X entry. Runs: the largest power of two r (r * bpe a power of two up to 64 bytes) such that within every aligned group
        // of r elements the offsets are consecutive and no other axis touches the bits inside a run.
        if (!mk) {
            bool linear = true;
            for (uint32_t x = 1; x < q.w && linear; x++) linear = t[q.x + x] == t[q.x + x - 1] + bpe;
            q.run = linear ? q.w : 1;
        } else {
            q.run = 1;
            if ((bpe & (bpe - 1)) == 0) {
                for (uint32_t r = 2; r * bpe <= 64 && r <= q.w; r *= 2) {
                    const uint32_t rb = r * bpe;
                    bool good = ((uint32_t)q.c & (rb - 1)) == 0;
                    for (uint32_t x = 0; x < q.w && good; x++) {
                        const uint32_t e = t[q.x + x], g = t[q.x + (x & ~(r - 1))];
                        good = (e & (rb - 1)) == (x & (r - 1)) * bpe && (e & ~(rb - 1)) == (g & ~(rb - 1));
                    }
                    for (uint32_t y = 0; y < q.h && good; y++) good = (t[q.y + y] & (rb - 1)) == 0;
                    for (uint32_t z = 0; z < q.d && good; z++) good = (t[q.z + z] & (rb - 1)) == 0;
                    for (uint32_t s = 0; s < slices && good; s++) good = (t[q.s + s] & (rb - 1)) == 0;
                    if (!good) {
                        break;
                    }
                    q.run = r;
                }
            }
        }
        // Bounds: the largest offset the tables can form must lie inside the resource.
        uint64_t top = q.c & ~(uint64_t)mk;
        uint32_t most[4] = {0, 0, 0, 0};
        for (uint32_t x = 0; x < q.w; x++) most[0] = (t[q.x + x] & ~mk) > most[0] ? t[q.x + x] & ~mk : most[0];
        for (uint32_t y = 0; y < q.h; y++) most[1] = (t[q.y + y] & ~mk) > most[1] ? t[q.y + y] & ~mk : most[1];
        for (uint32_t z = 0; z < q.d; z++) most[2] = (t[q.z + z] & ~mk) > most[2] ? t[q.z + z] & ~mk : most[2];
        for (uint32_t s = 0; s < slices; s++) most[3] = (t[q.s + s] & ~mk) > most[3] ? t[q.s + s] & ~mk : most[3];
        top += (uint64_t)most[0] + most[1] + most[2] + most[3] + (mk ? mk + 1ull : (uint64_t)bpe);
        if (top > layout.SizeBytes) {
            plan_free(plan);
            return fail("mip %u: the tables reach %llu bytes beyond a resource of %llu", i, top, layout.SizeBytes);
        }
        // The check against the library. Small mips (up to 256 elements a slice: the tails, where layouts differ most
        // from mip 0) EVERY element of every slice, while the plan's budget of 8,192 exhaustive checks lasts (audit 16:
        // 52 sample points could miss a wrong entry of a small mip); larger mips (and small ones past the budget) the
        // corners and 48 pseudo-random points per slice. On the upload worker, once per description. (A budget of
        // 65,536 checks of mips up to 4,096 elements cost the worker 2.8 ms per plan in the game, 426 ms in all, and
        // the layout library's calls on the title's thread waited behind it.)
        const uint64_t elements = (uint64_t)q.w * q.h * q.d;
        const bool every = elements <= 256 && exhaustive + elements * slices <= 8192;
        if (every) {
            exhaustive += (uint32_t)(elements * slices);
        }
        const uint32_t samples = 48;
        auto check = [&](uint32_t x, uint32_t y, uint32_t z, uint32_t s) {
            const uint64_t want = off(i, x, y, z, s);
            const uint64_t hi = (q.c & ~(uint64_t)mk) + (t[q.y + y] & ~mk) + (t[q.z + z] & ~mk) + (t[q.s + s] & ~mk);
            const uint32_t lo = (t[q.y + y] ^ t[q.z + z] ^ t[q.s + s] ^ (uint32_t)q.c) & mk;
            const uint64_t got = combine(hi, lo, t[q.x + x], mk);
            checks++;
            if (got != want) {
                fail("mip %u slice %u: element (%u, %u, %u) is at %llu, the tables say %llu (mode %u, %u bytes per element)",
                     i, s, x, y, z, want, got, q.mode, bpe);
                return false;
            }
            return true;
        };
        for (uint32_t s = 0; s < slices; s++) {
            bool good = true;
            if (every) {
                for (uint32_t z = 0; z < q.d && good; z++) {
                    for (uint32_t y = 0; y < q.h && good; y++) {
                        for (uint32_t x = 0; x < q.w && good; x++) {
                            good = check(x, y, z, s);
                        }
                    }
                }
            } else {
                for (uint32_t k = 0; k < samples + 4 && good; k++) {
                    uint32_t x, y, z;
                    if (k < 4) {
                        x = (k & 1) ? q.w - 1 : 0;
                        y = (k & 2) ? q.h - 1 : 0;
                        z = k == 3 ? q.d - 1 : 0;
                    } else {
                        seed = seed * 1664525u + 1013904223u;
                        x = (seed >> 8) % q.w;
                        seed = seed * 1664525u + 1013904223u;
                        y = (seed >> 8) % q.h;
                        seed = seed * 1664525u + 1013904223u;
                        z = (seed >> 8) % q.d;
                    }
                    good = check(x, y, z, s);
                }
            }
            if (!good) {
                plan_free(plan);
                return nullptr;
            }
        }
    }
    memcpy(plan->mip, m, sizeof(Mip) * mips);
    if (checks_out) {
        *checks_out = checks;
    }
    return plan;
}

void plan_free(Plan* plan) { free(plan); }

namespace {

template <uint32_t RB>
inline void copy_run(uint8_t* to, const uint8_t* from) {
    if constexpr (RB >= 16) {
        // SSE2 only (no AVX state on the worker; the copy is bound by memory, not by the width of a load)
        for (uint32_t i = 0; i < RB; i += 16) {
            _mm_storeu_si128((__m128i*)(to + i), _mm_loadu_si128((const __m128i*)(from + i)));
        }
    } else if constexpr (RB == 8) {
        *(uint64_t*)to = *(const uint64_t*)from;
    } else if constexpr (RB == 4) {
        *(uint32_t*)to = *(const uint32_t*)from;
    } else if constexpr (RB == 2) {
        *(uint16_t*)to = *(const uint16_t*)from;
    } else {
        *to = *from;
    }
}

// One row: runs of RB bytes (r elements), then the elements past the last whole run one by one.
template <uint32_t RB>
void row_runs(uint8_t* dst, const uint8_t* src, const uint32_t* xt, uint32_t w, uint32_t r, uint32_t bpe, uint64_t hi,
              uint32_t lo, uint32_t m) {
    const uint32_t whole = w & ~(r - 1);
    uint32_t x = 0;
    for (; x < whole; x += r) {
        copy_run<RB>(dst + (size_t)x * bpe, src + combine(hi, lo, xt[x], m));
    }
    for (; x < w; x++) {
        memcpy(dst + (size_t)x * bpe, src + combine(hi, lo, xt[x], m), bpe);
    }
}

}  // namespace

void copy_rows(const Plan& plan, uint32_t mip, uint32_t slice, const uint8_t* tiled, uint8_t* out, uint32_t row_pitch,
               uint64_t slice_pitch, uint32_t first, uint32_t count) {
    const Mip& q = plan.mip[mip];
    const uint32_t* t = plan.table;
    const uint32_t* xt = t + q.x;
    const uint32_t m = q.mask, bpe = plan.bpe;
    const uint32_t s_entry = t[q.s + slice];
    const uint32_t rb = q.run * bpe;
    for (uint32_t r = first; r < first + count; r++) {
        const uint32_t z = r / q.h, y = r % q.h;
        const uint32_t ye = t[q.y + y], ze = t[q.z + z];
        const uint64_t hi = (q.c & ~(uint64_t)m) + (ye & ~m) + (ze & ~m) + (s_entry & ~m);
        const uint32_t lo = (ye ^ ze ^ s_entry ^ (uint32_t)q.c) & m;
        uint8_t* dst = out + z * slice_pitch + (size_t)y * row_pitch;
        if (!m) {
            // LINEAR: the row is one stretch when the X table says so.
            if (q.run == q.w) {
                memcpy(dst, tiled + hi + xt[0], (size_t)q.w * bpe);
            } else {
                for (uint32_t x = 0; x < q.w; x++) memcpy(dst + (size_t)x * bpe, tiled + hi + xt[x], bpe);
            }
            continue;
        }
        switch (rb) {
        case 64: row_runs<64>(dst, tiled, xt, q.w, q.run, bpe, hi, lo, m); break;
        case 32: row_runs<32>(dst, tiled, xt, q.w, q.run, bpe, hi, lo, m); break;
        case 16: row_runs<16>(dst, tiled, xt, q.w, q.run, bpe, hi, lo, m); break;
        case 8: row_runs<8>(dst, tiled, xt, q.w, q.run, bpe, hi, lo, m); break;
        case 4: row_runs<4>(dst, tiled, xt, q.w, q.run, bpe, hi, lo, m); break;
        case 2: row_runs<2>(dst, tiled, xt, q.w, q.run, bpe, hi, lo, m); break;
        case 1: row_runs<1>(dst, tiled, xt, q.w, q.run, bpe, hi, lo, m); break;
        default:
            for (uint32_t x = 0; x < q.w; x++) memcpy(dst + (size_t)x * bpe, tiled + combine(hi, lo, xt[x], m), bpe);
        }
    }
}

}  // namespace xs::detile
