// xcrdapi: our own inflate (RFC 1950 / 1951). See inflate.h.
//
// Design: canonical Huffman codes are turned into lookup tables indexed by the next bits of the stream (deflate
// stores codes from the lowest bit up, so a table index is the bit-reversed code). Literal/length codes use a
// 10-bit first level, distances an 8-bit one; longer codes go through one second-level table whose size is chosen
// so that it covers its prefix exactly (the usual two-level scheme). A table entry carries everything needed for
// the symbol: its kind, the code length, the number of extra bits and the base value, so decoding a match is two
// lookups and four shifts. The bit buffer is 64 bits wide and refilled 8 bytes at a time while at least 8 bytes of
// input remain; one refill covers a whole match (15 + 5 + 15 + 13 = 48 bits). Matches are copied 8 bytes at a time
// while the output has room for the overshoot. The Adler-32 runs over the output afterwards with SSSE3 (the output
// is still in the cache: a 64 KiB page is the common size).
#include "inflate.h"
#include <string.h>
#include <tmmintrin.h>

namespace xl_inflate {
namespace {

// --- table entries: value << 16 | extra << 8 | type << 5 | code length
enum : uint32_t { T_LIT = 0, T_LEN = 1, T_END = 2, T_SUB = 3, T_BAD = 4 };
constexpr uint32_t entry(uint32_t type, uint32_t len, uint32_t extra, uint32_t value) {
    return value << 16 | extra << 8 | type << 5 | len;
}
inline uint32_t e_len(uint32_t e) { return e & 31; }
inline uint32_t e_type(uint32_t e) { return (e >> 5) & 7; }
inline uint32_t e_extra(uint32_t e) { return (e >> 8) & 31; }
inline uint32_t e_value(uint32_t e) { return e >> 16; }

constexpr unsigned kLitRoot = 10, kDistRoot = 8, kCodeRoot = 7;
// Room for the first level and every second-level table a valid code can need (1024 + at most 1332 - 1024 for
// literal/length codes of 286 symbols, 256 + at most 146 for 30 distances); the builder checks anyway.
constexpr unsigned kLitCap = 2048, kDistCap = 512;

const uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                               31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,    65,    97,    129,
                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

uint32_t lit_symbol(unsigned s) {
    if (s < 256) return entry(T_LIT, 0, 0, s);
    if (s == 256) return entry(T_END, 0, 0, 0);
    if (s < 286) return entry(T_LEN, 0, kLenExtra[s - 257], kLenBase[s - 257]);
    return entry(T_BAD, 0, 0, 0);
}
uint32_t dist_symbol(unsigned s) { return s < 30 ? entry(T_LIT, 0, kDistExtra[s], kDistBase[s]) : entry(T_BAD, 0, 0, 0); }
uint32_t code_symbol(unsigned s) { return entry(T_LIT, 0, 0, s); }

struct Reverse {
    uint8_t byte[256];
    constexpr Reverse() : byte() {
        for (unsigned i = 0; i < 256; ++i) {
            unsigned r = 0;
            for (unsigned b = 0; b < 8; ++b) r |= ((i >> b) & 1) << (7 - b);
            byte[i] = uint8_t(r);
        }
    }
};
constexpr Reverse kReverse;
inline unsigned reverse(unsigned code, unsigned len) {
    unsigned r = unsigned(kReverse.byte[code & 0xff]) << 8 | kReverse.byte[(code >> 8) & 0xff];
    return r >> (16 - len);
}

// Builds the table for code lengths `lens[0..n)`. Returns the entries used, 0 for an invalid code (over-subscribed,
// or incomplete where RFC 1951 does not allow it: only a lone code of length 1 may leave room). No codes at all
// gives a table that fails on use (a block with literals only may have no distance codes).
unsigned build(uint32_t* table, unsigned cap, unsigned root, const uint8_t* lens, unsigned n, uint32_t (*symbol)(unsigned),
               bool allow_single) {
    unsigned count[16] = {};
    for (unsigned i = 0; i < n; ++i) count[lens[i]]++;
    count[0] = 0;
    unsigned max = 15;
    while (max && !count[max]) --max;
    const unsigned size = 1u << root;
    const uint32_t bad = entry(T_BAD, 0, 0, 0);
    if (max == 0) {
        for (unsigned i = 0; i < size; ++i) table[i] = bad;
        return size;
    }
    int left = 1;
    for (unsigned len = 1; len <= 15; ++len) {
        left <<= 1;
        left -= int(count[len]);
        if (left < 0) return 0;
    }
    if (left > 0) {
        if (!allow_single || max != 1) return 0;
        for (unsigned i = 0; i < size; ++i) table[i] = bad;
    }
    unsigned offs[16];
    offs[1] = 0;
    for (unsigned len = 1; len < 15; ++len) offs[len + 1] = offs[len] + count[len];
    uint16_t sorted[288];
    for (unsigned i = 0; i < n; ++i) {
        if (lens[i]) sorted[offs[lens[i]]++] = uint16_t(i);
    }
    unsigned total = 0, next_code[16], code = 0;
    for (unsigned bits = 1; bits <= 15; ++bits) {
        code = (code + count[bits - 1]) << 1;
        next_code[bits] = code;
        total += count[bits];
    }
    unsigned remaining[16];
    memcpy(remaining, count, sizeof remaining);
    unsigned used = size, prefix_now = ~0u, sub_base = 0, sub_bits = 0;
    for (unsigned k = 0; k < total; ++k) {
        unsigned s = sorted[k], len = lens[s];
        unsigned rev = reverse(next_code[len]++, len);
        uint32_t e = symbol(s) | len;
        if (len <= root) {
            for (unsigned i = rev; i < size; i += 1u << len) table[i] = e;
        } else {
            unsigned prefix = rev & (size - 1);
            if (prefix != prefix_now) {
                // A new second-level table: as many bits as the codes under this prefix need to fill it.
                unsigned curr = len - root;
                int room = 1 << curr;
                while (curr + root < max) {
                    room -= int(remaining[curr + root]);
                    if (room <= 0) break;
                    ++curr;
                    room <<= 1;
                }
                if (used + (1u << curr) > cap) return 0;
                sub_base = used;
                sub_bits = curr;
                used += 1u << curr;
                prefix_now = prefix;
                table[prefix] = entry(T_SUB, root, curr, sub_base);
            }
            for (unsigned i = rev >> root; i < (1u << sub_bits); i += 1u << (len - root)) table[sub_base + i] = e;
        }
        remaining[len]--;
    }
    return used;
}

struct Fixed {
    uint32_t lit[kLitCap], dist[kDistCap];
    Fixed() {
        uint8_t lens[288];
        for (unsigned i = 0; i < 288; ++i) lens[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        build(lit, kLitCap, kLitRoot, lens, 288, lit_symbol, false);
        for (unsigned i = 0; i < 32; ++i) lens[i] = 5;
        build(dist, kDistCap, kDistRoot, lens, 32, dist_symbol, false);
    }
};
const Fixed& fixed() {
    static const Fixed tables;
    return tables;
}

inline uint64_t load64(const uint8_t* p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
inline void store64(uint8_t* p, uint64_t v) { memcpy(p, &v, 8); }

struct Bits {
    const uint8_t* p;
    const uint8_t* end;
    uint64_t bb = 0;    // bits not used yet, lowest first
    unsigned bc = 0;    // how many
    unsigned virt = 0;  // zero bytes put in after the end of the input (only near the end)

    // To at least 56 bits (bc must be below 57 here).
    void refill() {
        if (end - p >= 8) {
            bb |= load64(p) << bc;
            p += (63 - bc) >> 3;
            bc |= 56;
        } else {
            while (bc <= 56) {
                if (p < end) {
                    bb |= uint64_t(*p++) << bc;
                } else {
                    ++virt;
                }
                bc += 8;
            }
        }
    }
    bool overrun() const { return virt * 8 > bc; }
    uint32_t peek(unsigned n) const { return uint32_t(bb) & ((1u << n) - 1); }
    void drop(unsigned n) {
        bb >>= n;
        bc -= n;
    }
    // Byte position of the first byte not used (after dropping to a byte boundary). Only when !overrun().
    const uint8_t* position() const { return p - ((bc >> 3) - virt); }
};

inline void copy_match(uint8_t*& out, unsigned dist, unsigned len, uint8_t* out_end) {
    const uint8_t* src = out - dist;
    uint8_t* stop = out + len;
    if (out_end - stop >= 8) {
        if (dist >= 8) {
            do {
                store64(out, load64(src));
                out += 8;
                src += 8;
            } while (out < stop);
            out = stop;
            return;
        }
        if (dist == 1) {
            memset(out, *src, len);
            out = stop;
            return;
        }
    }
    while (out < stop) *out++ = *src++;
}

// Copies a match while the output has at least 258 + 16 bytes of room: every case may write up to 16 bytes past
// its end (later output overwrites them).
inline void copy_match_fast(uint8_t* out, unsigned dist, unsigned len) {
    const uint8_t* src = out - dist;
    uint8_t* stop = out + len;
    if (dist >= 16) {
        do {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_loadu_si128(reinterpret_cast<const __m128i*>(src)));
            out += 16;
            src += 16;
        } while (out < stop);
    } else if (dist >= 8) {
        do {
            store64(out, load64(src));
            out += 8;
            src += 8;
        } while (out < stop);
    } else if (dist == 1) {
        memset(out, *src, len);
    } else {
        // A period of 2..7 bytes: lay down one period-multiple of at least 8 bytes one by one, then copy 8 bytes
        // at a time from that far back (always bytes already written).
        unsigned p = dist * ((8 + dist - 1) / dist);
        for (unsigned i = 0; i < p; ++i) out[i] = src[i];
        for (uint8_t* o = out + p; o < stop; o += 8) store64(o, load64(o - p));
    }
}

Result huffman(Bits& b, const uint32_t* lit, const uint32_t* dist, const uint8_t* out_start, uint8_t*& out, uint8_t* out_end) {
    constexpr uint32_t lit_mask = (1u << kLitRoot) - 1, dist_mask = (1u << kDistRoot) - 1;
    auto lookup = [&](const uint32_t* table, uint32_t mask, unsigned root) {
        uint32_t e = table[b.bb & mask];
        if (e_type(e) == T_SUB) e = table[e_value(e) + ((b.bb >> root) & ((1u << e_extra(e)) - 1))];
        return e;
    };
    for (;;) {
        // Fast path: at least 16 bytes of input (two refills of 8) and room for a match with its overshoot plus three
        // literals, so nothing inside needs a bounds check. One refill gives 56 bits: three literal codes (45), or
        // a literal/length code and the rest of a match (15 + 5 + 15 + 13).
        while (b.end - b.p >= 16 && out_end - out >= 258 + 16 + 3) {
            b.refill();
            uint32_t e = lookup(lit, lit_mask, kLitRoot);
            if (e_type(e) == T_LIT) {
                b.drop(e_len(e));
                *out++ = uint8_t(e_value(e));
                e = lookup(lit, lit_mask, kLitRoot);
                if (e_type(e) == T_LIT) {
                    b.drop(e_len(e));
                    *out++ = uint8_t(e_value(e));
                    e = lookup(lit, lit_mask, kLitRoot);
                    if (e_type(e) == T_LIT) {
                        b.drop(e_len(e));
                        *out++ = uint8_t(e_value(e));
                        continue;
                    }
                }
                b.refill();  // adds bits above the ones `e` was looked up from
            }
            b.drop(e_len(e));
            if (e_type(e) != T_LEN) {
                if (e_type(e) == T_END) return Ok;
                return BadData;
            }
            unsigned length = e_value(e) + b.peek(e_extra(e));
            b.drop(e_extra(e));
            uint32_t d = lookup(dist, dist_mask, kDistRoot);
            if (e_type(d) != T_LIT) return BadData;
            b.drop(e_len(d));
            unsigned distance = e_value(d) + b.peek(e_extra(d));
            b.drop(e_extra(d));
            if (distance > size_t(out - out_start)) return BadData;
            copy_match_fast(out, distance, length);
            out += length;
        }
        // Slow path, near either end: one symbol at a time with every check.
        if (b.bc < 48) b.refill();
        uint32_t e = lit[b.bb & lit_mask];
        if (e_type(e) == T_SUB) e = lit[e_value(e) + ((b.bb >> kLitRoot) & ((1u << e_extra(e)) - 1))];
        b.drop(e_len(e));
        uint32_t type = e_type(e);
        if (type == T_LIT) {
            if (out == out_end) return Overflow;
            *out++ = uint8_t(e_value(e));
            continue;
        }
        if (type != T_LEN) {
            if (type == T_END) return b.overrun() ? Truncated : Ok;
            return BadData;
        }
        unsigned length = e_value(e) + b.peek(e_extra(e));
        b.drop(e_extra(e));
        uint32_t d = dist[b.bb & dist_mask];
        if (e_type(d) == T_SUB) d = dist[e_value(d) + ((b.bb >> kDistRoot) & ((1u << e_extra(d)) - 1))];
        if (e_type(d) != T_LIT) return BadData;
        b.drop(e_len(d));
        unsigned distance = e_value(d) + b.peek(e_extra(d));
        b.drop(e_extra(d));
        if (b.virt && b.overrun()) return Truncated;
        if (distance > size_t(out - out_start)) return BadData;
        if (length > size_t(out_end - out)) return Overflow;
        copy_match(out, distance, length, out_end);
    }
}

Result dynamic_tables(Bits& b, uint32_t* lit, uint32_t* dist) {
    if (b.bc < 14) b.refill();
    unsigned hlit = b.peek(5) + 257;
    b.drop(5);
    unsigned hdist = b.peek(5) + 1;
    b.drop(5);
    unsigned hclen = b.peek(4) + 4;
    b.drop(4);
    if (hlit > 286 || hdist > 30) return BadData;
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint8_t code_lens[19] = {};
    for (unsigned i = 0; i < hclen; ++i) {
        if (b.bc < 3) b.refill();
        code_lens[order[i]] = uint8_t(b.peek(3));
        b.drop(3);
    }
    uint32_t code[1u << kCodeRoot];
    if (!build(code, 1u << kCodeRoot, kCodeRoot, code_lens, 19, code_symbol, false)) return BadData;
    uint8_t lens[286 + 30];
    unsigned n = 0, total = hlit + hdist;
    while (n < total) {
        if (b.bc < 14) b.refill();
        uint32_t e = code[b.bb & ((1u << kCodeRoot) - 1)];
        if (e_type(e) == T_BAD) return BadData;
        b.drop(e_len(e));
        unsigned sym = e_value(e);
        if (sym < 16) {
            lens[n++] = uint8_t(sym);
            continue;
        }
        unsigned repeat, value = 0;
        if (sym == 16) {
            if (n == 0) return BadData;
            value = lens[n - 1];
            repeat = 3 + b.peek(2);
            b.drop(2);
        } else if (sym == 17) {
            repeat = 3 + b.peek(3);
            b.drop(3);
        } else {
            repeat = 11 + b.peek(7);
            b.drop(7);
        }
        if (n + repeat > total) return BadData;
        memset(lens + n, int(value), repeat);
        n += repeat;
    }
    if (b.overrun()) return Truncated;
    if (lens[256] == 0) return BadData;  // no end-of-block code
    if (!build(lit, kLitCap, kLitRoot, lens, hlit, lit_symbol, true)) return BadData;
    if (!build(dist, kDistCap, kDistRoot, lens + hlit, hdist, dist_symbol, true)) return BadData;
    return Ok;
}

}  // namespace

Outcome deflate(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
    Bits b{in, in + in_size};
    uint8_t* o = out;
    uint8_t* const end = out + out_size;
    uint32_t lit[kLitCap], dist[kDistCap];
    for (;;) {
        if (b.bc < 3) b.refill();
        unsigned last = b.peek(1);
        unsigned type = (uint32_t(b.bb) >> 1) & 3;
        b.drop(3);
        Result r = Ok;
        if (type == 0) {
            b.drop(b.bc & 7);
            if (b.overrun()) return {Truncated, size_t(o - out), 0};
            const uint8_t* p = b.position();
            b.p = p;
            b.bb = 0;
            b.bc = 0;
            b.virt = 0;
            if (b.end - p < 4) return {Truncated, size_t(o - out), 0};
            unsigned len = p[0] | p[1] << 8, nlen = p[2] | p[3] << 8;
            if (len != (~nlen & 0xffff)) return {BadData, size_t(o - out), 0};
            p += 4;
            if (size_t(b.end - p) < len) return {Truncated, size_t(o - out), 0};
            if (size_t(end - o) < len) return {Overflow, size_t(o - out), 0};
            memcpy(o, p, len);
            o += len;
            b.p = p + len;
        } else if (type == 1) {
            r = huffman(b, fixed().lit, fixed().dist, out, o, end);
        } else if (type == 2) {
            r = dynamic_tables(b, lit, dist);
            if (r == Ok) r = huffman(b, lit, dist, out, o, end);
        } else {
            r = BadData;
        }
        if (r != Ok) return {r, size_t(o - out), 0};
        if (b.overrun()) return {Truncated, size_t(o - out), 0};
        if (last) break;
    }
    b.drop(b.bc & 7);
    if (b.overrun()) return {Truncated, size_t(o - out), 0};
    return {Ok, size_t(o - out), size_t(b.position() - in)};
}

Outcome zlib(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
    if (in_size < 2) return {Truncated, 0, 0};
    unsigned cmf = in[0], flg = in[1];
    if ((cmf & 15) != 8 || (cmf >> 4) > 7 || ((cmf << 8) | flg) % 31 != 0 || (flg & 0x20)) return {BadHeader, 0, 0};
    Outcome r = deflate(in + 2, in_size - 2, out, out_size);
    if (r.result != Ok) return r;
    size_t at = 2 + r.consumed;
    if (in_size - at < 4) return {Truncated, r.produced, 0};
    uint32_t want = uint32_t(in[at]) << 24 | uint32_t(in[at + 1]) << 16 | uint32_t(in[at + 2]) << 8 | in[at + 3];
    if (adler32(1, out, r.produced) != want) return {Parity, r.produced, 0};
    r.consumed = at + 4;
    return r;
}

uint32_t adler32(uint32_t adler, const uint8_t* p, size_t n) {
    constexpr uint32_t kBase = 65521;
    constexpr size_t kMax = 5536;  // 173 blocks of 32: the sums stay below 2^32 (zlib's NMAX is 5552)
    uint32_t a = adler & 0xffff, b = adler >> 16;
    const __m128i w_hi = _mm_setr_epi8(32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17);
    const __m128i w_lo = _mm_setr_epi8(16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
    const __m128i ones = _mm_set1_epi16(1), zero = _mm_setzero_si128();
    while (n >= 32) {
        size_t blocks = (n < kMax ? n : kMax) / 32;
        n -= blocks * 32;
        __m128i ps = zero, s1 = _mm_cvtsi32_si128(int(a)), s2 = _mm_cvtsi32_si128(int(b));
        do {
            __m128i d0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
            __m128i d1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
            p += 32;
            ps = _mm_add_epi32(ps, s1);
            s1 = _mm_add_epi32(s1, _mm_add_epi32(_mm_sad_epu8(d0, zero), _mm_sad_epu8(d1, zero)));
            s2 = _mm_add_epi32(s2, _mm_madd_epi16(_mm_maddubs_epi16(d0, w_hi), ones));
            s2 = _mm_add_epi32(s2, _mm_madd_epi16(_mm_maddubs_epi16(d1, w_lo), ones));
        } while (--blocks);
        s2 = _mm_add_epi32(s2, _mm_slli_epi32(ps, 5));
        s1 = _mm_add_epi32(s1, _mm_shuffle_epi32(s1, 0x4e));
        s1 = _mm_add_epi32(s1, _mm_shuffle_epi32(s1, 0xb1));
        s2 = _mm_add_epi32(s2, _mm_shuffle_epi32(s2, 0x4e));
        s2 = _mm_add_epi32(s2, _mm_shuffle_epi32(s2, 0xb1));
        a = uint32_t(_mm_cvtsi128_si32(s1)) % kBase;
        b = uint32_t(_mm_cvtsi128_si32(s2)) % kBase;
    }
    while (n--) {
        a += *p++;
        b += a;
    }
    return (b % kBase) << 16 | (a % kBase);
}

const char* name(Result r) {
    switch (r) {
    case Ok: return "ok";
    case BadHeader: return "bad zlib header";
    case BadData: return "bad deflate data";
    case Parity: return "Adler-32 mismatch";
    case Overflow: return "output larger than the destination";
    case Truncated: return "input ends inside the stream";
    }
    return "?";
}

}  // namespace xl_inflate
