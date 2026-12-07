// xshader: IR -> HLSL text, for both models (ir.h). The text is compiled by DXC ahead of time and cached; it is
// also what a person reads when a translation misbehaves, so it keeps the machine's register names and the
// code offsets of the blocks.
//
// Control flow: loops are real loops (a `while (true)` over the blocks of a backward branch's range); forward
// branches set `next`, the offset of the next block to run, and every block that can be skipped runs under
// `if (next <= its offset)`. That is exact for any control-flow graph, reducible or not. Blocks every thread
// passes exactly once are emitted bare at the top level, so that group barriers stand in uniform control flow.
#include <cassert>
#include <algorithm>
#include <bit>
#include <cstdarg>
#include <map>
#include <set>

#include "gfx10.h"
#include "lower.h"
#include "runtime_sampler.h"
#include "xshader.h"

// The d16 float arm's widening, as text (one source with the kernel that proves it: xl_half_widen.hlsli)
#define XL_HLSL_TEXT(...) #__VA_ARGS__
static const char kHalfWidenHlsl[] =
#include "xl_half_widen.hlsli"
    ;
static const char kUnorm8Hlsl[] =
#include "xl_unorm8.hlsli"
    ;
#undef XL_HLSL_TEXT

namespace xs {

namespace {

using ir::Opc;
using ir::Val;
using ir::VK;
namespace reg = gfx10::reg;

// The two f16 helpers of every program that rounds to half (xl_fma16, xl_f16_rne): the long forms, or for short_f16
// programs the shorter bodies of the same functions (README.md 11.24). One text each, emitted as is and cut into the
// exhaustive proof of xshader_gputest --f16-short-proof (xs::f16_helper_hlsl), so an edit of either is proven again.
const char* const kFma16Short = R"(// The same function with a shorter round-to-odd step (short_f16, README 11.24): when the sum is inexact (|e| > 0; a NaN
// error, which an infinite or NaN sum has, compares false) the sum's last bit is set after moving one step toward the
// exact value if their signs differ: (u - 1) | 1 is u for an odd u and u - 1 for an even one, u | 1 is u or u + 1.
// A finite sum has a finite error (the product of two halves is exact, at most 2^32), so this is the step above.
float xl_fma16(float a, float b, float c) {
    precise float p = a * b;
    precise float s = p + c;
    precise float bp = s - c;
    precise float e = (p - bp) + (c - (s - bp));
    uint u = asuint(s);
    if (abs(e) > 0.0) u = (u - ((asuint(e) ^ u) >> 31)) | 1u;
    return asfloat(u);
}
)";
const char* const kFma16Long = R"(// a * b + c of three halves (as floats), rounded to ODD at 32 bits: the product is exact (22 bits), TwoSum gives the sum's
// exact error, and an inexact sum gets its last bit set (toward the exact value). Rounding that to half once more is the
// correctly rounded half fma (v_fma_f16, v_fmac_f16, v_pk_fma_f16) in every rounding mode, since 24 >= 11 + 2 bits; a
// plain 32-bit fma rounded twice is not (1.5 * 0.667 + 2^-24: one f16 ulp off). Infinities and NaNs pass unchanged.
float xl_fma16(float a, float b, float c) {
    precise float p = a * b;
    precise float s = p + c;
    precise float bp = s - c;
    precise float e = (p - bp) + (c - (s - bp));
    uint u = asuint(s);
    if (e != 0.0 && (u & 1u) == 0u && (u & 0x7f800000u) != 0x7f800000u) u = ((asuint(e) ^ u) & 0x80000000u) != 0u ? u - 1u : u + 1u;
    return asfloat(u);
}
)";
const char* const kRneShort = R"(// The same function as the long form, without branches (short_f16, README 11.24; all 2^32 inputs compared on the GPU):
// the magnitude is clamped to 65536 (larger values and the infinity give the infinity), then one f32 add of
// K = 2^(max(E, -14) + 13) rounds it at the half's spacing (the sum lies in [K, 2K), whose spacing is the half's, and
// the add rounds to nearest even); the sum's mantissa is the half's significand counted from that binade, so adding
// (max(E, -14) + 14) << 10 gives the half's bits, a carry into the next binade or to the infinity included.
uint xl_f16_rne(float f) {
    uint u = asuint(f), a = u & 0x7fffffffu;
    uint am = min(a, 0x47800000u);
    uint e = max(am >> 23, 113u);
    precise float t = asfloat(am) + asfloat((e + 13u) << 23);
    uint h = (asuint(t) & 0x7fffffu) + ((e - 113u) << 10);
    if (a > 0x7f800000u) h = 0x7e00u | ((a >> 13) & 0x3ffu);
    return ((u >> 16) & 0x8000u) | h;
}
)";
const char* const kRneLong = R"(// float -> half rounded to nearest even, IEEE (v_cvt_f16_f32 and every 16-bit result): too large gives infinity.
// Not HLSL's f32tof16, which on the host truncates and saturates at 65504 (measured on the RTX 5080).
uint xl_f16_rne(float f) {
    uint u = asuint(f), s = (u >> 16) & 0x8000u, e = (u >> 23) & 0xffu, m = u & 0x7fffffu;
    if (e == 255u) return s | 0x7c00u | (m != 0u ? 0x200u | (m >> 13) : 0u);
    int ee = (int)e - 112;
    if (ee >= 31) return s | 0x7c00u;
    if (ee <= 0) {
        if (ee < -10) return s;
        uint mm = m | 0x800000u, sh = (uint)(14 - ee), r = mm >> sh, rem = mm & ((1u << sh) - 1u), hf = 1u << (sh - 1u);
        if (rem > hf || (rem == hf && (r & 1u) != 0u)) r++;
        return s | r;
    }
    uint r = ((uint)ee << 10) | (m >> 13), rem = m & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (r & 1u) != 0u)) r++;
    return s | r;
}
)";
const char* f16_helper_text(bool fma, bool short_form) {
    return fma ? (short_form ? kFma16Short : kFma16Long) : (short_form ? kRneShort : kRneLong);
}


std::string sfmt(const char* f, ...) {
    char buf[768];
    va_list a;
    va_start(a, f);
    vsnprintf(buf, sizeof buf, f, a);
    va_end(a);
    return buf;
}

struct Loop {
    size_t first, last;  // block indices
};

struct Hlsl {
    const ir::Function& f;
    const Container& c;
    const Program& g;
    std::string out;
    const bool wave;
    const uint32_t W;
    // Per-lane forms of the wave IR (README.md 11.11-11.14): 1 paired (a 32-lane host wave is one console wave, each host
    // lane runs console lanes l and l + 32 of a wave64 program; lane reads by wave intrinsics), 2 hybrid (one host thread
    // per console lane, lane reads through group memory at barriers). 0: the wave model (or the lane model).
    const int form;
    const bool pl;
    const uint32_t R;            // console lanes per host thread (2: paired wave64)
    mutable int cur_h = -1;      // paired wave64: the half being emitted (registers v<n>_<h>)
    std::string cur_snap;        // the snapshot a LaneRead of the current instruction reads (paired)
    int snap_id = 0;
    std::set<uint32_t> used_v, used_s, used_m, used_d;
    bool uses_pos = false, uses_face = false;  // pixel stage: SV_Position / SV_IsFrontFace needed
    bool uses_lane = false, uses_snap = false, has_branches = false;
    bool uses_extrema3_half = false;
    bool uses_gather_level = false;  // (translator 109) xl_gather_left, emitted only where used
    bool uses_f16_transcendental = false;
    bool unorm8_volume = false;     // a volume twin with an 8-bit UNORM selector (xl_unorm_8888, translator 114)
    bool uses_half_widen = false;   // a d16 image store with a float arm (xl_half_to_float, translator 114)
    bool keep_lane_loops = false;
    bool packed_volume = false;
    bool channel_class = false;  // a Texture2D read declared both ways (translate.cpp channel_classes)
    std::string refusal;         // set by a statement the emitter cannot express: emit_hlsl returns no text then
    std::vector<Loop> loops;
    std::vector<bool> uniform;
    struct BarrierPair {
        const ir::Stmt* left;
        const ir::Stmt* right;
    };
    std::vector<BarrierPair> barrier_pairs;
    size_t publish_mesh_counts = SIZE_MAX;


    std::map<uint32_t, std::string> listing;  // code offset -> the machine instruction, for the comments
    // Resources from the descriptor heap are locals taken at each use (obj): their declarations for the statement
    // being emitted, and the locals already declared for it (one per resource and index)
    mutable std::string heap_pre;
    mutable std::map<std::pair<int, uint32_t>, std::string> heap_seen;
    mutable uint32_t heap_n = 0;

    const HwStage stage;

    Hlsl(const ir::Function& fn, const Container& cn, const Program& p)
        : f(fn), c(cn), g(p), wave(fn.wave), W(fn.wave_size), form(fn.wave ? fn.form : 0), pl(form != 0),
          R(fn.wave && fn.form == 1 && fn.wave_size == 64 ? 2u : 1u), stage((HwStage)fn.stage) {
        std::vector<uint8_t> code = translated_code(p);
        for (auto& in : gfx10::decode_all(code, p.wave32).insts) {
            std::string t = gfx10::to_string(in, p.wave32), o;
            for (char c : t)
                if (!(c == ' ' && !o.empty() && o.back() == ' ')) o += c;
            listing[in.offset] = o;
        }
    }
    std::string note(uint32_t offset) const {
        auto it = listing.find(offset);
        return sfmt("// +0x%x  ", offset) + (it == listing.end() ? std::string("?") : it->second);
    }

    void line(int depth, const std::string& s) {
        out.append((size_t)depth * 4, ' ');
        out += s;
        out += '\n';
    }

    // ---- names ----
    std::string res_name(int i) const {
        auto& r = f.resources[i];
        if (r.root_type == 0) return sfmt("xl_p%u_rc", r.root_param);
        if (r.root_type == 4) return sfmt("xl_ss%u", r.table_index);  // static sampler number n of the root signature
        if (r.root_type == 5 || r.root_type == 6) return sfmt("xl_h%u", r.table_index);  // from the heap (local)
        return sfmt("xl_p%u_%c%u", r.root_param, r.cls == 0 ? 't' : r.cls == 1 ? 'u' : r.cls == 2 ? 'b' : 's', r.table_index);
    }
    static std::string sname(uint32_t n) {
        switch (n) {
            case reg::vcc_lo: return "vcc_lo";
            case reg::vcc_hi: return "vcc_hi";
            case reg::exec_lo: return "exec_lo";
            case reg::exec_hi: return "exec_hi";
            default: return sfmt("s%u", n);
        }
    }
    // The lane's bit of the mask in the scalar pair n (wave model).
    std::string bit(uint32_t n, const std::string& lane) const {
        if (W == 32) return sfmt("(((%s >> (%s)) & 1u) != 0u)", sname(n).c_str(), lane.c_str());
        return sfmt("xl_bit(%s, %s, %s)", sname(n).c_str(), sname(n + 1).c_str(), lane.c_str());
    }
    // Per-lane forms: vector register n of the wave's lane `idx` (a wave scalar), read at a site (hybrid: the value slots
    // published there; paired: the host wave's lanes).
    std::string lane_value(uint32_t n, const std::string& idx) const {
        if (form == 2) return sfmt("XL_V(xl_g - 1u, (%s) & %uu)", idx.c_str(), W - 1);
        if (R == 2) return sfmt("xl_pr(v%u_0, v%u_1, %s)", n, n, idx.c_str());
        return sfmt("WaveReadLaneAt(v%u, (%s) & 31u)", n, idx.c_str());
    }
    std::string name(const Val& v) const {
        switch (v.k) {
            case VK::V:
                if (pl) return R == 2 ? sfmt("v%u_%d", v.n, cur_h) : sfmt("v%u", v.n);
                return wave ? sfmt("v%u[l]", v.n) : sfmt("v%u", v.n);
            case VK::S: return sname(v.n);
            case VK::M:
                if (wave) return bit(v.n, "l");
                return v.n == reg::vcc_lo ? "vcc" : v.n == reg::exec_lo ? "exec" : sfmt("m%u", v.n);
            case VK::Scc: return "scc";
            case VK::T: return sfmt("t%u", v.n);
            case VK::B: return sfmt("b%u", v.n);
            case VK::Imm: return v.n < 10 ? sfmt("%uu", v.n) : sfmt("0x%xu", v.n);
            case VK::BImm: return v.n ? "true" : "false";
            case VK::Lane: return wave ? "l" : "xl_lane";
            case VK::Q: return sfmt("q%u", v.n);
            case VK::D: return sfmt("xl_d%u", v.n);
            default: return "?";
        }
    }
    std::string u(const Val& v) const { return name(v); }
    std::string i(const Val& v) const { return "(int)" + name(v); }
    // A float read: the register's bits as a float, with the operand's abs/neg applied.
    std::string fl(const Val& v) const {
        std::string s = "asfloat(" + name(v) + ")";
        if (v.abs) s = "abs(" + s + ")";
        if (v.neg) s = "(-" + s + ")";
        return s;
    }
    static std::string bits(const std::string& e) { return "asuint(" + e + ")"; }

    // Element access of a buffer: structured buffers by element and dword, dword buffers (kind 11) by byte address.
    // Dword buffers (translator 118, README.md 0 "Buffers are read as dwords"): (RW)StructuredBuffer<uint> (or <int>,
    // signed_dwords) bound to a stride-4 view that starts at the title view's byte; byte address a reads element a >> 2,
    // the dword the console reads (the two low bits ignored); the address is exactly the console's (index * stride +
    // offset + imm, uint32), only shifted. A constant address is folded.
    std::string dword_cell(const ir::Stmt& s) const {
        auto& r = f.resources[s.res];
        std::string n = obj(s);
        if (s.a.is_imm(0) && s.b.k == VK::Imm) return n + sfmt("[%uu]", (s.b.n + s.imm) >> 2);
        std::string byte = s.b.k == VK::Imm ? sfmt("%uu", s.b.n + s.imm) : s.imm ? sfmt("(%s + %uu)", u(s.b).c_str(), s.imm) : u(s.b);
        std::string addr = s.a.is_imm(0) ? byte : "(" + u(s.a) + sfmt(" * %uu + ", r.stride > 1 ? r.stride : 1) + byte + ")";
        return n + "[" + addr + " >> 2]";
    }
    std::string buffer(const ir::Stmt& s) const {
        auto& r = f.resources[s.res];
        // (translator 132) a routed root view: byte offset + immediate in 64 bits, no 32-bit wrap (translate.cpp
        // root_far_route proved element 0); xl_rf<i> reads it directly inside the bind's room, else through the directory
        if (r.root_far == RootFarRouted && s.op == Opc::BufLoad) {
            const std::string o = s.b.k == VK::Imm ? sfmt("%lluull", (unsigned long long)s.b.n + s.imm)
                                  : s.imm         ? sfmt("((uint64_t)%s + %uu)", u(s.b).c_str(), s.imm)
                                                  : sfmt("(uint64_t)%s", u(s.b).c_str());
            return sfmt("xl_rf%u(%s)", r.root_param, o.c_str());
        }
        std::string n = obj(s);
        std::string byte = s.b.k == VK::Imm ? sfmt("%uu", s.b.n + s.imm) : s.imm ? sfmt("(%s + %uu)", u(s.b).c_str(), s.imm) : u(s.b);
        if (r.kind == 11) {  // a dword buffer
            const std::string cell = dword_cell(s);
            if (s.op == Opc::BufLoad) return r.signed_dwords ? "(uint)" + cell : cell;
            return cell + " = " + (r.signed_dwords ? "(int)" : "") + u(s.c);
        }
        std::string elem = u(s.a), field;
        if (r.stride == 4) {
            if (!(s.b.k == VK::Imm && s.b.n + s.imm == 0)) elem = "(" + elem + " + (" + byte + " >> 2))";
        } else {
            // element index plus whole elements of the byte offset; the rest selects the dword
            if (s.b.k == VK::Imm) {
                uint32_t bo = s.b.n + s.imm;
                if (bo / r.stride) elem = "(" + elem + sfmt(" + %uu)", bo / r.stride);
                field = sfmt(".w[%u]", bo % r.stride / 4);
            } else {
                elem = "(" + elem + " + " + byte + sfmt(" / %uu)", r.stride);
                field = sfmt(".w[(%s %% %uu) >> 2]", byte.c_str(), r.stride);
            }
        }
        return n + "[" + elem + "]" + field;
    }
    // Root views past their run (translator 132, README.md "Root views past their run (132)"; only in programs with a
    // routed root view, so every other program's text is unchanged). The console reads a root SRV through a descriptor of
    // 4 GiB (NUM_RECORDS -1, raw bounds: a dword at byte offset o reads 0 when o + 4 > 0xffffffff), at title address
    // base + (o & ~3). The host's root view is the region the bind resolved: the device passes, per root parameter i,
    // the title address and the room (bytes from the address to the region's end, a multiple of 4, saturated at
    // 0xfffffffc; 0: nothing direct) in three root constants (b<i>, space kRootFarSpace). A read inside the room takes the
    // host view as before 132; a read past it goes by title address through the raw-window directory (xl_lookup, the
    // directory copy of this execution; xl_homes: the physical buffers). An unmapped title address reads 0 (as
    // xl_buffer_dword). xl_root_far keeps the lane's last row (slot, offset, bytes left) and its address: one directory
    // copy per execution is immutable, so a later read in the same row is the row's byte (exact); the memo is tested as
    // d <= bytes left - 4 (a read 4 bytes BELOW the memo's address wraps d to 2^64 - 4, which the form d + 4 > bytes left
    // would have taken for a hit).
    void root_far_declarations() {
        bool helper = false;
        for (size_t k = 0; k < f.resources.size(); k++) {
            const auto& r = f.resources[k];
            if (r.root_far != RootFarRouted || r.root_type != 1 || r.kind != 11) continue;
            if (!helper) {
                helper = true;
                out += R"(static uint64_t xl_rfm_base = 0;
static uint3 xl_rfm = 0u;
uint xl_root_far(uint64_t addr) {
    uint64_t d = addr - xl_rfm_base;
    if (xl_rfm.z < 4u || d > (uint64_t)(xl_rfm.z - 4u)) {
        uint3 a = xl_lookup(addr, false);
        if (a.z < 4u) return 0u;
        xl_rfm_base = addr;
        xl_rfm = a;
        d = 0;
    }
    return xl_homes[NonUniformResourceIndex(xl_rfm.x)].Load(xl_rfm.y + (uint)d);
}
)";
            }
            const unsigned i = r.root_param;
            const std::string n = res_name((int)k);
            out += sfmt("cbuffer xl_rf%u_cb : register(b%u, space%u) { uint xl_rf%u_lo, xl_rf%u_hi, xl_rf%u_room; };\n", i, i,
                        kRootFarSpace, i, i, i);
            out += sfmt("uint xl_rf%u(uint64_t o) {\n"
                        "    if (o > 0xfffffffbull) return 0u;\n"
                        "    uint b = (uint)o & ~3u;\n"
                        "    [branch] if (xl_rf%u_room >= 4u && b <= xl_rf%u_room - 4u) return %s[b >> 2];\n"
                        "    return xl_root_far(((((uint64_t)xl_rf%u_hi) << 32) | xl_rf%u_lo) + b);\n"
                        "}\n", i, i, i, n.c_str(), i, i);
        }
    }
    std::string lds_address(const ir::Stmt& s) const {
        return s.imm ? sfmt("(%s + %uu)", u(s.a).c_str(), s.imm) : u(s.a);
    }
    std::string lds(const ir::Stmt& s) const { return "(" + lds_address(s) + " >> 2)"; }
    // LDS past the group's allocation (RDNA2 ISA 3.6.1; lower.cpp lds_allocation): a read gives 0, a write or
    // atomic has no effect, an atomic returns 0. When the host's group shared memory has room, two cells follow the
    // allocation's n dwords: xl_lds[n] holds 0 for the whole group (every thread writes 0 there at entry, nothing
    // else ever writes it), and a read past the allocation is clamped onto it; xl_lds[n + 1] absorbs atomics past
    // the allocation. A read or an atomic then costs one min, as the old clamp to the last dword did; guarding
    // atomics with a branch made an LDS-bound wave-model program 16 % slower (README.md, "LDS bounds"). Without room
    // (an allocation of 32 KiB, a mesh stage of 28 KiB) the accesses compare instead.
    bool lds_spare() const {
        return f.lds_dwords && (f.lds_dwords + 2) * 4 <= (stage == HwStage::MS ? 28672u - 8u : 32768u);
    }
    std::string lds_read(const ir::Stmt& s) const {
        if (lds_spare()) return sfmt("xl_lds[min(%s, %uu)]", lds(s).c_str(), f.lds_dwords);
        // the index is clamped as well: an access the host compiler may assume in bounds would let it drop the compare
        return sfmt("(%s < %uu ? xl_lds[min(%s, %uu)] : 0u)", lds(s).c_str(), f.lds_dwords, lds(s).c_str(), f.lds_dwords - 1);
    }

    std::string rhs(const ir::Stmt& s) const {
        const Val &a = s.a, &b = s.b, &c = s.c;
        switch (s.op) {
            case Opc::Copy: return a.neg || a.abs ? bits(fl(a)) : u(a);
            case Opc::Add: return u(a) + " + " + u(b);
            case Opc::Sub: return u(a) + " - " + u(b);
            case Opc::Mul: return u(a) + " * " + u(b);
            case Opc::MulHiU: return "xl_mulhi_u(" + u(a) + ", " + u(b) + ")";
            case Opc::MulHiS: return "xl_mulhi_s(" + u(a) + ", " + u(b) + ")";
            case Opc::And: return u(a) + " & " + u(b);
            case Opc::Or: return u(a) + " | " + u(b);
            case Opc::Xor: return u(a) + " ^ " + u(b);
            case Opc::Not: return "~" + u(a);
            case Opc::Shl: return u(a) + " << (" + u(b) + " & 31u)";
            case Opc::LShr: return u(a) + " >> (" + u(b) + " & 31u)";
            case Opc::AShr: return "(uint)(" + i(a) + " >> (" + u(b) + " & 31u))";
            case Opc::UMin: return "min(" + u(a) + ", " + u(b) + ")";
            case Opc::UMax: return "max(" + u(a) + ", " + u(b) + ")";
            case Opc::SMin: return "(uint)min(" + i(a) + ", " + i(b) + ")";
            case Opc::SMax: return "(uint)max(" + i(a) + ", " + i(b) + ")";
            case Opc::BfeU: return "xl_bfe_u(" + u(a) + ", " + u(b) + ", " + u(c) + ")";
            case Opc::BfeS: return "xl_bfe_s(" + u(a) + ", " + u(b) + ", " + u(c) + ")";
            case Opc::PopCnt: return "countbits(" + u(a) + ")";
            case Opc::WaveId:
                if (pl) return "xl_w";
                if (stage == HwStage::CS) {
                    if (wave) return "xl_tid.x";
                    return sfmt("((xl_tid.x + xl_tid.y * %uu + xl_tid.z * %uu) / %uu)",
                                f.threads[0], f.threads[0] * f.threads[1], W);
                }
                return sfmt("(xl_tid.x / %uu)", W);
            case Opc::FindLsb: return "firstbitlow(" + u(a) + ")";
            case Opc::PermB: return "xl_perm_b32(" + u(a) + ", " + u(b) + ", " + u(c) + ")";
            case Opc::FAdd: return bits(fl(a) + " + " + fl(b));
            case Opc::FSub: return bits(fl(a) + " - " + fl(b));
            case Opc::FMul: return bits(fl(a) + " * " + fl(b));
            case Opc::FMulLegacy: return bits("xl_mul_legacy(" + fl(a) + ", " + fl(b) + ")");
            case Opc::FMa: return bits("mad(" + fl(a) + ", " + fl(b) + ", " + fl(c) + ")");
            case Opc::FMa16: return bits("xl_fma16(" + fl(a) + ", " + fl(b) + ", " + fl(c) + ")");
            case Opc::FMin: return bits("min(" + fl(a) + ", " + fl(b) + ")");
            case Opc::FMax: return bits("max(" + fl(a) + ", " + fl(b) + ")");
            case Opc::FSqrt: return bits("sqrt(" + fl(a) + ")");
            case Opc::FRsq: return bits("rsqrt(" + fl(a) + ")");
            case Opc::FRcp: return bits("rcp(" + fl(a) + ")");
            case Opc::FFloor: return bits("floor(" + fl(a) + ")");
            case Opc::FCeil: return bits("ceil(" + fl(a) + ")");
            case Opc::FTrunc: return bits("trunc(" + fl(a) + ")");
            case Opc::FRoundEven: return bits("round(" + fl(a) + ")");
            case Opc::FFract: return bits("frac(" + fl(a) + ")");
            case Opc::FSat: return bits("saturate(" + fl(a) + ")");
            case Opc::FLog2: return bits("log2(" + fl(a) + ")");
            case Opc::FExp2: return bits("exp2(" + fl(a) + ")");
            case Opc::FSinRev: return bits("sin(" + fl(a) + " * 6.28318548f)");
            case Opc::FCosRev: return bits("cos(" + fl(a) + " * 6.28318548f)");
            case Opc::CubeId: case Opc::CubeSc: case Opc::CubeTc: case Opc::CubeMa: {
                static const char* fn[4] = {"xl_cubeid", "xl_cubesc", "xl_cubetc", "xl_cubema"};
                return bits(std::string(fn[(int)s.op - (int)Opc::CubeId]) + "(" + fl(a) + ", " + fl(b) + ", " + fl(c) + ")");
            }
            case Opc::F16ToF32: return bits("f16tof32(" + u(a) + " & 0xffffu)");
            case Opc::FExtrema3Half: return "xl_extrema3_f16(" + u(a) + ", " + u(b) + ", " + u(c) +
                                           (s.aux & 2 ? ", true" : ", false") + (s.aux & 1 ? ", true" : ", false") +
                                           (s.aux & 4 ? ", true)" : ", false)");
            case Opc::F32ToF16: return "xl_f16_rne(" + fl(a) + ")";
            case Opc::F16Transc: return sfmt("xl_f16_transcendental(%s, %uu)", u(a).c_str(), (uint32_t)s.aux);
            case Opc::F32ToF16Rtz: return "xl_f16_rtz(" + fl(a) + ")";
            case Opc::Ldexp:  // in two halves, so that a scale outside the float range stays exact (2^-150 * 2^200)
                return bits("ldexp(ldexp(" + fl(a) + ", (float)((int)" + u(b) + " / 2)), (float)((int)" + u(b) + " - (int)" + u(b) + " / 2))");
            case Opc::PackF16Rtz: return "(xl_f16_rtz(" + fl(a) + ") | (xl_f16_rtz(" + fl(b) + ") << 16))";
            case Opc::NormU16: return "xl_norm16(" + fl(a) + ", false)";
            case Opc::NormS16: return "xl_norm16(" + fl(a) + ", true)";
            case Opc::NormToF: return sfmt("asuint(%s(%s, %uu))", s.imm ? "xl_snorm_f" : "xl_unorm_f", u(a).c_str(), (uint32_t)s.aux);
            case Opc::BitRev: return "reversebits(" + u(a) + ")";
            case Opc::Ffbh: return "xl_ffbh(" + u(a) + ")";
            case Opc::FfbhS: return "xl_ffbh_s(" + u(a) + ")";
            case Opc::AlignBit: return "xl_alignbit(" + u(a) + ", " + u(b) + ", " + u(c) + ")";
            case Opc::Shift64: return sfmt("xl_sh64(%s, %s, %s, %uu).%c", u(a).c_str(), u(b).c_str(), u(c).c_str(), s.aux, s.imm ? 'y' : 'x');
            case Opc::BitRep: return "xl_bitrep(" + u(a) + ")";
            case Opc::CmpClass16: return "(((" + u(b) + " >> xl_fclass16(" + u(a) + ")) & 1u) != 0u)";
            case Opc::CmpClass32: return "(((" + u(b) + " >> xl_fclass32(" + u(a) + ")) & 1u) != 0u)";
            case Opc::Bfi: return "((" + u(a) + " & " + u(b) + ") | (~" + u(a) + " & " + u(c) + "))";
            case Opc::Extract: return sfmt("%s.%c", name(a).c_str(), "xyzw"[s.imm & 3]);
            case Opc::ProgramLoad: {
                const size_t size = f.program_tables[s.imm].size() * 4;
                if (s.b.n >= size) return "0u";
                // Check before adding the unaligned part of the SMEM immediate.
                // The index addition is in range whenever the byte test succeeds.
                if (s.aux) return sfmt("(%s < %uu ? xl_program%u[((%s + %uu) >> 2) + %uu] : 0u)",
                                       u(a).c_str(), unsigned(size - s.b.n) - s.aux, s.imm,
                                       u(a).c_str(), s.aux, s.b.n / 4);
                return sfmt("(%s < %uu ? xl_program%u[(%s >> 2) + %uu] : 0u)",
                            u(a).c_str(), unsigned(size - s.b.n), s.imm, u(a).c_str(), s.b.n / 4);
            }
            case Opc::PackedAny: return f.light_sections ? "xl_pack_any(" + name(a) + ", xl_peer)" : "xl_quad_any(" + name(a) + ")";
            case Opc::LightReduce: {
                const char* op = s.imm == 0 ? "min" : s.imm == 1 ? "max" : "or";
                return sfmt("xl_light_%s(%s, xl_peer)", op, u(a).c_str());
            }
            case Opc::QuadAny: return "xl_quad_any(" + name(a) + ")";
            case Opc::QuadRead:
                if (b.k == VK::Imm) return sfmt("QuadReadLaneAt(%s, %uu)", u(a).c_str(), b.n & 3);
                return "xl_quad_read(" + u(a) + ", " + u(b) + " & 3u)";
            case Opc::QuadBit: return "xl_quad_bit(" + name(a) + ", " + u(b) + " & 3u)";
            case Opc::UToF: return bits("(float)" + u(a));
            case Opc::SToF: return bits("(float)" + i(a));
            case Opc::FToU: return "xl_ftou(" + fl(a) + ")";
            case Opc::FToS: return "xl_ftoi(" + fl(a) + ")";
            case Opc::Select: return name(c) + " ? " + u(a) + " : " + u(b);
            case Opc::CmpEq: return u(a) + " == " + u(b);
            case Opc::CmpNe: return u(a) + " != " + u(b);
            case Opc::CmpLtU: return u(a) + " < " + u(b);
            case Opc::CmpLeU: return u(a) + " <= " + u(b);
            case Opc::CmpGtU: return u(a) + " > " + u(b);
            case Opc::CmpGeU: return u(a) + " >= " + u(b);
            case Opc::CmpLtS: return i(a) + " < " + i(b);
            case Opc::CmpLeS: return i(a) + " <= " + i(b);
            case Opc::CmpGtS: return i(a) + " > " + i(b);
            case Opc::CmpGeS: return i(a) + " >= " + i(b);
            case Opc::FCmpLt: return fl(a) + " < " + fl(b);
            case Opc::FCmpEq: return fl(a) + " == " + fl(b);
            case Opc::FCmpLe: return fl(a) + " <= " + fl(b);
            case Opc::FCmpGt: return fl(a) + " > " + fl(b);
            case Opc::FCmpGe: return fl(a) + " >= " + fl(b);
            case Opc::FCmpLg: return "(" + fl(a) + " < " + fl(b) + " || " + fl(a) + " > " + fl(b) + ")";
            case Opc::FCmpNge: return "!(" + fl(a) + " >= " + fl(b) + ")";
            case Opc::FCmpNgt: return "!(" + fl(a) + " > " + fl(b) + ")";
            case Opc::FCmpNle: return "!(" + fl(a) + " <= " + fl(b) + ")";
            case Opc::FCmpNlt: return "!(" + fl(a) + " < " + fl(b) + ")";
            case Opc::FCmpNeq: return "!(" + fl(a) + " == " + fl(b) + ")";
            case Opc::FCmpNlg: return "!(" + fl(a) + " < " + fl(b) + " || " + fl(a) + " > " + fl(b) + ")";
            case Opc::FCmpO: return "!(isnan(" + fl(a) + ") || isnan(" + fl(b) + "))";
            case Opc::FCmpU: return "(isnan(" + fl(a) + ") || isnan(" + fl(b) + "))";
            case Opc::BCopy: return name(a);
            case Opc::BAnd: return name(a) + " && " + name(b);
            case Opc::BOr: return name(a) + " || " + name(b);
            case Opc::BXor: return name(a) + " != " + name(b);
            case Opc::BAndNot: return name(a) + " && !" + name(b);
            case Opc::BOrNot: return name(a) + " || !" + name(b);
            case Opc::BNot: return "!" + name(a);
            case Opc::BSelect: return name(c) + " ? " + name(a) + " : " + name(b);
            case Opc::MbCnt:
                return "countbits(" + u(a) + " & " + (s.imm ? "(l > 32u ? (1u << ((l - 32u) & 31u)) - 1u : 0u)" : "(l >= 32u ? 0xffffffffu : (1u << l) - 1u)") +
                       ") + " + u(b);
            case Opc::ReadLane:
                if (pl) return lane_value(a.n, u(b));
                return sfmt("v%u[%s & %uu]", a.n, u(b).c_str(), W - 1);
            case Opc::ReadFirst:
                if (pl) return lane_value(a.n, W == 64 ? "xl_first(exec_lo, exec_hi)" : "(exec_lo != 0u ? firstbitlow(exec_lo) : 0u)");
                if (f.light_sections) return sfmt("xl_pack_first(v%u, exec, xl_peer)", a.n);
                if (f.quad) return sfmt("xl_quad_first(v%u, exec)", a.n);
                return W == 64 ? sfmt("v%u[xl_first(exec_lo, exec_hi)]", a.n) : sfmt("v%u[exec_lo != 0u ? firstbitlow(exec_lo) : 0u]", a.n);
            case Opc::LaneRead:
                if (form == 2) return sfmt("XL_V(xl_g - 1u, %s & %uu)", u(b).c_str(), W - 1);
                if (form == 1) return R == 2 ? "xl_pr(" + cur_snap + "_0, " + cur_snap + "_1, " + u(b) + ")" : "WaveReadLaneAt(" + cur_snap + ", " + u(b) + " & 31u)";
                return sfmt("xl_snap[%s & %uu]", u(b).c_str(), W - 1);
            case Opc::LaneBit: return bit(a.n, "(" + u(b) + sfmt(" & %uu)", W - 1));
            case Opc::CbLoad: {
                std::string n = obj(s);
                if (f.resources[s.res].root_type == 0) return sfmt("%s%u", n.c_str(), s.imm / 4);  // a root constant (spilled)
                if (f.resources[s.res].kind == 11) {
                    // a constant buffer of a table or the heap, read as dwords (translate.cpp, raw_buffers): the byte
                    // address's dword, as the scalar unit takes it; past the view's end the host reads 0, as the console does
                    const char* cast = f.resources[s.res].signed_dwords ? "(uint)" : "";
                    if (a.k == VK::Imm) return sfmt("%s%s[%uu]", cast, n.c_str(), (a.n + s.imm) >> 2);
                    return sfmt("%s%s[(%s + %uu) >> 2]", cast, n.c_str(), u(a).c_str(), s.imm);
                }
                n +=f.resources[s.res].root_type == 5 ? ".w" : "_w";  // the heap's ConstantBuffer<xl_h<k>_cb>: its member
                if (a.k == VK::Imm) return sfmt("%s[%u].%c", n.c_str(), (a.n + s.imm) / 16, "xyzw"[(a.n + s.imm) / 4 & 3]);
                return sfmt("%s[((%s + %uu) >> 4) & 4095u][((%s + %uu) >> 2) & 3u]", n.c_str(), u(a).c_str(), s.imm, u(a).c_str(), s.imm);
            }
            case Opc::BufLoad: return buffer(s);
            case Opc::FmtLoad: {
                const auto& r = f.resources[s.res];
                std::string n = obj(s), e = n + "[" + u(a) + "]." + "xyzw"[s.imm & 3];
                // translator 123: RWBuffer<uint> of a typed buffer atomic, channel x only (translate.cpp raw_buffers)
                if (r.typed_atomic) return n + "[" + u(a) + "]";
                if (r.class_bit >= 0) {
                    // channel class (translate.cpp graphics_channel_classes): the declaration that matches the bound view
                    const std::string twin = n + "_i[" + u(a) + "]." + "xyzw"[s.imm & 3];
                    return sfmt("((xl_channel_class & %uu) != 0u ? ", 1u << r.class_bit) + bits(e) + " : " + twin + ")";
                }
                return r.is_float == 1 ? bits(e) : e;
            }
            case Opc::ImgLoad: {
                const auto& r = f.resources[s.res];
                const std::string n = obj(s);
                auto access = [&](const std::string& view) {
                    std::string e;
                    if (s.aux == 1) {  // 1D: a, mip c
                        e = r.cls == 1 ? view + "[" + u(a) + "]" : view + ".Load(int2(" + u(a) + ", " + u(c) + "))";
                    } else if (s.x.empty()) {  // 2D: a, b, mip c
                        e = r.cls == 1 ? view + "[uint2(" + u(a) + ", " + u(b) + ")]" : view + ".Load(int3(" + u(a) + ", " + u(b) + ", " + u(c) + "))";
                    } else {  // three coordinates and the mip level in x
                        e = r.cls == 1 ? view + "[uint3(" + u(s.x[0]) + ", " + u(s.x[1]) + ", " + u(s.x[2]) + ")]"
                                       : view + ".Load(int4(" + u(s.x[0]) + ", " + u(s.x[1]) + ", " + u(s.x[2]) + ", " + u(s.x[3]) + "))";
                    }
                    return e + "." + "xyzw"[s.imm & 3];
                };
                const std::string e = access(n);
                if (r.class_bit >= 0) {
                    // channel class (translate.cpp channel_classes; every dimension since translator 104): the
                    // declaration that matches the bound view
                    return sfmt("((xl_channel_class & %uu) != 0u ? ", 1u << r.class_bit) + bits(e) + " : " + access(n + "_i") + ")";
                }
                return r.is_float == 1 ? bits(e) : e;
            }
            case Opc::LdsLoad: return lds_read(s);
            case Opc::StageIn: {
                uint32_t row = s.imm & 0xff, ch = s.imm >> 8 & 3;
                if (s.aux == (uint8_t)ir::StageInKind::MeshGroupBase) return sfmt("(xl_gid.x * %uu)", f.threads[0]);
                if (stage == HwStage::VS && g.offline_gfx) {
                    // offline vertex stage: element `row` of the host input layout (README.md, 2b)
                    if (row >= f.vertex_inputs.size()) return "0u";
                    std::string e = f.vertex_inputs[row].format ? sfmt("xl_in.e%u.%c", row, "xyzw"[ch]) : sfmt("xl_in.e%u", row);
                    uint8_t ct = f.vertex_inputs[row].comp_type;
                    return ct == 3 ? bits(e) : ct == 2 ? "(uint)" + e : e;
                }
                if (stage == HwStage::VS) {
                    // the signature element that holds this channel of the row
                    for (size_t k = 0; k < this->c.isg.size(); k++) {
                        auto& el = this->c.isg[k];
                        if (el.reg != row || !(el.mask >> ch & 1)) continue;
                        int ci = 0;
                        for (uint32_t q = 0; q < ch; q++) ci += el.mask >> q & 1;
                        std::string e = sfmt("xl_in.e%zu.%c", k, "xyzw"[ci]);
                        return el.comp_type == 3 ? bits(e) : el.comp_type == 2 ? "(uint)" + e : e;
                    }
                    // a channel the title's signature does not have: the fetch default
                    return ch == 3 ? "0x3f800000u" : "0u";
                }
                if (s.aux == (uint8_t)ir::StageInKind::Position) return bits(pos_name() + "." + "xyzw"[ch]);
                if (s.aux == (uint8_t)ir::StageInKind::Half16) {
                    uint32_t hi = s.imm >> 10 & 1;
                    std::string v[3];
                    for (int k = 0; k < 3; k++)
                        v[k] = sfmt("f16tof32(asuint(GetAttributeAtVertex(xl_in.r%u, %d).%c)%s)", row, k, "xyzw"[ch & 3], hi ? " >> 16" : "");
                    std::string b = sfmt("xl_in.xl_bary%u", s.a.n);
                    return bits(sfmt("xl_interp16(%s, %s, %s, %s)", v[0].c_str(), v[1].c_str(), v[2].c_str(), b.c_str()));
                }
                // front face: a positive float and a non-zero integer when front facing, 0 otherwise (assumed; the
                // console compiler tests it as an integer, README.md)
                if (s.aux == (uint8_t)ir::StageInKind::Face) return "(xl_in.xl_face ? 0x3f800000u : 0u)";
                // POS_FIXED_PT: the pixel's integer coordinates, x in the low and y in the high 16 bits
                if (s.aux == (uint8_t)ir::StageInKind::PixelCoord)
                    return "(((uint)" + pos_name() + ".x & 0xffffu) | ((uint)" + pos_name() + ".y << 16))";
                std::string e = sfmt("xl_in.r%u.%c", row, "xyzw"[ch]);
                // a centroid read of an input declared at the centre (it is read both ways)
                if ((s.aux == (uint8_t)ir::StageInKind::Centroid || s.aux == (uint8_t)ir::StageInKind::LinearCentroid) && declared_kind(row) != s.aux)
                    e = sfmt("EvaluateAttributeCentroid(xl_in.r%u).%c", row, "xyzw"[ch]);
                int ct = row_type(this->c.isg, row);
                return ct == 3 ? bits(e) : ct == 2 ? "(uint)" + e : e;
            }
            default: return "?";
        }
    }

    // How a pixel input row is declared: its kind, or the centre when the code reads it at the centre and the centroid.
    uint8_t declared_kind(uint32_t row) const {
        bool center = false, lcenter = false;
        uint8_t any = 0xff;
        for (auto& b : f.blocks)
            for (auto& s : b.stmts)
                if (s.op == Opc::StageIn && (s.imm & 0xff) == row && s.aux != (uint8_t)ir::StageInKind::Position && s.aux != (uint8_t)ir::StageInKind::Face &&
                    s.aux != (uint8_t)ir::StageInKind::PixelCoord) {
                    any = s.aux == (uint8_t)ir::StageInKind::Half16 ? (uint8_t)ir::StageInKind::Flat : s.aux;
                    center = center || s.aux == (uint8_t)ir::StageInKind::Center;
                    lcenter = lcenter || s.aux == (uint8_t)ir::StageInKind::LinearCenter;
                }
        return center ? (uint8_t)ir::StageInKind::Center : lcenter ? (uint8_t)ir::StageInKind::LinearCenter : any;
    }
    // The pixel input that holds SV_Position: the signature's own row, or a member of ours.
    std::string pos_name() const {
        for (auto& el : c.isg)
            if (el.sysval == 1) return sfmt("xl_in.r%u", el.reg);
        return "xl_in.xl_pos";
    }
    static bool has_position(const std::vector<SigElement>& sig) {
        for (auto& el : sig)
            if (el.sysval == 1) return true;
        return false;
    }
    // A pixel output of the signature by its semantic (SV_Target n, SV_Depth...).
    const SigElement* output(const char* semantic, uint32_t index) const {
        for (auto& el : c.osg)
            if (_stricmp(el.name.c_str(), semantic) == 0 && el.index == index) return &el;
        return nullptr;
    }
    // signatures: one row per register
    static int row_type(const std::vector<SigElement>& sig, uint32_t row) {
        for (auto& el : sig)
            if (el.reg == row) return (int)el.comp_type;
        return 3;
    }
    static uint32_t position_row(const std::vector<SigElement>& sig) {
        for (auto& el : sig)
            if (el.sysval == 1) return el.reg;
        return 0;
    }
    // Rows of a signature as a struct, one member per register in register order, so that both stages of a
    // pipeline get the same registers whatever the title packed into them.
    std::string rows_struct(const char* name, const std::vector<SigElement>& sig, bool pixel_input) const {
        uint32_t top = 0;
        std::set<uint32_t> rows;
        for (auto& el : sig) {
            // system values the pixel stage receives in registers of its own (front face, sample index...) are not rows;
            // clip and cull distances are members of their own (xl_cd, from the pos1/pos2 exports)
            if (pixel_input && el.sysval != 0 && el.sysval != 1) continue;
            if (el.sysval == 2 || el.sysval == 3) continue;
            top = std::max(top, el.reg + 1);
            rows.insert(el.reg);
        }
        std::map<uint32_t, ir::StageInKind> how;
        for (auto& b : f.blocks)
            for (auto& s : b.stmts)
                if (s.op == Opc::StageIn && declared_kind(s.imm & 0xff) < 9) how[s.imm & 0xff] = (ir::StageInKind)declared_kind(s.imm & 0xff);
        std::string o = sfmt("struct %s {\n", name);
        const char* position_mod = pixel_input && f.conservative_depth ?
            (g.pos_float_location == 2 ? "noperspective sample " : "noperspective centroid ") : "";
        for (uint32_t r = 0; r < top; r++) {
            if (pixel_input && !rows.count(r)) continue;
            const auto el = std::find_if(sig.begin(), sig.end(), [r](const SigElement& e) { return e.reg == r; });
            int ct = el != sig.end() ? (int)el->comp_type : 3;
            const char* ty = ct == 3 ? "float4" : ct == 2 ? "int4" : "uint4";
            // A float3 still occupies its own signature register. This keeps mesh and pixel register
            // assignments identical when their interpolation qualifiers allow different packing.
            if (ct == 3 && (stage == HwStage::MS || (stage == HwStage::PS && g.offline_gfx)) && el != sig.end() &&
                el->sysval == 0 && el->mask && !(el->mask & 8))
                ty = "float3";
            std::string mod;
            if (pixel_input) {
                if (ct != 3) mod = "nointerpolation ";
                else if (how.count(r)) {
                    static const char* m[] = {"", "", "centroid ", "sample ", "noperspective ", "noperspective centroid ", "noperspective sample ", "nointerpolation ", ""};
                    mod = (int)how[r] < 9 ? m[(int)how[r]] : "";
                }
            }
            if (position_row(sig) == r && std::any_of(sig.begin(), sig.end(), [](const SigElement& e) { return e.sysval == 1; }))
                o += sfmt("    %sfloat4 r%u : SV_Position;\n", position_mod, r);
            else
                o += sfmt("    %s%s r%u : XL%u;\n", mod.c_str(), ty, r, r);
        }
        if (!pixel_input && stage == HwStage::VS && g.export_packing_id)
            o += "    nointerpolation uint xl_instance : XLPACK;\n";
        if (!pixel_input) {
            // clip and cull distances last, so that the rows keep their registers for the pixel stage
            uint32_t comps = 0;
            for (auto& b : f.blocks)
                for (auto& s : b.stmts)
                    if (s.op == Opc::StageOut && s.imm >= ir::kOutClip && s.imm < ir::kOutClip + 2) comps |= (uint32_t)s.aux << (4 * (s.imm - ir::kOutClip));
            for (uint32_t i = 0; i < 8; i++)
                if (comps >> i & 1) o += sfmt("    float xl_cd%u : %s%u;\n", i, g.vs_out_cntl >> i & 1 ? "SV_ClipDistance" : "SV_CullDistance", i);
        }
        if (pixel_input && uses_pos && !has_position(sig)) o += sfmt("    %sfloat4 xl_pos : SV_Position;\n", position_mod);
        if (pixel_input && f.light_sections) {
            if (g.mesh_link) o += "    nointerpolation uint4 xl_key : XLPACK;\n";
            else o += "    nointerpolation uint xl_instance : XLPACK;\n    uint xl_primitive : SV_PrimitiveID;\n";
        }
        if (pixel_input && uses_face) o += "    bool xl_face : SV_IsFrontFace;\n";
        if (pixel_input)
            for (uint32_t k = 0; k < 9; k++)
                if (f.bary16 >> k & 1) {
                    static const char* m[] = {"", "", "centroid ", "sample ", "noperspective ", "noperspective centroid ", "noperspective sample ", "", ""};
                    o += sfmt("    %sfloat3 xl_bary%u : SV_Barycentrics%u;\n", m[k], k, (uint32_t)std::popcount(f.bary16 & ((1u << k) - 1u)));  // the host has two: index 0 and 1
                }
        return o + "};\n";
    }
    std::string stage_structs() const {
        std::string o;
        if (stage == HwStage::VS && g.offline_gfx) {
            // offline vertex stage: the host input layout the translation reports (Reflection::vertex_inputs)
            o += "struct xl_vs_in {\n";
            for (size_t k = 0; k < f.vertex_inputs.size(); k++) {
                auto& v = f.vertex_inputs[k];
                if (!v.format) o += sfmt("    uint e%zu : %s;\n", k, v.semantic.c_str());  // a system value
                else o += sfmt("    %s4 e%zu : %s%u;\n", v.comp_type == 3 ? "float" : v.comp_type == 2 ? "int" : "uint", k, v.semantic.c_str(), v.index);
            }
            if (f.vertex_inputs.empty()) o += "    uint xl_vid : SV_VertexID;\n";
            o += "};\n" + rows_struct("xl_vs_out", c.osg, false);
        } else if (stage == HwStage::VS) {
            // inputs keep the title's semantics: the input layout of the pipeline names them
            o += "struct xl_vs_in {\n";
            for (size_t k = 0; k < c.isg.size(); k++) {
                auto& el = c.isg[k];
                int n = 0;
                for (int q = 0; q < 4; q++) n += el.mask >> q & 1;
                o += sfmt("    %s%d e%zu : %s%u;\n", el.comp_type == 3 ? "float" : el.comp_type == 2 ? "int" : "uint", n ? n : 1, k, el.name.c_str(), el.index);
            }
            o += "};\n" + rows_struct("xl_vs_out", c.osg, false);
        } else if (stage == HwStage::MS) {
            o += rows_struct("xl_ms_vert", c.osg, false);
            o += g.export_packing_id ?
                "struct xl_ms_prim { bool cull : SV_CullPrimitive; nointerpolation uint4 key : XLPACK; };\n" :
                "struct xl_ms_prim { bool cull : SV_CullPrimitive; };\n";
            o += "groupshared uint xl_ms_n[2];  // vertices and primitives of the group (GS_ALLOC_REQ)\n";
        } else if (stage == HwStage::PS) {
            o += rows_struct("xl_ps_in", c.isg, true);
            std::set<uint32_t> targets;
            for (auto& b : f.blocks)
                for (auto& s : b.stmts)
                    if (s.op == Opc::StageOut && s.imm >= ir::kOutTarget && s.imm < ir::kOutDepth) targets.insert(s.imm - ir::kOutTarget);
            o += "struct xl_ps_out {\n";
            for (uint32_t t : targets) {
                const SigElement* el = output("SV_Target", t);
                int ct = el ? (int)el->comp_type : 3;
                o += sfmt("    %s t%u : SV_Target%u;\n", ct == 3 ? "float4" : ct == 2 ? "int4" : "uint4", t, t);
            }
            if (targets.empty() && output("SV_Target", 0)) o += "    float4 t0 : SV_Target0;\n";
            if (writes_depth()) {
                const char* sem = "SV_Depth";
                if (f.conservative_depth == 1) sem = "SV_DepthLessEqual";
                if (f.conservative_depth == 2) sem = "SV_DepthGreaterEqual";
                if (!pixel_depth_enabled()) {
                    if (output("SV_DepthGreaterEqual", 0)) sem = "SV_DepthGreaterEqual";
                    else if (output("SV_DepthLessEqual", 0)) sem = "SV_DepthLessEqual";
                }
                o += sfmt("    float depth : %s;\n", sem);
            }
            if (targets.empty() && !writes_depth()) o += "    float4 t0 : SV_Target0;\n";
            o += "};\n";
        }
        return o;
    }

    bool writes_depth() const {
        for (auto& b : f.blocks)
            for (auto& s : b.stmts)
                if (s.op == Opc::StageOut && s.imm == ir::kOutDepth) return true;
        return false;
    }
    std::string fv(const Val& v) const { return "asfloat(" + u(v) + ")"; }
    // The texture or sampler object of an image statement: the declared one, or a local taken from the heap.
    std::string object(int res, const Val& idx, bool sampler, std::string& prelude) const {
        const auto& r = f.resources[res];
        if (r.root_type != 5 && r.root_type != 6) return res_name(res);
        // (a buffer of the heap: its buffer type, not a texture's; gate S6 of translator 118)
        const std::string ty = !sampler && (r.kind == 10 || r.kind == 11) ? buffer_type(r) : texture_type(r);
        if (r.heap_shift) {
            // a heap found by its use: the index is the byte offset the code computed
            std::string n = sampler ? "xl_hs" : "xl_ht";
            prelude += (sampler ? (r.compare ? "SamplerComparisonState " : "SamplerState ") : ty + " ") + n +
                       (sampler ? " = SamplerDescriptorHeap[NonUniformResourceIndex(" : " = ResourceDescriptorHeap[NonUniformResourceIndex(") + name(idx) +
                       sfmt(" >> %u)]; ", r.heap_shift);
            return n;
        }
        std::string n = sampler ? "xl_hs" : "xl_ht";
        prelude += (sampler ? (r.compare ? "SamplerComparisonState " : "SamplerState ") : ty + " ") + n +
                   (sampler ? " = SamplerDescriptorHeap[NonUniformResourceIndex(" : " = ResourceDescriptorHeap[NonUniformResourceIndex(") + name(idx) + ")]; ";
        return n;
    }
    // The HLSL type of a typed (10) or dword (11) buffer.
    static std::string buffer_type(const ir::Resource& r) {
        const char* rw = r.cls == 1 ? "RW" : "";
        if (r.kind == 10) return sfmt("%sBuffer<%s>", rw, r.typed_atomic ? "uint" : r.is_float == 1 ? "float4" : "uint4");
        return sfmt("%sStructuredBuffer<%s>", rw, r.signed_dwords ? "int" : "uint");
    }
    // The object a statement on a resource uses: the declared one, or for a resource of the descriptor heap a local
    // taken from ResourceDescriptorHeap with the statement's index (declared in heap_pre, before the statement)
    std::string obj(const ir::Stmt& s) const {
        const auto& r = f.resources[s.res];
        if (r.root_type != 5 && r.root_type != 6) return res_name(s.res);
        auto key = std::make_pair(s.res, s.ri.n);
        auto it = heap_seen.find(key);
        if (it != heap_seen.end()) return it->second;
        std::string n = sfmt("xl_hv%u", heap_n++), ty;
        const char* rw = r.cls == 1 ? "RW" : "";
        switch (r.kind) {
            case 10: case 11: ty = buffer_type(r); break;
            case 13: ty = sfmt("ConstantBuffer<xl_h%u_cb>", (uint32_t)s.res); break;
            case 14: ty = r.compare ? "SamplerComparisonState" : "SamplerState"; break;
            default: ty = texture_type(r); break;
        }
        std::string idx = r.heap_shift ? sfmt("%s >> %u", name(s.ri).c_str(), r.heap_shift) : name(s.ri);
        heap_pre += ty + " " + n + (r.root_type == 6 ? " = SamplerDescriptorHeap[NonUniformResourceIndex(" : " = ResourceDescriptorHeap[NonUniformResourceIndex(") + idx + ")]; ";
        heap_seen[key] = n;
        return n;
    }
    static std::string texture_type(const ir::Resource& r) {
        const char* ch = r.atomic == 2 ? "uint64_t" : r.atomic ? "uint" : r.is_float == 1 || r.class_bit >= 0 ? "float4" : "uint4";
        const char* rw = r.cls == 1 ? "RW" : "";
        const char* base = r.kind == 1 ? "Texture1D" : r.kind == 4 ? "Texture3D" : r.kind == 6 ? "Texture1DArray" : r.kind == 7 ? "Texture2DArray" : r.kind == 5 ? "TextureCube" : "Texture2D";
        return sfmt("%s%s<%s>", rw, base, ch);
    }
    // One image_sample / image_gather4: the HLSL call, operands in the machine's address order (README.md).
    std::string sample(const ir::Stmt& s) const {
        static const uint8_t coords[8] = {1, 2, 3, 3, 2, 3, 3, 4};
        static const uint8_t grads[8] = {1, 2, 3, 2, 1, 2, 2, 2};
        uint32_t fl = s.imm, dim = s.aux;
        size_t k = 0;
        auto vec = [&](size_t n) {
            std::string e = n == 1 ? "" : sfmt("float%zu(", n);
            for (size_t i = 0; i < n; i++) e += (i ? ", " : "") + fv(s.x[k++]);
            return n == 1 ? e : e + ")";
        };
        std::string bias, cmp, ddx, ddy, coord, lod, clamp, off;
        if (fl & ir::kImgOffset) {
            // the offset dword: six-bit signed X = [5:0], Y = [13:8] (2D and 2D-array gathers only, lower.cpp)
            std::string o = u(s.x[k++]);
            off = "int2((int)(" + o + " << 26u) >> 26, (int)(" + o + " << 18u) >> 26)";
        }
        if (fl & ir::kImgBias) bias = vec(1);
        if (fl & ir::kImgCompare) cmp = vec(1);
        if (dim == 3) {
            // cube: (u, v, face) as the code projected them -> the host's direction on that face; gradients (du, dv)
            // -> the same face's axes, scaled like the coordinates (s = 2u - 3) and with no major-axis part
            size_t g = k, c = k + ((fl & ir::kImgDeriv) ? 4 : 0);
            std::string fc = "(uint)" + fv(s.x[c + 2]);
            if (fl & ir::kImgDeriv) {
                ddx = "xl_cubevec(2.0 * " + fv(s.x[g]) + ", 2.0 * " + fv(s.x[g + 1]) + ", 0.0, " + fc + ")";
                ddy = "xl_cubevec(2.0 * " + fv(s.x[g + 2]) + ", 2.0 * " + fv(s.x[g + 3]) + ", 0.0, " + fc + ")";
            }
            coord = "xl_cubedir(" + fv(s.x[c]) + ", " + fv(s.x[c + 1]) + ", " + fv(s.x[c + 2]) + ")";
            k = c + 3;
        } else {
            if (fl & ir::kImgDeriv) ddx = vec(grads[dim]), ddy = vec(grads[dim]);
            coord = vec(coords[dim]);
        }
        if (fl & ir::kImgLod) lod = vec(1);
        if (fl & ir::kImgClamp) clamp = vec(1);
        std::string pre;
        std::string t = object(s.res, s.ri, false, pre), sm;
        if (s.samp < 0) {
            sm = "xl_hs";
            pre += (fl & ir::kImgCompare) ? "SamplerComparisonState " : "SamplerState ";
            pre += sm + " = SamplerDescriptorHeap[NonUniformResourceIndex(" + name(s.si) + ")]; ";
        } else {
            sm = object(s.samp, s.si, true, pre);
        }
        if ((fl & ir::kImgGather) && (fl & ir::kImgLod)) return gather_level(s, t, sm, pre, off);
        std::string call;
        if (fl & ir::kImgGetLod) {
            // the coordinates without the array slice (the instruction carries it, the level does not depend on it)
            static const uint8_t lodc[8] = {1, 2, 3, 3, 1, 2, 2, 2};
            k = 0;
            std::string c = vec(lodc[dim]);
            return sfmt("uint4 %s; { %s%s = asuint(float4(%s.CalculateLevelOfDetail(%s, %s), %s.CalculateLevelOfDetailUnclamped(%s, %s), 0.0, 0.0)); }",
                        name(s.dst).c_str(), pre.c_str(), name(s.dst).c_str(), t.c_str(), sm.c_str(), c.c_str(), t.c_str(), sm.c_str(), c.c_str());
        }
        // the LOD clamp (_cl) is the last argument of every form; it needs the offset argument before it, except on cubes
        static const char* zero[8] = {"0", "int2(0, 0)", "int3(0, 0, 0)", "", "0", "int2(0, 0)", "", ""};
        std::string cl = clamp.empty() ? "" : (dim == 3 ? ", " : sfmt(", %s, ", zero[dim])) + clamp;
        if (fl & ir::kImgGather) {
            static const char* ch[4] = {"Red", "Green", "Blue", "Alpha"};
            std::string o = off.empty() ? "" : ", " + off;
            call = cmp.empty() ? sfmt("%s.Gather%s(%s, %s%s)", t.c_str(), ch[fl >> 8 & 3], sm.c_str(), coord.c_str(), o.c_str())
                               : sfmt("%s.GatherCmp%s(%s, %s, %s%s)", t.c_str(), ch[fl >> 8 & 3], sm.c_str(), coord.c_str(), cmp.c_str(), o.c_str());
        } else if (fl & ir::kImgCompare) {
            call = sfmt("float4(%s.%s(%s, %s, %s%s), 0.0, 0.0, 0.0)", t.c_str(), (fl & ir::kImgLz) ? "SampleCmpLevelZero" : "SampleCmp", sm.c_str(),
                        coord.c_str(), cmp.c_str(), cl.c_str());
        } else if (fl & ir::kImgDeriv) {
            call = sfmt("%s.SampleGrad(%s, %s, %s, %s%s)", t.c_str(), sm.c_str(), coord.c_str(), ddx.c_str(), ddy.c_str(), cl.c_str());
        } else if (fl & ir::kImgLod) {
            call = sfmt("%s.SampleLevel(%s, %s, %s)", t.c_str(), sm.c_str(), coord.c_str(), lod.c_str());
        } else if (fl & ir::kImgLz) {
            call = sfmt("%s.SampleLevel(%s, %s, 0.0)", t.c_str(), sm.c_str(), coord.c_str());
        } else if (fl & ir::kImgBias) {
            call = sfmt("%s.SampleBias(%s, %s, %s%s)", t.c_str(), sm.c_str(), coord.c_str(), bias.c_str(), cl.c_str());
        } else {
            call = sfmt("%s.Sample(%s, %s%s)", t.c_str(), sm.c_str(), coord.c_str(), cl.c_str());
        }
        return sfmt("uint4 %s; { %s%s = asuint(%s); }", name(s.dst).c_str(), pre.c_str(), name(s.dst).c_str(), call.c_str());
    }

    // (translator 109) image_gather4_l / _l_o on a 2D image (lower.cpp gather_level_checks, README.md "Gathers at a
    // level"): the console's level from the code's LOD (a whole number or an infinity, never NaN: proven) and the
    // sampler's constant words, clamped to the view's levels; the footprint's left texel per axis by the host unit's
    // measured rule (xl_gather_left), plus the constant texel offsets; the four texels in Gather's order (-,+), (+,+), (+,-), (-,-)
    // fetched with Load at that level, the address mode applied to each integer address (clamp: the edge texel,
    // border: the value the host's Gather gives the border of this view and sampler, fetched only when a texel needs it).
    std::string gather_level(const ir::Stmt& s, const std::string& t, const std::string& sm, const std::string& pre,
                             const std::string& off) const {
        static const char* ch[4] = {"Red", "Green", "Blue", "Alpha"};
        static const char* comp = "xyzw";
        const uint32_t fl = s.imm, c = fl >> 8 & 3;
        const size_t k = (fl & ir::kImgOffset) ? 1 : 0;
        const uint32_t* w = f.resources[s.samp].words;
        const bool bx = (w[0] & 7) == 6, by = ((w[0] >> 3) & 7) == 6;
        const int bias = (int32_t)(w[2] << 18) >> 26;  // S5.8 LOD_BIAS, a whole number (lower.cpp)
        const uint32_t min_lod = (w[1] & 0xfff) >> 8, max_lod = std::min<uint32_t>(((w[1] >> 12) & 0xfff) >> 8, 15u);
        std::string b = "float xl_gu = " + fv(s.x[k]) + ", xl_gv = " + fv(s.x[k + 1]) + "; ";
        // D3D11.3 7.18.11: max(MinLOD, min(MaxLOD, LOD + MipLODBias)) (MinLOD above MaxLOD: refused in lower.cpp)
        b += sfmt("float xl_gl = max(%u.0, min(%u.0, %s + %d.0)); ", min_lod, max_lod, fv(s.x[k + 2]).c_str(), bias);
        b += "uint xl_gw, xl_gh, xl_gn; " + t + ".GetDimensions(0u, xl_gw, xl_gh, xl_gn); ";
        b += "uint xl_glv = min((uint)xl_gl, max(xl_gn, 1u) - 1u); " + t + ".GetDimensions(xl_glv, xl_gw, xl_gh, xl_gn); ";
        b += "int2 xl_gs = int2(xl_gw, xl_gh), xl_g0 = int2(xl_gather_left(xl_gu, xl_gw), xl_gather_left(xl_gv, xl_gh))";
        b += off.empty() ? "; " : " + " + off + "; ";
        b += "int2 xl_gp[4] = { xl_g0 + int2(0, 1), xl_g0 + int2(1, 1), xl_g0 + int2(1, 0), xl_g0 }; float4 xl_gr; bool4 xl_go; ";
        b += "[unroll] for (uint xl_gk = 0u; xl_gk < 4u; xl_gk++) { int2 p = xl_gp[xl_gk]; ";
        b += sfmt("xl_go[xl_gk] = %s || %s; ", bx ? "(p.x < 0 || p.x >= xl_gs.x)" : "false", by ? "(p.y < 0 || p.y >= xl_gs.y)" : "false");
        b += "p = clamp(p, int2(0, 0), xl_gs - 1); xl_gr[xl_gk] = " + t + sfmt(".Load(int3(p, xl_glv)).%c; } ", comp[c]);
        if (bx || by)
            b += sfmt("if (any(xl_go)) xl_gr = select(xl_go, %s.Gather%s(%s, float2(%s, %s)).x, xl_gr); ", t.c_str(), ch[c], sm.c_str(),
                      bx ? "-16.0" : "0.5", bx ? "0.5" : "-16.0");
        return "uint4 " + name(s.dst) + "; { " + pre + b + name(s.dst) + " = asuint(xl_gr); }";
    }

    std::string raw_atomic(const ir::Stmt& s, const std::string& view, const std::string& address) const {
        const std::string old = name(s.dst) + ".x", src = u(s.x[0]);
        if (s.op != Opc::GlobalAtomicFmax && s.op != Opc::GlobalAtomicFmin)
            return view + ".InterlockedAdd(" + address + ", " + (s.op == Opc::GlobalAtomicSub ? "0u - " : "") + src + ", " + old + "); ";
        // RDNA2 GLOBAL_ATOMIC_FMAX/FMIN replace memory only on strict ordered greater/less.
        // Compare integer keys to preserve subnormals, signed zero and NaN payloads
        // even if host shader floating-point instructions flush or quiet them.
        return "{ uint src = " + src + ", expected = 0u, prior; bool seen = false; "
            "[allow_uav_condition] do { uint sa = src & 0x7fffffffu, ma = expected & 0x7fffffffu; "
            "uint sk = src ^ (src >> 31 ? ~0u : 0x80000000u), mk = expected ^ (expected >> 31 ? ~0u : 0x80000000u); "
            "bool greater = sa <= 0x7f800000u && ma <= 0x7f800000u && (sa | ma) != 0u && sk " + std::string(s.op == Opc::GlobalAtomicFmin ? "<" : ">") + " mk; "
            "if (seen && !greater) { prior = expected; break; } " + view + ".InterlockedCompareExchange(" + address + ", expected, greater ? src : expected, prior); "
            "if (expected == prior) break; expected = prior; seen = true; } while (true); " + old + " = prior; } ";
    }

    // (translator 74) A MUBUF raw dword load through descriptor words held as data (lower.cpp
    // computed_vector_buffer_load; README.md "Computed vector buffer loads"): a = word 0, b = word 1, e = word 2
    // (NUM_RECORDS, bytes: the stride is proven 0), f = word 3 (OOB_SELECT proven 3), c + imm the byte offset (proven a
    // multiple of 4), x[0] the lane in its wave, d the EXEC guard. RDNA2 ISA: a FORMAT of INVALID is an unbound
    // resource and a TYPE other than 0 no buffer (both read 0); each dword k is out of range, and reads 0, when
    // offset + 4 k + 4 > NUM_RECORDS (OOB_SELECT 3, stride 0: the per-component check of 8.1.8 note 4); a swizzled
    // descriptor places dword k at ((offset_k / 4) * INDEX_STRIDE + index % INDEX_STRIDE) * 4 + offset_k % 4, index =
    // ADD_TID_ENABLE ? lane : 0 (8.1.5 with stride 0); a dword access ignores the address's two low bits (8.1.7).
    std::string buffer_address_load(const ir::Stmt& s) const {
        const unsigned words = (s.aux & 127) / 4;
        const std::string r = name(s.dst), sfx = words == 1 ? "" : std::to_string(words);
        std::string c = "uint4 " + r + " = 0u; { uint xw1 = " + u(s.b) + ", xw3 = " + u(s.f) + "; ";
        c += "if (((xw3 >> 12) & 0x7fu) != 0u && (xw3 >> 30) == 0u";
        if (!s.d.none()) c += " && " + u(s.d);
        c += ") { uint64_t xbase = ((uint64_t)(xw1 & 0xffffu) << 32) | " + u(s.a) + "; ";
        c += "uint64_t xo = (uint64_t)" + u(s.c) + sfmt(" + %uu, xn = (uint64_t)", s.imm) + u(s.e) + "; ";
        c += "bool xsw = (xw1 >> 31) != 0u, xdone = false; ";
        c += sfmt("if (!xsw && xo + %uu <= xn) { uint64_t d = ((xbase + xo) & ~3ull) - (((uint64_t)xl_va_hi << 32) | xl_va_lo); ",
                  4 * words);
        c += sfmt("if (xl_va_size >= %uu && d <= xl_va_size - %uu) { ", 4 * words, 4 * words) + r + "." +
             std::string("xyzw", words) + " = xl_va.Load" + sfx + "((uint)d); xdone = true; } } ";
        c += "if (!xdone) { uint xis = 8u << ((xw3 >> 21) & 3u); uint xt = ((xw3 >> 23) & 1u) != 0u ? " + u(s.x[0]) +
             " % xis : 0u; ";
        for (unsigned k = 0; k < words; ++k)
            c += sfmt("{ uint64_t o = xo + %uu; if (o + 4u <= xn) %s.%c = xl_buffer_dword(xbase + (xsw ? ((((o >> 2) * xis) + xt) << 2) | (o & 3u) : o)); } ",
                      4 * k, r.c_str(), "xyzw"[k]);
        return c + "} } }";
    }

    std::string global_access(const ir::Stmt& s) const {
        if (s.op == Opc::GlobalLoad && !s.f.none()) return buffer_address_load(s);
        const unsigned bytes = s.aux & 127, align = std::min(4u, bytes);
        const unsigned words = std::max(1u, bytes / 4);
        std::string result = name(s.dst);
        const bool load = s.op == Opc::GlobalLoad;
        const bool atomic = s.op >= Opc::GlobalAtomicAdd && s.op <= Opc::GlobalAtomicFmin;
        std::string code = (load || atomic) ? "uint4 " + result + " = 0u; " : "";
        code += "{ ";
        if (!s.e.none()) {
            code += "uint64_t off = (uint64_t)" + u(s.c) + sfmt(" + %uu; ", s.imm);
            code += "if (off" + sfmt(" + %uu <= ", bytes) + u(s.e);
            if (!s.d.none()) code += " && " + u(s.d);
            code += ") { ";
            code += "uint64_t d = (((uint64_t)(" + u(s.b) + " & 0xffffu) << 32) | " + u(s.a) + ") + off";
        } else {
            code += "uint64_t d = (((uint64_t)" + u(s.b) + " << 32) | " + u(s.a) + ") + " + u(s.c)
                    + sfmt(" + (uint64_t)(int)0x%xu", s.imm);
        }
        code += " - (((uint64_t)xl_va_hi << 32) | xl_va_lo); ";
        if (s.e.none() && !s.d.none()) code += "if (" + u(s.d) + ") ";
        code += sfmt("if (xl_va_size >= %uu && d <= xl_va_size - %uu && (((uint)d & %uu) == 0u)) { ", bytes, bytes, align - 1);
        const std::string suffix = words == 1 ? "" : std::to_string(words);
        if (bytes < 4) {
            code += "uint v = xl_va.Load((uint)d & ~3u) >> (((uint)d & 3u) * 8u); ";
            code += result + ".x = " + ((s.aux & 128) ? sfmt("(uint)((int)(v << %u) >> %u)", 32 - bytes*8, 32 - bytes*8)
                                                       : sfmt("v & %uu", (1u << (bytes*8)) - 1)) + "; ";
        } else if (atomic) {
            code += raw_atomic(s, "xl_va", "(uint)d");
        } else if (load) {
            code += result + "." + std::string("xyzw", words) + " = xl_va.Load" + suffix + "((uint)d); ";
        } else {
            std::string values;
            for (const Val& v : s.x) values += (values.empty() ? "" : ", ") + u(v);
            code += "xl_va.Store" + suffix + "((uint)d, uint" + suffix + "(" + values + ")); ";
        }
        // In the slow path d is no longer relative to the BAR. Resolve both
        // fragments before issuing the first store. All interior mapping
        // boundaries are 64 KiB aligned, so a native vector needs at most two.
        code += "} else { uint64_t addr = d + (((uint64_t)xl_va_hi << 32) | xl_va_lo); uint3 a, b; ";
        code += sfmt("if ((addr & %uu) == 0u && xl_span(addr, %uu, %s, a, b)) { ", align-1, bytes, load ? "false" : "true");
        if (bytes < 4) {
            code += "uint v = xl_homes[NonUniformResourceIndex(a.x)].Load(a.y & ~3u) >> ((a.y & 3u)*8u); ";
            code += result + ".x = " + ((s.aux & 128) ? sfmt("(uint)((int)(v << %u) >> %u)", 32-bytes*8, 32-bytes*8)
                                                       : sfmt("v & %uu", (1u << (bytes*8))-1)) + "; ";
        } else if (atomic) {
            code += raw_atomic(s, "xl_homes[NonUniformResourceIndex(a.x)]", "a.y");
        } else {
            for (unsigned k = 0; k < words; ++k) {
                code += sfmt("{ uint2 p = xl_part(a,b,%uu); ", k*4);
                std::string view = "xl_homes[NonUniformResourceIndex(p.x)]";
                code += load ? result + "." + "xyzw"[k] + " = " + view + ".Load(p.y); } "
                             : view + ".Store(p.y, " + u(s.x[k]) + "); } ";
            }
        }
        return code + (s.e.none() ? "} } }" : "} } } }");
    }

    std::string scalar_fast_reads(const ir::Stmt& s) const {
        std::string code;
        for (unsigned k = 0; k < s.x.size(); k += 4) {
            const unsigned n = std::min(4u, unsigned(s.x.size()) - k);
            const std::string width = n == 1 ? "" : std::to_string(n);
            code += "{ uint" + width + " w = xl_va.Load" + width + sfmt("((uint)d + %uu); ", 4*k);
            for (unsigned j = 0; j < n; ++j)
                code += name(s.x[k+j]) + " = w" + (n == 1 ? std::string() : sfmt(".%c", "xyzw"[j])) + "; ";
            code += "} ";
        }
        return code;
    }

    std::string scalar_buffer_access(const ir::Stmt& s) const {
        const unsigned bytes = unsigned(s.x.size()) * 4;
        std::string code = "{ uint64_t off = ((uint64_t)" + u(s.c) + sfmt(" + %uu) & ~3ull; ", s.imm);
        code += "uint limit = " + u(s.d) + "; ";
        code += sfmt("uint bytes = off < limit ? min(%uu, (limit - (uint)off) & ~3u) : 0u; ", bytes);
        code += "uint64_t addr = (((uint64_t)(" + u(s.b) + " & 0xffffu) << 32) | (" + u(s.a) + " & ~3u)) + off; ";
        code += "uint64_t d = addr - (((uint64_t)xl_va_hi << 32) | xl_va_lo); ";
        code += sfmt("if (xl_va_size >= %uu && d <= xl_va_size - %uu && bytes == %uu) { ", bytes, bytes, bytes);
        code += scalar_fast_reads(s);
        code += "} else { uint3 a = 0u, b = 0u; ";
        code += "bool fast = bytes != 0u && bytes <= xl_va_size && d <= xl_va_size - bytes; ";
        code += "bool valid = bytes != 0u && (fast || xl_span(addr, bytes, false, a, b)); ";
        for (unsigned k = 0; k < s.x.size(); ++k) {
            const std::string dst = name(s.x[k]);
            code += dst + " = 0u; " + sfmt("if (valid && bytes > %uu) { ", 4*k);
            code += "if (fast) " + dst + sfmt(" = xl_va.Load((uint)d + %uu); ", 4*k);
            code += sfmt("else { uint2 p = xl_part(a, b, %uu); ", 4*k);
            code += dst + " = xl_homes[NonUniformResourceIndex(p.x)].Load(p.y); } } ";
        }
        return code + "} }";
    }

    // A typed store's four register words as they are (translator 104): what the console hands to the view's
    // conversion whatever the code's evidence said; the twin arms reinterpret them (asfloat) or not.
    std::string raw_four(const ir::Stmt& s) const {
        return "uint4(" + u(s.c) + ", " + u(s.d) + ", " + u(s.e) + ", " + u(s.f) + ")";
    }
    // A channel-class store (translate.cpp channel_classes): the float declaration gets the words as floats, the uint4
    // twin the words; one uniform branch on the bound view's class bit. `at` is the element / texel subscript. The
    // value is staged in xl_tw so that XS_TEST_MUTATE=twin-float / twin-uint (xshader_api.cpp) can mark one arm.
    // A d16 image store (s.imm kStoreHalves, lower.cpp store_values) carries the halves zero-extended: the integer
    // arm stores them as they are, the float arm their f16 values widened bit for bit (xl_half_to_float, translator
    // 114: not f16tof32, which on the RTX 5080 returns the canonical NaN for 2,045 of the 2,046 NaN halves).
    static std::string float_arm(const ir::Stmt& s) {
        return s.op == Opc::ImgStore && (s.imm & ir::kStoreHalves) ? "xl_half_to_float(xl_tw)" : "asfloat(xl_tw)";
    }
    std::string store_twin(const ir::Stmt& s, const std::string& at) const {
        const auto& r = f.resources[s.res];
        const std::string view = obj(s);
        return "{ uint4 xl_tw = " + raw_four(s) + "; " + sfmt("[branch] if ((xl_channel_class & %uu) != 0u) ", 1u << r.class_bit) +
               view + at + " = " + float_arm(s) + "; else " + view + "_i" + at + " = xl_tw; }";
    }
    std::string four(const ir::Stmt& s) const {
        bool fl4 = f.resources[s.res].is_float == 1;
        const bool halves = s.op == Opc::ImgStore && (s.imm & ir::kStoreHalves);
        std::string e = fl4 ? "float4(" : "uint4(";
        const Val* v[4] = {&s.c, &s.d, &s.e, &s.f};
        for (int k = 0; k < 4; k++)
            e += (k ? ", " : "") + (!fl4 ? u(*v[k]) : halves ? "xl_half_to_float(" + u(*v[k]) + ")" : "asfloat(" + u(*v[k]) + ")");
        return e + ")";
    }

    // One statement as text. `in_loop`: inside a lane loop of the wave model.
    void stmt(int depth, const ir::Stmt& s, const std::string& exec_bit) {
        std::string text;
        heap_pre.clear(), heap_seen.clear();
        switch (s.op) {
            case Opc::Note: line(depth, note(s.code_offset)); return;
            case Opc::End:
                text = has_branches ? "next = 0xffffffffu;" : stage == HwStage::CS || stage == HwStage::MS ? "return;" : f.kills ? "if (!xl_live) discard; return xl_out;" : "return xl_out;";
                break;
            case Opc::StageOut: {
                std::string field;
                if (s.imm == ir::kOutDepth) {
                    text = "xl_out.depth = asfloat(" + u(s.c) + ");";
                    break;
                }
                if (stage == HwStage::MS) {
                    // mesh stage: lane i exports vertex i / primitive i, within the counts of GS_ALLOC_REQ
                    if (s.imm == ir::kOutPrim) {
                        std::string v = u(s.c);
                        const bool tri = g.out_prim == 2;
                        std::string indices = (tri ? "uint3(" : "uint2(") + v + " & 0x3ffu, (" + v + " >> 10) & 0x3ffu" +
                                              (tri ? ", (" + v + " >> 20) & 0x3ffu)" : ")");
                        // DXIL requires in-range indices even on a culled primitive.
                        text = sfmt("if (xl_tid.x < xl_ms_n[1]) { %s ids = ", tri ? "uint3" : "uint2") + indices +
                               sfmt("; bool valid = all(ids < min(xl_ms_n[0], %uu)); xl_t[xl_tid.x] = valid ? ids : 0u; ", f.threads[0]) +
                               "xl_p[xl_tid.x].cull = !valid || (" + v + " >> 31) != 0u; }";
                        break;
                    }
                    std::string fld = sfmt("xl_v[xl_tid.x].r%u", s.imm == ir::kOutPosition ? 0u : s.imm);
                    const Val* w[4] = {&s.c, &s.d, &s.e, &s.f};
                    text = "if (xl_tid.x < xl_ms_n[0]) { ";
                    for (int k = 0; k < 4; k++)
                        if (s.aux >> k & 1)
                            text += (s.imm >= ir::kOutClip && s.imm < ir::kOutClip + 2 ? sfmt("xl_v[xl_tid.x].xl_cd%u", (s.imm - ir::kOutClip) * 4 + k)
                                                                                      : fld + "." + "xyzw"[k]) +
                                    " = asfloat(" + u(*w[k]) + "); ";
                    text += "}";
                    break;
                }
                if (s.imm >= ir::kOutClip && s.imm < ir::kOutClip + 2) {
                    const Val* w[4] = {&s.c, &s.d, &s.e, &s.f};
                    for (int k = 0; k < 4; k++)
                        if (s.aux >> k & 1) text += sfmt("xl_out.xl_cd%u = asfloat(", (s.imm - ir::kOutClip) * 4 + k) + u(*w[k]) + "); ";
                    break;
                }
                if (s.imm == ir::kOutPosition) field = sfmt("xl_out.r%u", position_row(c.osg));
                else if (s.imm >= ir::kOutTarget) field = sfmt("xl_out.t%u", s.imm - ir::kOutTarget);
                else field = sfmt("xl_out.r%u", s.imm);
                const Val* v[4] = {&s.c, &s.d, &s.e, &s.f};
                int ct = s.imm < ir::kOutPosition ? row_type(c.osg, s.imm) : 3;
                if (s.imm >= ir::kOutTarget) {
                    const SigElement* el = output("SV_Target", s.imm - ir::kOutTarget);
                    ct = el ? (int)el->comp_type : 3;
                }
                for (int k = 0; k < 4; k++)
                    if (s.aux >> k & 1)
                        text += field + "." + "xyzw"[k] + " = " + (ct == 3 ? "asfloat(" + u(*v[k]) + ")" : ct == 2 ? "(int)" + u(*v[k]) : u(*v[k])) + "; ";
                break;
            }
            case Opc::Barrier:
                // per-lane forms: the program's s_barrier is a site of the skeleton (an XL_SYNC before the instruction, 11.5)
                text = pl ? "// s_barrier: the site before this instruction" : "GroupMemoryBarrierWithGroupSync();";
                break;
            case Opc::SamplerLookup: {
                const char* active = wave ? (W == 64 ? "(exec_lo | exec_hi) != 0u" : "exec_lo != 0u") : "exec";
                text = "uint " + name(s.dst) + " = xl_sampler_slot(uint4(" + u(s.a) + ", " + u(s.b) + ", " +
                       u(s.c) + ", " + u(s.d) + "), " + (s.imm ? "true" : "false") + ", " + active + ");";
                break;
            }
            case Opc::ImgLoad:
                if (s.imm == ir::kPackedAtomicLoad) {
                    const std::string q = name(s.dst);
                    line(depth, "uint4 " + q + " = (uint4)0;");
                    text = "{ uint64_t xl_texel = " + obj(s) + "[uint2(" + u(s.a) + ", " + u(s.b) +
                           ")]; " + q + ".xy = uint2((uint)xl_texel, (uint)(xl_texel >> 32)); }";
                    break;
                }
                text = "uint " + name(s.dst) + " = " + rhs(s) + ";";
                if (!s.guard.none() && s.dst.k == VK::T) {
                    // A lane outside a waterfall may have no valid heap index.
                    line(depth, "uint " + name(s.dst) + " = 0u;");
                    text = heap_pre + text.substr(5);
                    heap_pre.clear();
                }
                break;
            case Opc::ImgSample: text = sample(s); break;
            case Opc::DescWord: {
                // a word of the synthetic descriptor of the view (lower.cpp desc_value; README.md, 2c)
                std::string pre, t = object(s.res, s.ri, false, pre), q = name(s.dst);
                if (s.aux == 4) {
                    // buffer view (README.md 2c): NUM_RECORDS = elements of a typed view, bytes of a raw view, elements of a
                    // structured view (declared raw here: its bytes / the stride, the view covering whole elements);
                    // word 1: the structured view's STRIDE in [29:16]
                    // (a dword buffer, translator 118: GetDimensions gives its dwords; raw: their bytes, at most 0x3fffffff
                    // dwords by the device's span rule; structured: whole elements without a multiply, gate S1)
                    const auto& r = f.resources[s.res];
                    uint32_t stride = r.kind == 11 && r.stride > 1 ? r.stride : 0;
                    if (s.imm == 1) text = sfmt("uint %s = %uu << 16;", q.c_str(), stride);
                    else if (r.kind != 11) text = sfmt("uint %s; { %s%s.GetDimensions(%s); }", q.c_str(), pre.c_str(), t.c_str(), q.c_str());
                    else if (stride && stride % 4 == 0)
                        text = sfmt("uint %s; { uint e = 0u, st = 0u; %s%s.GetDimensions(e, st); %s = e / %uu; }", q.c_str(), pre.c_str(), t.c_str(), q.c_str(), stride / 4);
                    else if (stride) {
                        // a stride not on 4 bytes: whole elements are not recoverable from the dword view (Fable audit S1);
                        // translate.cpp raw_buffers refuses it by name first, this is the backstop
                        if (refusal.empty()) refusal = "NUM_RECORDS of a structured buffer whose stride is not a multiple of 4";
                        text = sfmt("uint %s = 0u;", q.c_str());
                    } else text = sfmt("uint %s; { uint e = 0u, st = 0u; %s%s.GetDimensions(e, st); %s = min(e, 0x3fffffffu) * 4u; }", q.c_str(), pre.c_str(), t.c_str(), q.c_str());
                    break;
                }
                bool d2 = f.resources[s.res].kind == 2;
                text = sfmt("uint %s; { uint w = 0u, h = 1u, m = 0u; %s%s.GetDimensions(0u, w, %sm); %s = xl_descword(%uu, w, h, m); }", q.c_str(), pre.c_str(),
                            t.c_str(), d2 ? "h, " : "", q.c_str(), s.imm);
                break;
            }
            case Opc::ImgInfo: {
                // image_get_resinfo: the view's size at the mip level and its number of levels (a 2D view's depth: 1)
                std::string pre, t = object(s.res, s.ri, false, pre), q = name(s.dst), m = u(s.a);
                uint32_t dim = s.aux;
                if (dim == 0 && !s.guard.none()) {
                    line(depth, "uint4 " + q + " = uint4(0u, 1u, 1u, 0u);");
                    text = sfmt("%s%s.GetDimensions(%s, %s.x, %s.w);", pre.c_str(), t.c_str(), m.c_str(), q.c_str(), q.c_str());
                } else if (dim == 0) text = sfmt("uint4 %s = uint4(0u, 1u, 1u, 0u); { %s%s.GetDimensions(%s, %s.x, %s.w); }", q.c_str(), pre.c_str(), t.c_str(), m.c_str(), q.c_str(), q.c_str());
                else if (dim == 1) text = sfmt("uint4 %s = uint4(0u, 0u, 1u, 0u); { %s%s.GetDimensions(%s, %s.x, %s.y, %s.w); }", q.c_str(), pre.c_str(), t.c_str(), m.c_str(), q.c_str(), q.c_str(), q.c_str());
                else text = sfmt("uint4 %s = (uint4)0; { %s%s.GetDimensions(%s, %s.x, %s.y, %s.z, %s.w); }", q.c_str(), pre.c_str(), t.c_str(), m.c_str(), q.c_str(), q.c_str(), q.c_str(), q.c_str());
                break;
            }
            case Opc::Live: text = "xl_live = " + name(s.a) + ";"; break;
            case Opc::WriteLane:
                // a wave scalar into one lane: local in the per-lane forms (the index and the value are wave scalars)
                if (form == 2) text = sfmt("if ((%s & %uu) == xl_lane) { v%u = %s; }", u(s.b).c_str(), W - 1, s.dst.n, u(s.a).c_str());
                else if (pl && R == 2)
                    text = sfmt("if ((%s & 31u) == xl_l0) { if ((%s & 32u) == 0u) v%u_0 = %s; else v%u_1 = %s; }", u(s.b).c_str(), u(s.b).c_str(),
                                s.dst.n, u(s.a).c_str(), s.dst.n, u(s.a).c_str());
                else if (pl) text = sfmt("if ((%s & 31u) == xl_l0) { v%u = %s; }", u(s.b).c_str(), s.dst.n, u(s.a).c_str());
                else text = sfmt("v%u[%s & %uu] = %s;", s.dst.n, u(s.b).c_str(), W - 1, u(s.a).c_str());
                break;
            case Opc::MeshCounts:
                // the counts bound the exports; the host's SetMeshOutputCounts is made once at the entry (it must come
                // before every output write on every path), with every lane's vertex and primitive
                text = "xl_ms_n[0] = " + u(s.a) + " & 0x1ffu; xl_ms_n[1] = (" + u(s.a) + " >> 12) & 0x1ffu;";
                if (publish_mesh_counts != SIZE_MAX)
                    text = sfmt("if ((xl_tid.x %% %uu) == 0u) { ", W) + text + " }";
                break;
            case Opc::GlobalLoad: case Opc::GlobalStore: case Opc::GlobalAtomicAdd: case Opc::GlobalAtomicSub: case Opc::GlobalAtomicFmax: case Opc::GlobalAtomicFmin: text = global_access(s); break;
            case Opc::ScalarAddressLoad: {
                if (!s.d.none()) { text = scalar_buffer_access(s); break; }
                const unsigned bytes = unsigned(s.x.size()) * 4;
                text = "{ uint64_t d = (((uint64_t)" + u(s.b) + " << 32) | (" + u(s.a) + " & ~3u)) + (" +
                    u(s.c) + " & ~3u)" + sfmt(" + (uint64_t)(int)0x%xu", s.imm & ~3u) +
                    " - (((uint64_t)xl_va_hi << 32) | xl_va_lo); ";
                text += sfmt("if (xl_va_size >= %uu && d <= xl_va_size - %uu) { ", bytes, bytes);
                text += scalar_fast_reads(s);
                text += "} else { uint3 a, b; bool found = xl_span(d + (((uint64_t)xl_va_hi << 32) | xl_va_lo), " +
                    sfmt("%uu, false, a, b); ", bytes);
                for (unsigned k = 0; k < s.x.size(); ++k) {
                    text += sfmt("{ uint2 p = xl_part(a,b,%uu); ", 4*k) + name(s.x[k]) +
                            " = 0u; if (found) " + name(s.x[k]) + " = xl_homes[NonUniformResourceIndex(p.x)].Load(p.y); } ";
                }
                text += "} }";
                break;
            }
            case Opc::BufStore: text = f.resources[s.res].kind == 11 ? buffer(s) + ";" : buffer(s) + " = " + u(s.c) + ";"; break;
            case Opc::BufAtomic: {
                static const char* fn[] = {"InterlockedAdd", "?", "?", "InterlockedMin", "InterlockedMax", "InterlockedMin", "InterlockedMax", "InterlockedAnd",
                                           "InterlockedOr", "InterlockedXor", "InterlockedExchange", "InterlockedCompareExchange"};
                ir::Atomic at = (ir::Atomic)s.aux;
                bool sgn = at == ir::Atomic::MinS || at == ir::Atomic::MaxS;
                std::string v = sgn ? "(int)" + u(s.c) : u(s.c);
                std::string old = s.dst.none() ? "" : name(s.dst);
                auto& r = f.resources[s.res];
                ir::Stmt t = s;
                t.op = Opc::BufLoad;  // the element expression as for a load
                if (r.kind == 11) {
                    // a dword buffer (translator 118): the element of the byte address; with int elements (signed_dwords:
                    // the resource has signed min/max) every value is cast and the old value comes through an int
                    const std::string cell = dword_cell(t);
                    if (r.signed_dwords) {
                        const std::string sv = "(int)" + u(s.c), sd = "(int)" + u(s.d);
                        if (at == ir::Atomic::CmpXchg)
                            text = old.empty() ? sfmt("InterlockedCompareStore(%s, %s, %s);", cell.c_str(), sd.c_str(), sv.c_str())
                                               : sfmt("{ int xl_o; InterlockedCompareExchange(%s, %s, %s, xl_o); %s = (uint)xl_o; }", cell.c_str(), sd.c_str(), sv.c_str(), old.c_str());
                        else
                            text = old.empty() ? sfmt("%s(%s, %s);", fn[(int)at], cell.c_str(), sv.c_str())
                                               : sfmt("{ int xl_o; %s(%s, %s, xl_o); %s = (uint)xl_o; }", fn[(int)at], cell.c_str(), sv.c_str(), old.c_str());
                    } else if (at == ir::Atomic::CmpXchg)
                        text = old.empty() ? sfmt("InterlockedCompareStore(%s, %s, %s);", cell.c_str(), u(s.d).c_str(), u(s.c).c_str())
                                           : sfmt("{ InterlockedCompareExchange(%s, %s, %s, %s); }", cell.c_str(), u(s.d).c_str(), u(s.c).c_str(), old.c_str());
                    else
                        text = old.empty() ? sfmt("%s(%s, %s);", fn[(int)at], cell.c_str(), u(s.c).c_str())
                                           : sfmt("%s(%s, %s, %s);", fn[(int)at], cell.c_str(), u(s.c).c_str(), old.c_str());
                } else if (r.kind == 10 && r.typed_atomic) {
                    // translator 123 (lower.cpp buffer_atomic): element `index` of RWBuffer<uint> on an R32_UINT view,
                    // only inside the view's element count; past it nothing is written and the old value stays 0, as
                    // on the console past NUM_RECORDS (D3D leaves an out-of-bounds atomic's returned value undefined)
                    if (sgn && refusal.empty()) refusal = "signed min/max on a typed buffer view";   // (lower.cpp refuses it first)
                    const std::string cell = obj(s) + "[" + u(s.a) + "]";
                    std::string op;
                    if (at == ir::Atomic::CmpXchg)
                        op = old.empty() ? sfmt("InterlockedCompareStore(%s, %s, %s);", cell.c_str(), u(s.d).c_str(), u(s.c).c_str())
                                         : sfmt("InterlockedCompareExchange(%s, %s, %s, %s);", cell.c_str(), u(s.d).c_str(), u(s.c).c_str(), old.c_str());
                    else
                        op = old.empty() ? sfmt("%s(%s, %s);", fn[(int)at], cell.c_str(), u(s.c).c_str())
                                         : sfmt("%s(%s, %s, %s);", fn[(int)at], cell.c_str(), u(s.c).c_str(), old.c_str());
                    text = sfmt("{ uint xl_n; %s.GetDimensions(xl_n); if (%s < xl_n) %s }", obj(s).c_str(), u(s.a).c_str(), op.c_str());
                } else {
                    std::string cell = buffer(t);
                    if (at == ir::Atomic::CmpXchg)
                        text = old.empty() ? sfmt("InterlockedCompareStore(%s, %s, %s);", cell.c_str(), u(s.d).c_str(), v.c_str())
                                           : sfmt("InterlockedCompareExchange(%s, %s, %s, %s);", cell.c_str(), u(s.d).c_str(), v.c_str(), old.c_str());
                    else
                        text = old.empty() ? sfmt("%s(%s, %s);", fn[(int)at], cell.c_str(), v.c_str())
                                           : sfmt("%s(%s, %s, %s);", fn[(int)at], cell.c_str(), v.c_str(), old.c_str());
                }
                if (!old.empty()) line(depth, "uint " + old + " = 0u;");
                break;
            }
            case Opc::FmtStore:
                if (f.resources[s.res].class_bit >= 0) {   // channel class (translator 107): the bound view's arm
                    text = store_twin(s, "[" + u(s.a) + "]");
                    break;
                }
                text = obj(s) + "[" + u(s.a) + "] = " + four(s) + ";";
                break;
            case Opc::ImgAtomic: {
                static const char* fn[] = {"InterlockedAdd", "?", "?", "InterlockedMin", "InterlockedMax", "?", "?", "InterlockedAnd",
                                           "InterlockedOr", "InterlockedXor", "InterlockedExchange", "InterlockedCompareExchange"};
                ir::Atomic at = (ir::Atomic)s.aux;
                std::string old = s.dst.none() ? "" : name(s.dst);
                std::string cell = s.x.empty() ? obj(s) + "[uint2(" + u(s.a) + ", " + u(s.b) + ")]"
                                               : obj(s) + "[uint3(" + u(s.x[0]) + ", " + u(s.x[1]) + ", " + u(s.x[2]) + ")]";
                if (at == ir::Atomic::CmpXchg)
                    text = old.empty() ? sfmt("InterlockedCompareStore(%s, %s, %s);", cell.c_str(), u(s.d).c_str(), u(s.c).c_str())
                                       : sfmt("InterlockedCompareExchange(%s, %s, %s, %s);", cell.c_str(), u(s.d).c_str(), u(s.c).c_str(), old.c_str());
                else
                    text = old.empty() ? sfmt("%s(%s, %s);", fn[(int)at], cell.c_str(), u(s.c).c_str())
                                       : sfmt("%s(%s, %s, %s);", fn[(int)at], cell.c_str(), u(s.c).c_str(), old.c_str());
                if (!old.empty()) line(depth, "uint " + old + " = 0u;");
                break;
            }
            case Opc::ImgAtomic64: {
                // 64-bit texel (lower.cpp image_atomic): the value's halves joined, the old value split into q.x, q.y
                static const char* fn[] = {"InterlockedAdd", "?", "?", "InterlockedMin", "InterlockedMax", "?", "?", "InterlockedAnd",
                                           "InterlockedOr", "InterlockedXor", "InterlockedExchange", "InterlockedCompareExchange"};
                ir::Atomic at = (ir::Atomic)s.aux;
                auto join = [&](const Val& lo, const Val& hi) { return "((uint64_t)" + u(hi) + " << 32 | (uint64_t)" + u(lo) + ")"; };
                std::string cell = s.x.empty() ? obj(s) + "[uint2(" + u(s.a) + ", " + u(s.b) + ")]"
                                               : obj(s) + "[uint3(" + u(s.x[0]) + ", " + u(s.x[1]) + ", " + u(s.x[2]) + ")]";
                std::string v = join(s.c, s.e);
                if (s.dst.none()) {
                    text = at == ir::Atomic::CmpXchg ? sfmt("InterlockedCompareStore(%s, %s, %s);", cell.c_str(), join(s.d, s.f).c_str(), v.c_str())
                                                     : sfmt("%s(%s, %s);", fn[(int)at], cell.c_str(), v.c_str());
                } else {
                    std::string q = name(s.dst);
                    line(depth, "uint4 " + q + " = (uint4)0;");
                    std::string call = at == ir::Atomic::CmpXchg ? sfmt("InterlockedCompareExchange(%s, %s, %s, xl_o);", cell.c_str(), join(s.d, s.f).c_str(), v.c_str())
                                                                 : sfmt("%s(%s, %s, xl_o);", fn[(int)at], cell.c_str(), v.c_str());
                    text = "{ uint64_t xl_o; " + call + " " + q + ".x = (uint)xl_o; " + q + ".y = (uint)(xl_o >> 32); }";
                }
                break;
            }
            case Opc::ImgStore:
                if (f.resources[s.res].class_bit >= 0) {
                    const auto& r = f.resources[s.res];
                    const std::string view = obj(s);
                    if (r.kind == 4) {
                        // Audit N8: a broken selector is a named refusal, never an abort of the title (or a shift
                        // past 31 in the emitted text).
                        if (!(r.volume_format_bit >= 0 && r.volume_format_bit < 32 && s.x.size() >= 3)) {
                            if (refusal.empty())
                                refusal = "volume store without a valid packing selector (format bit out of range or "
                                          "fewer than three coordinates)";
                            break;
                        }
                        // the register's raw words in both arms (translator 104: also for a store with evidence)
                        const std::string at = "[uint3(" + u(s.x[0]) + ", " + u(s.x[1]) + ", " + u(s.x[2]) + ")]";
                        text = "{ uint4 xl_tw = " + raw_four(s) + "; " +
                               sfmt("[branch] if ((xl_channel_class & %uu) != 0u) { ", 1u << r.class_bit) +
                               "float4 value = " + float_arm(s) + "; " +
                               sfmt("[branch] if ((xl_channel_class & %uu) != 0u) value = xl_unorm_1010102(value); ", 1u << r.volume_format_bit) +
                               // translator 114 (vol32): an 8-bit UNORM view (R8G8B8A8_UNORM), selected by its own bit
                               (r.volume_unorm8_bit >= 0 && r.volume_unorm8_bit < 32
                                    ? sfmt("else if ((xl_channel_class & %uu) != 0u) value = xl_unorm_8888(value); ", 1u << r.volume_unorm8_bit)
                                    : std::string()) +
                               view + at + " = value; } else " + view + "_i" + at + " = xl_tw; }";
                        break;
                    }
                    const std::string at = s.aux == 1 ? "[" + u(s.a) + "]"
                                         : s.x.empty() ? "[uint2(" + u(s.a) + ", " + u(s.b) + ")]"
                                         : "[uint3(" + u(s.x[0]) + ", " + u(s.x[1]) + ", " + u(s.x[2]) + ")]";
                    text = store_twin(s, at);
                } else if (s.aux == 1) text = obj(s) + "[" + u(s.a) + "] = " + four(s) + ";";  // 1D
                else if (s.x.empty()) text = obj(s) + "[uint2(" + u(s.a) + ", " + u(s.b) + ")] = " + four(s) + ";";
                else text = obj(s) + "[uint3(" + u(s.x[0]) + ", " + u(s.x[1]) + ", " + u(s.x[2]) + ")] = " + four(s) + ";";
                break;
            case Opc::LdsStore: text = sfmt("if (%s < %uu) xl_lds[%s] = %s;", lds(s).c_str(), f.lds_dwords, lds(s).c_str(), u(s.c).c_str()); break;
            case Opc::LdsSubLoad: {
                const std::string active = exec_bit.empty() ? name(s.b) : exec_bit;
                text = "uint " + name(s.dst) + " = 0u; if (" + active + ") " + name(s.dst) +
                       " = " + sfmt("xl_lds_sub_load(%s, %uu);", lds_address(s).c_str(), s.aux);
                break;
            }
            case Opc::LdsSubStore: text = sfmt("xl_lds_sub_store(%s, %uu, %s);", lds_address(s).c_str(), s.aux, u(s.c).c_str()); break;
            case Opc::LdsAppend: {
                if (!wave || form == 2 || s.lane) {
                    refusal = "ds_append requires one host wave (paired) or one host thread per native wave";
                    break;
                }
                const std::string old = name(s.dst);
                line(depth, "uint " + old + " = 0u;");
                if (s.imm / 4 < f.lds_dwords) {
                    const std::string count = "countbits(" + u(s.a) + ") + countbits(" + u(s.b) + ")";
                    std::string add = sfmt("InterlockedAdd(xl_lds[%uu], %s, %s);", s.imm / 4, count.c_str(), old.c_str());
                    text = "if ((" + count + ") != 0u" + (form == 1 ? " && WaveIsFirstLane()" : "") + ") " + add;
                    if (form == 1) text += " " + old + " = WaveReadLaneFirst(" + old + ");";
                }
                break;
            }
            case Opc::LdsAtomic: {
                static const char* fn[] = {"InterlockedAdd", "?", "?", "InterlockedMin", "InterlockedMax", "xl_imin", "xl_imax", "InterlockedAnd",
                                           "InterlockedOr", "InterlockedXor", "InterlockedExchange", "InterlockedCompareExchange"};
                // an atomic past the allocation has no effect and returns 0 (lds_spare)
                const bool spare = lds_spare();
                std::string cell = spare ? sfmt("xl_lds[min(%s, %uu)]", lds(s).c_str(), f.lds_dwords + 1) : sfmt("xl_lds[%s]", lds(s).c_str());
                std::string call;
                ir::Atomic at = (ir::Atomic)s.aux;
                std::string old = s.dst.none() ? "xl_old" : name(s.dst);
                if (at == ir::Atomic::CmpXchg) call = sfmt("InterlockedCompareExchange(%s, %s, %s, %s);", cell.c_str(), u(s.d).c_str(), u(s.c).c_str(), old.c_str());
                else if (at == ir::Atomic::Xchg) call = sfmt("InterlockedExchange(%s, %s, %s);", cell.c_str(), u(s.c).c_str(), old.c_str());
                else if (at == ir::Atomic::MinS || at == ir::Atomic::MaxS)
                    call = sfmt("%s = %s(%s, %s);", old.c_str(), fn[s.aux], lds(s).c_str(), u(s.c).c_str());
                else if (s.dst.none()) call = sfmt("%s(%s, %s);", fn[s.aux], cell.c_str(), u(s.c).c_str());
                else call = sfmt("%s(%s, %s, %s);", fn[s.aux], cell.c_str(), u(s.c).c_str(), old.c_str());
                bool need_old = s.dst.none() && (at == ir::Atomic::CmpXchg || at == ir::Atomic::Xchg || at == ir::Atomic::MinS || at == ir::Atomic::MaxS);
                if (!s.dst.none()) line(depth, "uint " + name(s.dst) + " = 0u;");
                if (need_old) call = "{ uint xl_old; " + call + " }";
                if (at == ir::Atomic::MinS || at == ir::Atomic::MaxS) {
                    // xl_imin/xl_imax check the index themselves
                } else if (!spare) {
                    call = sfmt("if (%s < %uu) ", lds(s).c_str(), f.lds_dwords) + call;
                } else if (!s.dst.none()) {
                    call += sfmt(" if (%s >= %uu) %s = 0u;", lds(s).c_str(), f.lds_dwords, old.c_str());
                }
                text = call;
                break;
            }
            default: {
                if (s.dst.none()) return;
                if (wave && s.dst.k == VK::M) {
                    // this lane's bit of a mask
                    text = W == 32 ? sfmt("xl_setbit32(%s, l, %s);", sname(s.dst.n).c_str(), rhs(s).c_str())
                                   : sfmt("xl_setbit(%s, %s, l, %s);", sname(s.dst.n).c_str(), sname(s.dst.n + 1).c_str(), rhs(s).c_str());
                } else {
                    std::string decl = s.dst.k == VK::T ? "uint " : s.dst.k == VK::B ? "bool " : "";
                    text = decl + name(s.dst) + " = " + rhs(s) + ";";
                }
            }
        }
        if (!heap_pre.empty()) line(depth, heap_pre);  // the heap locals the statement uses
        if (!s.guard.none()) {
            std::string gname = (s.guard.k == VK::M && s.guard.n == reg::exec_lo && !exec_bit.empty()) ? exec_bit : name(s.guard);
            line(depth, "if (" + gname + ") { " + text + " }");
        } else {
            line(depth, text);
        }
    }

    static bool reads(const ir::Stmt& s, VK k, uint32_t n) {
        for (const Val* v : {&s.a, &s.b, &s.c, &s.d, &s.e, &s.f})
            if (v->k == k && v->n == n) return true;
        return false;
    }

    // The statements of one block. Wave model: runs of lane statements become one loop over the lanes; a run
    // ends where a later statement must see what all lanes did (README.md, "Wave model").
    void block_body(int depth, const ir::Block& b) {
        if (!wave) {
            for (auto& s : b.stmts) {
                if (s.op == Opc::Barrier && !barrier_pairs.empty()) {
                    auto pair = std::find_if(barrier_pairs.begin(), barrier_pairs.end(), [&](const BarrierPair& p) {
                        return &s == p.left || &s == p.right;
                    });
                    if (pair != barrier_pairs.end()) {
                        if (&s == pair->left) {
                            line(depth - 1, "}");
                            line(depth - 1, "GroupMemoryBarrierWithGroupSync();  // both native wave paths");
                            line(depth - 1, sfmt("if (next <= 0x%xu) {", b.offset));
                        }
                        continue;
                    }
                }
                stmt(depth, s, "");
            }
            return;
        }
        size_t n = b.stmts.size();
        for (size_t k = 0; k < n;) {
            if (!b.stmts[k].lane) {
                stmt(depth, b.stmts[k++], "");
                continue;
            }
            // one group: lane statements of whole instructions
            size_t end = k;
            std::set<uint32_t> mask_written;  // scalar registers whose bits lanes of this group write
            // scalar registers lanes of this group read as numbers: a later instruction of the group must not write their
            // bits (lane l would read bits lanes below it had already changed; translator 57, found by tests\hy_loops)
            std::set<uint32_t> num_read;
            bool exec_written = false, has_lds = false, cross = false;
            int snap = -1;
            while (end < n && b.stmts[end].lane) {
                // the next instruction: [end, e2)
                size_t e2 = end;
                bool i_lds = false, i_cross = false, i_reads_written = false, i_exec = false;
                int i_snap = -1;
                std::set<uint32_t> i_masks, i_num;
                while (e2 < n && b.stmts[e2].lane && b.stmts[e2].code_offset == b.stmts[end].code_offset) {
                    const ir::Stmt& s = b.stmts[e2++];
                    for (const Val* v : {&s.a, &s.b, &s.c, &s.d, &s.e, &s.f})
                        if (v->k == VK::S) i_num.insert(v->n);
                    if (s.op == Opc::LaneBit && W == 64) i_num.insert(s.a.n + 1);
                    if (s.op == Opc::LdsLoad || s.op == Opc::LdsStore || s.op == Opc::LdsSubLoad ||
                        s.op == Opc::LdsSubStore || s.op == Opc::LdsAtomic ||
                        s.op == Opc::GlobalLoad || s.op == Opc::GlobalStore || (s.op >= Opc::GlobalAtomicAdd && s.op <= Opc::GlobalAtomicFmin)) i_lds = true;
                    if (s.op == Opc::LaneRead) i_cross = true, i_snap = (int)s.a.n;
                    if (s.op == Opc::LaneBit) i_cross = true;
                    if (s.dst.k == VK::M) {
                        i_masks.insert(s.dst.n);
                        if (W == 64) i_masks.insert(s.dst.n + 1);
                        if (s.dst.n == reg::exec_lo) i_exec = true;
                    }
                    for (uint32_t r : mask_written)
                        if (reads(s, VK::S, r)) i_reads_written = true;
                }
                bool first = end == k;
                bool i_writes_read = false;
                for (uint32_t r : i_masks)
                    if (num_read.count(r)) i_writes_read = true;
                if (!first && (exec_written || cross || i_cross || (has_lds && i_lds) || i_reads_written || i_writes_read)) break;
                end = e2;
                num_read.insert(i_num.begin(), i_num.end());
                exec_written |= i_exec, has_lds |= i_lds, cross |= i_cross;
                if (i_snap >= 0) snap = i_snap;
                mask_written.insert(i_masks.begin(), i_masks.end());
            }
            const char* loop = keep_lane_loops ? "[loop] " : "";
            if (snap >= 0) line(depth, sfmt("%sfor (uint xl_i = 0u; xl_i < %uu; xl_i++) xl_snap[xl_i] = v%d[xl_i];", loop, W, snap));
            line(depth, sfmt("%sfor (uint l = 0u; l < %uu; l++) {", loop, W));
            // EXEC's bit is read once per lane unless the group changes it (then the group is one instruction)
            std::string eb;
            if (!exec_written) {
                line(depth + 1, "bool xl_e = " + bit(reg::exec_lo, "l") + ";");
                eb = "xl_e";
            }
            for (size_t q = k; q < end; q++) stmt(depth + 1, b.stmts[q], eb);
            line(depth, "}");
            k = end;
        }
    }

    std::string cond_text(const ir::Block& b) const {
        std::string c;
        if (wave && b.cond.k == VK::M) {
            // a wave-wide test: is any lane's bit set
            c = W == 64 ? sfmt("((%s | %s) != 0u)", sname(b.cond.n).c_str(), sname(b.cond.n + 1).c_str()) : sfmt("(%s != 0u)", sname(b.cond.n).c_str());
        } else {
            c = name(b.cond);
        }
        return b.sense ? c : "!" + c;
    }

    size_t index_of(uint32_t offset) const {
        for (size_t i = 0; i < f.blocks.size(); i++)
            if (f.blocks[i].offset == offset) return i;
        return f.blocks.size();
    }

    void find_loops() {
        for (size_t i = 0; i < f.blocks.size(); i++) {
            auto& b = f.blocks[i];
            if (!b.reachable || (b.term != ir::TermK::Jump && b.term != ir::TermK::Branch)) continue;
            has_branches = true;
            if (b.target <= b.offset) loops.push_back({index_of(b.target), i});
        }
        // make the ranges nest: two that overlap without nesting become one
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t x = 0; x < loops.size() && !changed; x++)
                for (size_t y = 0; y < loops.size() && !changed; y++) {
                    if (x == y) continue;
                    Loop &a = loops[x], &c = loops[y];
                    bool same = a.first == c.first && a.last == c.last;
                    bool cross = a.first < c.first && c.first <= a.last && a.last < c.last;
                    if (same || cross) {
                        a.last = std::max(a.last, c.last);
                        loops.erase(loops.begin() + y);
                        changed = true;
                    }
                }
        }
        std::sort(loops.begin(), loops.end(), [](const Loop& a, const Loop& b) { return a.first != b.first ? a.first < b.first : a.last > b.last; });
    }

    // RDNA's S_BARRIER rendezvous is shared by the waves of a group. D3D needs them at
    // the same static sync instruction. Recognize two adjacent alternatives only when
    // every path from a top-level postdominator visits exactly one of the two sites.
    // Nothing on the right path may run before its barrier. We can then open the left
    // guard around its barrier and resume the same guard afterward (next is unchanged).
    void find_mesh_barrier_pairs() {
        if (stage != HwStage::MS || wave) return;
        size_t start = 0;
        for (size_t right = 1; right < f.blocks.size(); ++right) {
            size_t left = right - 1;
            if (uniform[left]) start = left;
            const auto& a = f.blocks[left];
            const auto& b = f.blocks[right];
            if (uniform[left] || uniform[right] || !a.reachable || !b.reachable ||
                a.term != ir::TermK::Jump || a.target <= b.offset) continue;
            auto is_barrier = [](const ir::Stmt& s) { return s.op == Opc::Barrier; };
            auto first = std::find_if(a.stmts.begin(), a.stmts.end(), is_barrier);
            auto second = std::find_if(b.stmts.begin(), b.stmts.end(), [](const ir::Stmt& s) { return s.op != Opc::Note; });
            if (first == a.stmts.end() || second == b.stmts.end() || !is_barrier(*second) ||
                !first->guard.none() || !second->guard.none() ||
                std::find_if(first + 1, a.stmts.end(), is_barrier) != a.stmts.end()) continue;

            bool covered = true;
            for (const auto& loop : loops)
                if (loop.first <= right && start <= loop.last) covered = false;
            for (size_t j = start; covered && j < left; ++j) {
                const auto& block = f.blocks[j];
                if (!block.reachable) continue;
                covered = block.term != ir::TermK::End;
                if (block.term == ir::TermK::Branch || block.term == ir::TermK::Jump)
                    covered = block.target > block.offset && block.target <= b.offset;
                if (j != start && std::any_of(block.stmts.begin(), block.stmts.end(), is_barrier)) covered = false;
            }
            if (covered) barrier_pairs.push_back({&*first, &*second});
        }
    }

    // GS_ALLOC_REQ publishes scalar counts to the whole group. When the allocator
    // and exporters are separated by an unconditional join, broadcast the leader's
    // counts there, before any export can observe the groupshared words.
    void find_mesh_count_join() {
        if (stage != HwStage::MS || wave) return;
        size_t last = SIZE_MAX, first_export = f.blocks.size();
        for (size_t i = 0; i < f.blocks.size(); ++i) {
            if (!f.blocks[i].reachable) continue;
            for (const auto& stmt : f.blocks[i].stmts) {
                if (stmt.op == Opc::MeshCounts) last = i;
                if (stmt.op == Opc::StageOut) first_export = std::min(first_export, i);
            }
        }
        if (last == SIZE_MAX || last >= first_export || first_export == f.blocks.size()) return;
        for (size_t i = last + 1; i <= first_export; ++i) {
            if (uniform[i]) {
                publish_mesh_counts = i;
                break;
            }
        }
    }

    // Blocks [lo, hi]; `from`: loops before this index are the enclosing ones. `encl`: the innermost enclosing
    // loop (null at the top level).
    void range(int depth, size_t lo, size_t hi, size_t from, const Loop* encl) {
        for (size_t i = lo; i <= hi;) {
            size_t k = from;
            while (k < loops.size() && loops[k].first < i) k++;
            if (k < loops.size() && loops[k].first == i && loops[k].last <= hi) {
                const Loop& lp = loops[k];
                line(depth, sfmt("if (next <= 0x%xu) {", f.blocks[lp.last].offset));
                line(depth + 1, sfmt("while (true) {  // loop +0x%x..+0x%x", f.blocks[lp.first].offset, f.blocks[lp.last].offset));
                range(depth + 2, lp.first, lp.last, k + 1, &lp);
                // A normal exit can still carry the previous iteration's target.
                // Only an explicit backward jump out of this loop may restart its parent.
                if (encl) line(depth + 2, sfmt("next = max(next, 0x%xu);", f.blocks[lp.last].offset + 1));
                line(depth + 2, "break;");
                line(depth + 1, "}");
                line(depth, "}");
                // a backward branch out of that loop to a header further out
                if (encl)
                    line(depth, sfmt("if (next < 0x%xu) { if (next >= 0x%xu) continue; else break; }", f.blocks[lp.first].offset,
                                     f.blocks[encl->first].offset));
                i = lp.last + 1;
                continue;
            }
            const ir::Block& b = f.blocks[i];
            if (b.reachable) {
                if (i == publish_mesh_counts) {
                    line(depth, "GroupMemoryBarrierWithGroupSync();  // publish GS_ALLOC_REQ");
                }
                bool bare = !encl && (i == 0 || uniform[i] || !has_branches);
                if (!bare) line(depth, sfmt("if (next <= 0x%xu) {  // block +0x%x", b.offset, b.offset));
                else line(depth, sfmt("// block +0x%x", b.offset));
                int d = bare ? depth : depth + 1;
                block_body(d, b);
                if (b.term == ir::TermK::Jump || b.term == ir::TermK::Branch) {
                    line(d, note(b.term_offset));
                    std::string jump = sfmt("next = 0x%xu;", b.target);
                    if (b.target <= b.offset) {
                        // backward: restart the loop that holds the target
                        bool inner = encl && index_of(b.target) >= encl->first;
                        jump += inner ? " continue;" : " break;";
                    }
                    if (b.term == ir::TermK::Jump) line(d, jump);
                    else line(d, "if (" + cond_text(b) + ") { " + jump + " }");
                }
                if (!bare) line(depth, "}");
            }
            i++;
        }
    }

    void scan() {
        auto note = [&](const Val& v) {
            if (v.k == VK::V) used_v.insert(v.n);
            if (v.k == VK::S) used_s.insert(v.n);
            if (v.k == VK::M) {
                if (wave) {
                    used_s.insert(v.n);
                    if (W == 64) used_s.insert(v.n + 1);
                } else {
                    used_m.insert(v.n);
                }
            }
            if (v.k == VK::Lane) uses_lane = true;
            if (v.k == VK::D) used_d.insert(v.n);
        };
        for (auto& b : f.blocks) {
            if (!b.reachable) continue;
            note(b.cond);
            for (auto& s : b.stmts) {
                note(s.dst), note(s.a), note(s.b), note(s.c), note(s.d), note(s.e), note(s.f), note(s.guard);
                if (s.op == Opc::LaneRead) uses_snap = true;
                if (s.op == Opc::FExtrema3Half) uses_extrema3_half = true;
                if (s.op == Opc::ImgSample && (s.imm & ir::kImgGather) && (s.imm & ir::kImgLod)) uses_gather_level = true;
                if (s.op == Opc::F16Transc) uses_f16_transcendental = true;
                if (s.op == Opc::ImgStore && (s.imm & ir::kStoreHalves)) uses_half_widen = true;
                note(s.ri), note(s.si);
                for (auto& v : s.x) note(v);
                if (s.op == Opc::StageIn && (s.aux == (uint8_t)ir::StageInKind::Position || s.aux == (uint8_t)ir::StageInKind::PixelCoord) &&
                    stage == HwStage::PS)
                    uses_pos = true;
                if (s.op == Opc::StageIn && s.aux == (uint8_t)ir::StageInKind::Face) uses_face = true;
                if (s.op == Opc::LaneBit) used_s.insert(s.a.n), used_s.insert(s.a.n + (W == 64 ? 1 : 0));
                if (s.op == Opc::ReadFirst || s.op == Opc::MbCnt) used_s.insert(reg::exec_lo), used_s.insert(reg::exec_hi);
            }
        }
        if (wave) {
            used_s.insert(reg::exec_lo);
            if (W == 64) used_s.insert(reg::exec_hi);
        }
        if (f.light_sections || (f.quad && uses_lane)) uses_pos = true;  // the quad lane index comes from the pixel position
    }

    void declarations() {
        for (unsigned t = 0; t < f.program_tables.size(); ++t) {
            out += sfmt("static const uint xl_program%u[] = {", t);
            for (uint32_t word : f.program_tables[t]) out += sfmt("0x%08xu,", word);
            out += "};\n";
        }
        if (f.global_window) out += "cbuffer xl_va_bounds : register(b0,space96) { uint xl_va_lo, xl_va_hi, xl_va_size; };\n"
                                    "RWByteAddressBuffer xl_va : register(u0,space96);\n"
                                    "ByteAddressBuffer xl_directory : register(t0,space96);\n"
                                    "RWByteAddressBuffer xl_homes[] : register(u1,space96);\n"
R"(
uint3 xl_lookup(uint64_t addr, bool write) {
    uint lo = 0u, hi = xl_directory.Load(0);
    while (lo < hi) {
        uint mid = lo + (hi - lo) / 2u;
        uint2 base = xl_directory.Load2(16u + mid * 24u);
        if ((((uint64_t)base.y << 32) | base.x) <= addr) lo = mid + 1u;
        else hi = mid;
    }
    if (!lo) return 0u;
    uint at = 16u + (lo-1u) * 24u;
    uint4 row = xl_directory.Load4(at);
    uint64_t delta = addr - (((uint64_t)row.y << 32) | row.x);
    if (delta >= row.z || (write && !(row.w & 0x80000000u))) return 0u;
    return uint3(row.w & 0x7fffffffu, xl_directory.Load(at+16u) + (uint)delta, row.z-(uint)delta);
}
bool xl_span(uint64_t addr, uint bytes, bool write, out uint3 a, out uint3 b) {
    a = xl_lookup(addr, write); b = 0u;
    if (a.z >= bytes) return true;
    if (!a.z || addr + a.z < addr) return false;
    b = xl_lookup(addr + a.z, write);
    return b.z >= bytes - a.z;
}
uint2 xl_part(uint3 a, uint3 b, uint off) {
    return off < a.z ? uint2(a.x, a.y + off) : uint2(b.x, b.y + off - a.z);
}
)";
        // (translator 74) one dword of title memory at a byte address whose two low bits the access ignores
        if (f.global_window && f.buffer_address_loads) out += R"(uint xl_buffer_dword(uint64_t addr) {
    addr &= ~3ull;
    uint64_t d = addr - (((uint64_t)xl_va_hi << 32) | xl_va_lo);
    if (xl_va_size >= 4u && d <= xl_va_size - 4u) return xl_va.Load((uint)d);
    uint3 a = xl_lookup(addr, false);
    return a.z >= 4u ? xl_homes[NonUniformResourceIndex(a.x)].Load(a.y) : 0u;
}
)";
        // (only in programs that use it: a change of the common text would reach every program's DXIL)
        if (uses_gather_level) out += R"(// (translator 109) The left texel of a gather's footprint along one axis of a level `size` texels wide, by the rule the
// host's texture unit applies to its own Gather (measured on the RTX 5080, 621.14: tests/gatherlevel and README.md
// "Gathers at a level"): a NaN coordinate reads as 0; the coordinate is cut to 21 fractional bits (toward -inf),
// multiplied by the size, rounded to 8 fractional bits (half up), and half a texel is subtracted; the integer part is
// the texel. Coordinates beyond +-16 are clamped there (every footprint past them, with offsets in [-8, 7], lies
// outside the image on the same side; the product stays exact in 64 bits).
int xl_gather_left(float u, uint size) {
    const float c = isnan(u) ? 0.0 : clamp(u, -16.0, 16.0);
    const int64_t q = (((int64_t)floor(c * 2097152.0) * (int64_t)size) + 4096) >> 13;
    return (int)((q - 128) >> 8);
}
)";
        if (uses_extrema3_half) {
            // Preserve the selected half's payload and signed zero. A host float minimum
            // can quiet NaNs before selection or discard the sign of a zero.
            out += sfmt("static const bool xl_h_ieee = %s, xl_h_daz = %s, xl_h_ftz = %s, xl_h_dx10_clamp = %s;\n",
                        g.ieee_mode ? "true" : "false", g.float_mode & 0x40 ? "false" : "true",
                        g.float_mode & 0x80 ? "false" : "true", g.dx10_clamp ? "true" : "false");
            out += R"(
uint xl_half_flush(uint x) { return (x & 0x7fffu) < 0x0400u ? x & 0x8000u : x; }
uint xl_half_order(uint x) { return x ^ ((x & 0x8000u) != 0u ? 0xffffu : 0x8000u); }
uint xl_extrema_f16(uint a, uint b, bool maximum) {
    uint ma = a & 0x7fffu, mb = b & 0x7fffu;
    if (xl_h_ieee && ma > 0x7c00u && ma < 0x7e00u) return a | 0x0200u;
    if (xl_h_ieee && mb > 0x7c00u && mb < 0x7e00u) return b | 0x0200u;
    if (ma > 0x7c00u) return b;
    if (mb > 0x7c00u) return a;
    if (maximum) return xl_half_order(a) > xl_half_order(b) ? a : b;
    return xl_half_order(a) < xl_half_order(b) ? a : b;
}
bool xl_half_equal(uint a, uint b) { return a == b || ((a | b) & 0x7fffu) == 0u; }
uint xl_extrema3_f16(uint a, uint b, uint c, bool maximum, bool clamp_result, bool median) {
    if (xl_h_daz) { a = xl_half_flush(a); b = xl_half_flush(b); c = xl_half_flush(c); }
    uint r = xl_extrema_f16(xl_extrema_f16(a, b, maximum), c, maximum);
    if (median && max(a & 0x7fffu, max(b & 0x7fffu, c & 0x7fffu)) <= 0x7c00u) {
        uint top = xl_extrema_f16(xl_extrema_f16(a, b, true), c, true);
        r = xl_half_equal(top, a) ? xl_extrema_f16(b, c, true) :
            xl_half_equal(top, b) ? xl_extrema_f16(a, c, true) : xl_extrema_f16(a, b, true);
    }
    if (xl_h_ftz) r = xl_half_flush(r);
    if (!clamp_result) return r;
    if ((r & 0x7fffu) > 0x7c00u) return xl_h_dx10_clamp ? 0u : r;
    return (r & 0x8000u) != 0u ? 0u : min(r, 0x3c00u);
}
)";
        }
        if (f.runtime_samplers) {
            using namespace runtime_sampler;
            out += sfmt("ByteAddressBuffer xl_sampler_table : register(t0, space%u);\n"
                        "RWByteAddressBuffer xl_sampler_misses : register(u0, space%u);\n"
                        "uint xl_sampler_slot(uint4 words, bool comparison, bool active) {\n"
                        "    uint fallback = comparison ? %uu : %uu;\n"
                        "    if (!active) return fallback;\n"
                        "    uint h = 0x%xu;\n"
                        "    [unroll] for (uint w = 0; w < 4; ++w) h = (h ^ words[w]) * 0x%xu;\n"
                        "    h ^= h >> 16;\n", kSpace, kSpace, kComparisonFallbackSlot, kFallbackSlot,
                        kHashSeed, kHashMultiplier);
            out += sfmt(
                        "    [loop] for (uint probe = 0; probe < %uu; ++probe) {\n"
                        "        uint offset = ((h + probe) & %uu) * %uu;\n"
                        "        uint slots = xl_sampler_table.Load(offset + 16u);\n"
                        "        if (slots == 0u) break;\n"
                        "        if (all(xl_sampler_table.Load4(offset) == words)) {\n"
                        "            uint slot = (slots >> (comparison ? 16u : 0u)) & 0xffffu;\n"
                        "            if (slot > 0u && slot <= %uu) return slot - 1u;\n"
                        "            break;\n"
                        "        }\n"
                        "    }\n"
                        "    xl_sampler_misses.InterlockedAdd(0u, 1u);\n"
                        "    return fallback;\n"
                        "}\n", kMaxProbes, kBuckets - 1, (uint32_t)sizeof(Entry), kFallbackSlot);
        }
        for (size_t k = 0; k < f.resources.size(); k++) {
            auto& r = f.resources[k];
            std::string n = res_name((int)k);
            uint32_t space = kRootSpace + r.root_param;
            if (r.root_type == 5 || r.root_type == 6) {
                // from a descriptor heap: a local at each use (obj); a constant buffer needs its layout
                if (r.kind == 13) out += sfmt("struct xl_h%u_cb { uint4 w[%u]; };\n", (uint32_t)k, std::min(std::max((r.cb_bytes + 15) / 16, 1u), 4096u));
                continue;
            }
            if (r.root_type == 0) {
                // root constants: the title's 32-bit values, in order
                out += sfmt("cbuffer %s : register(b0, space%u) {", n.c_str(), space);
                for (uint32_t d = 0; d < r.count; d++) out += sfmt(" uint %s%u;", n.c_str(), d);
                out += " };\n";
                continue;
            }
            uint32_t idx = r.table_index;
            char c = r.cls == 0 ? 't' : r.cls == 1 ? 'u' : 'b';
            const char* rw = r.cls == 1 ? "RW" : "";
            const char* ch = r.typed_atomic ? "uint" : r.is_float == 1 ? "float4" : "uint4";   // (typed_atomic: translator 123)
            switch (r.kind) {
                case 13: {
                    uint32_t vecs = (r.cb_bytes + 15) / 16;
                    if (vecs > 4096) vecs = 4096;
                    out += sfmt("cbuffer %s : register(b%u, space%u) { uint4 %s_w[%u]; };\n", n.c_str(), idx, space, n.c_str(), vecs ? vecs : 1);
                    break;
                }
                case 11: out += sfmt("%s %s : register(%c%u, space%u);\n", buffer_type(r).c_str(), n.c_str(), c, idx, space); break;
                case 12: {
                    std::string elem = "uint";
                    if (r.stride != 4) {
                        elem = n + "_e";
                        out += sfmt("struct %s { uint w[%u]; };\n", elem.c_str(), r.stride / 4);
                    }
                    out += sfmt("%sStructuredBuffer<%s> %s : register(%c%u, space%u);\n", rw, elem.c_str(), n.c_str(), c, idx, space);
                    break;
                }
                case 10:
                    out += sfmt("%sBuffer<%s> %s : register(%c%u, space%u);\n",
                                rw, r.class_bit >= 0 ? "float4" : ch, n.c_str(), c, idx, space);
                    if (r.class_bit >= 0) {
                        // the same table entry as uint4 (an aliasing range of the host root signature, xs_rootsig.h)
                        out += sfmt("%sBuffer<uint4> %s_i : register(%c%u, space%u);\n", rw, n.c_str(), c, idx, kUintTwinSpace + r.root_param);
                        channel_class = true;
                    }
                    break;
                case 1: case 2: case 4: case 5: case 6: case 7:
                    if (r.root_type == 5) break;  // from the heap: a local at each use
                    out += sfmt("%s %s : register(%c%u, space%u);\n", texture_type(r).c_str(), n.c_str(), c, idx, space);
                    if (r.class_bit >= 0) {
                        // the same table entry as uint4 (an aliasing range of the host root signature, xs_rootsig.h)
                        // (translator 104: every dimension a twin is admitted for: 1D, 1D array, 2D, 2D array, 3D)
                        ir::Resource twin = r;
                        twin.is_float = 0, twin.class_bit = -1;
                        out += sfmt("%s %s_i : register(%c%u, space%u);\n", texture_type(twin).c_str(), n.c_str(), c, idx, kUintTwinSpace + r.root_param);
                        channel_class = true;
                        packed_volume |= r.volume_format_bit >= 0;
                        unorm8_volume |= r.volume_unorm8_bit >= 0;
                    }
                    break;
                case 14: {
                    if (r.root_type == 6) break;  // from the heap: a local at each use
                    const char* ty = r.compare ? "SamplerComparisonState" : "SamplerState";
                    if (r.root_type == 4) {
                        const bool immediate = r.root_param == 0xfd;
                        const uint32_t reg = immediate ? immediate_sampler_register(g.stage, r.table_index) : r.table_index;
                        out += sfmt("%s %s : register(s%u, space%u);  // static sampler, hardware words %08x %08x %08x %08x\n",
                                    ty, n.c_str(), reg, immediate ? kImmediateSamplerSpace : kStaticSamplerSpace,
                                    r.words[0], r.words[1], r.words[2], r.words[3]);
                    }
                    else
                        out += sfmt("%s %s : register(s%u, space%u);\n", ty, n.c_str(), idx, space);
                    break;
                }
                default: break;  // a descriptor the code loads but never uses
            }
        }
        if (channel_class)
            out += sfmt("cbuffer xl_channel_classes : register(b0, space%u) { uint xl_channel_class; };  // bit set: the view has float channels\n",
                        kChannelClassSpace);
        root_far_declarations();
        if (uses_half_widen) {
            // translator 114 (vol32): the float arm of a d16 image store. The console stores the 16-bit data of a d16
            // store into a 16-bit float view as it is; the host's typed store narrows binary32 toward zero, NaN payload
            // truncated (measured for all 2^32 words: f16store_test, d3d12_xs README "RGBA16F stores"), so a binary32
            // that holds the half's exact value with its payload in the top fraction bits narrows back to the same half.
            // Integer only: no float operation, nothing a driver may canonicalise (f16tof32 on the RTX 5080 returned
            // 0x7fff for every NaN half but 0x7fff). Proof: f16store_test (all 65,536 halves widened by this text and
            // stored through RGBA16F Texture3D / Texture2D views, on the RTX and the PC Radeon) and its control (the
            // f16tof32 form must change NaN halves on the RTX); build.cmd runs both.
            out += "// a d16 store's halves widened bit for bit (src/shader/xl_half_widen.hlsli)\n";
            out += kHalfWidenHlsl;
            out += "\n";
        }
        if (unorm8_volume) {
            // translator 114 (vol32): the float arm of a volume store on an 8-bit UNORM view. The console converts
            // binary32 to UNORM8 by its image store; the PC Radeon 1002:13c0 (the console's GPU family, the stand-in as for
            // RGB10A2) rounds the exact product x * 255 to nearest (measured: unormstore_test), while the RTX 5080's typed
            // store differs from it near the midpoints (claude-vol32 u-host-listed: 1,018,448 of 27,283,970 listed words).
            // So the shader selects the console's value and hands the view one it converts back to exactly that value.
            // One source with the kernel that measures it (unormstore_test --emulated).
            out += "// the 8-bit UNORM selection of a volume store (src/shader/xl_unorm8.hlsli)\n";
            out += kUnorm8Hlsl;
            out += "\n";
        }
        if (packed_volume) {
            // Measured on PC Radeon 1002:13c0; the corresponding console rule is inferred. GFX10.3 maps every binary32 input at the exact mathematical half-step.
            // The power-of-two scale is exact. Subtraction is exact near a transition.
            out += R"(
float4 xl_unorm_1010102(float4 value) {
    const float4 levels = float4(1023, 1023, 1023, 3);
    float4 x = saturate(value);
    float4 base = floor(x * levels);
    precise float4 residual = x * (levels + 1.0f) - (base + 0.5f);
    return (base + float4(residual >= x)) / levels;
}
)";
        }
        if (f.lds_dwords)
            out += lds_spare() ? sfmt("groupshared uint xl_lds[%u + 2];  // the thread group's LDS, a zero cell, a cell for atomics past it\n", f.lds_dwords)
                               : sfmt("groupshared uint xl_lds[%u];  // the thread group's LDS\n", f.lds_dwords);
    }

    // ======== per-lane forms of the wave IR: paired and hybrid (README.md 11.11-11.14) ========
    // The wave IR is emitted with one console lane per host thread (two in the paired form of a wave64 program). Scalar
    // statements run in every thread on equal copies (invariant S). A scalar register a lane statement wrote a mask bit
    // into holds only the bits of this thread's lanes ("own bits"); before anything reads it as a number its bits are
    // gathered (a ballot). Lane reads and ballots are wave intrinsics in the paired form and group-memory exchanges at
    // group barriers ("sites") in the hybrid form; LDS order inside a wave and the program's s_barrier are sites in both.
    // Every barrier stands where the whole group passes it equally often by the shape of the text (G1-G4, 11.4).
    enum : int8_t { kFull = -1, kOwn0 = 0, kOwn1 = 1, kOwnX = 2 };
    struct PlState {
        std::vector<int8_t> own = std::vector<int8_t>(256, (int8_t)-1);  // per scalar dword: kFull, or whose bits a copy holds
        uint32_t lds = 0, glob = 0;  // memory access classes (pl_access) since the last site
        std::vector<uint8_t> bindings;  // dirty access classes for bindings both read and written
        bool operator==(const PlState&) const = default;
    };
    struct PlNeed {
        std::vector<uint32_t> ballot;  // scalar dwords read as numbers while threads hold only their own bits
        int value = -1;                // the vector register the instruction reads in other lanes
        bool lane_read = false;        // ... by a LaneRead (paired: a snapshot before the instruction)
        bool order = false, barrier = false;
        std::vector<size_t> uniform;   // scalar loads of memory the program writes (paired: the first lane's value)
        int binding = -1;               // a native memory instruction addresses one binding
        uint8_t access = 0;
        uint32_t lds = 0, glob = 0;    // the instruction's access classes
    };
    std::vector<int> pl_binding_slot;
    unsigned pl_rw_bindings = 0, pl_barrier_loops = 0;
    std::vector<PlState> pl_in;
    std::vector<char> pl_seen;
    std::vector<uint32_t> pl_nsites;
    std::vector<char> gloop;           // per loop: it holds a site (a g-loop, 11.4)
    bool pl_values = false, pl_ballots = false, pl_global_written = false;
    const Loop* pending_test = nullptr;  // the innermost g-loop whose exit test is not placed yet
    bool test_done = false;
    std::string pl_error;
    uint32_t pl_sites = 0, pl_order_sites = 0, pl_ballot_dwords = 0, pl_gloops = 0;

    // The scalar PC is uniform across a console wave. When one full host wave runs
    // the whole group, its tagged loop exit is also a uniform group exit.
    bool single_wave_loops() const {
        return g.single_wave_loops && form == 1 && W == 64 && f.threads[0] * f.threads[1] * f.threads[2] == W &&
               !per_lane_break_loops();
    }
    // Bindings the program both reads and writes are ordered by sites (11.20): the admitted single-wave paired programs,
    // and the tile programs admitted to the hybrid form (11.24), whose two host waves run one console wave.
    bool uav_order() const { return single_wave_loops() || (g.tile_hybrid && form == 2); }

    // Atomics read and write. A binding conflict conservatively orders even two commutative atomics.
    static uint8_t binding_access(Opc op) {
        switch (op) {
            case Opc::BufLoad: case Opc::FmtLoad: case Opc::ImgLoad: case Opc::CbLoad: return 1;
            case Opc::BufStore: case Opc::FmtStore: case Opc::ImgStore: return 2;
            case Opc::BufAtomic: case Opc::ImgAtomic: case Opc::ImgAtomic64: return 3;
            default: return 0;
        }
    }

    bool pl_fail(const char* why) {
        if (pl_error.empty()) pl_error = why;
        return false;
    }
    // Memory access class of a statement: 1 read, 2 write, an atomic 1 << (2 + 2 kind + returns); LDS or the global window.
    static uint32_t pl_access(const ir::Stmt& s, bool& global) {
        global = false;
        auto atomic = [&](uint32_t kind) { return 1u << (2 + 2 * kind + (s.dst.none() ? 0 : 1)); };
        switch (s.op) {
            case Opc::LdsLoad: case Opc::LdsSubLoad: return 1;
            case Opc::LdsStore: case Opc::LdsSubStore: return 2;
            case Opc::LdsAppend: return atomic((uint32_t)ir::Atomic::Add);
            case Opc::LdsAtomic: return atomic(s.aux);
            case Opc::GlobalLoad: case Opc::ScalarAddressLoad: global = true; return 1;
            case Opc::GlobalStore: global = true; return 2;
            case Opc::GlobalAtomicAdd: global = true; return atomic((uint32_t)ir::Atomic::Add);
            case Opc::GlobalAtomicSub: global = true; return atomic((uint32_t)ir::Atomic::Sub);
            case Opc::GlobalAtomicFmax: global = true; return atomic(12);
            case Opc::GlobalAtomicFmin: global = true; return atomic(13);
            default: return 0;
        }
    }
    // Does an access of class x conflict with the accesses `dirty` made since the last site (5.3's rule): a read after a
    // write or atomic, a write after anything, an atomic after anything but the same commutative atomic without return.
    static bool pl_conflict(uint32_t dirty, uint32_t x) {
        if (!dirty) return false;
        if (x == 1) return (dirty & ~1u) != 0;
        if (x == 2) return true;
        uint32_t idx = (uint32_t)std::countr_zero(x) - 2, kind = idx / 2;
        bool ret = idx & 1;
        using A = ir::Atomic;
        bool commutes = kind == (uint32_t)A::Add || kind == (uint32_t)A::Sub || kind == (uint32_t)A::MinU || kind == (uint32_t)A::MaxU ||
                        kind == (uint32_t)A::MinS || kind == (uint32_t)A::MaxS || kind == (uint32_t)A::And || kind == (uint32_t)A::Or ||
                        kind == (uint32_t)A::Xor;
        uint32_t allowed = commutes && !ret ? x : 0u;
        return (dirty & ~allowed) != 0;
    }
    // A scalar statement that loads memory this program writes: 64 per-lane loads could see different values where the
    // console's one load sees one (11.1, invariant S).
    bool loads_written(const ir::Stmt& s) const {
        if (s.lane) return false;
        if (s.op == Opc::ScalarAddressLoad || s.op == Opc::GlobalLoad) return pl_global_written;
        if (s.op == Opc::CbLoad || s.op == Opc::BufLoad || s.op == Opc::FmtLoad || s.op == Opc::ImgLoad)
            return s.res >= 0 && f.resources[s.res].written;
        return false;
    }
    // What the instruction [k, e) of b needs in state st.
    bool pl_need(const ir::Block& b, size_t k, size_t e, const PlState& st, PlNeed& nd) {
        std::set<uint32_t> own_here, written_v;
        auto full = [&](uint32_t n) {
            if (n >= 256) return true;
            if (own_here.count(n)) return pl_fail("a lane mask read as a number by the instruction that writes it");
            if (st.own[n] == kFull || std::find(nd.ballot.begin(), nd.ballot.end(), n) != nd.ballot.end()) return true;
            if (form == 2 && st.own[n] == kOwnX) return pl_fail("a mask register holds the bits of different halves on different paths");
            nd.ballot.push_back(n);
            return true;
        };
        for (size_t q = k; q < e; q++) {
            const ir::Stmt& s = b.stmts[q];
            if (s.op == Opc::Note) continue;
            if (s.op == Opc::LdsAppend && form == 2) return pl_fail("ds_append needs a single host wave per native wave");
            const bool reads_lane = s.op == Opc::ReadLane || s.op == Opc::ReadFirst;
            auto operand = [&](const Val& v, bool lane_read_source) {
                if (v.k == VK::S) return full(v.n);
                if (!s.lane && (v.k == VK::M || v.k == VK::Lane)) return pl_fail("a wave statement reads a lane's bit");
                if (!s.lane && v.k == VK::V && !lane_read_source) return pl_fail("a wave statement reads a vector register");
                return true;
            };
            for (const Val* v : {&s.a, &s.b, &s.c, &s.d, &s.e, &s.f, &s.ri, &s.si, &s.guard})
                if (!operand(*v, reads_lane && v == &s.a)) return false;
            if (s.op != Opc::ScalarAddressLoad)
                for (auto& v : s.x)
                    if (!operand(v, false)) return false;
            if (s.op == Opc::LaneBit && W == 64 && !full(s.a.n + 1)) return false;
            if (s.op == Opc::ReadFirst || s.op == Opc::SamplerLookup)
                if (!full(reg::exec_lo) || (W == 64 && !full(reg::exec_hi))) return false;
            if (s.op == Opc::LaneRead || reads_lane) {
                if (written_v.count(s.a.n)) return pl_fail("a lane read of a register the same instruction wrote");
                if (nd.value >= 0 && nd.value != (int)s.a.n) return pl_fail("two registers read across lanes by one instruction");
                nd.value = (int)s.a.n;
                if (s.op == Opc::LaneRead) nd.lane_read = true;
            }
            if (s.op == Opc::QuadRead || s.op == Opc::QuadBit || s.op == Opc::QuadAny || s.op == Opc::PackedAny ||
                s.op == Opc::LightReduce || s.op == Opc::MeshCounts || s.op == Opc::StageOut || s.op == Opc::Live)
                return pl_fail("a statement of another stage");
            if (s.op == Opc::Barrier) nd.barrier = true;
            bool global = false;
            uint32_t acc = pl_access(s, global);
            (global ? nd.glob : nd.lds) |= acc;
            if (pl_rw_bindings && s.res >= 0 && pl_binding_slot[s.res] >= 0) {
                if (const uint8_t access = binding_access(s.op)) {
                    int slot = pl_binding_slot[s.res];
                    if (nd.binding >= 0 && nd.binding != slot) return pl_fail("one instruction accesses two ordered bindings");
                    nd.binding = slot;
                    nd.access |= access;
                    const auto dirty = st.bindings[slot];
                    nd.order |= dirty && ((dirty | access) & 2);
                }
            }
            if (loads_written(s)) {
                if (form == 2) return pl_fail("a scalar load of memory the program writes");
                nd.uniform.push_back(q);
            }
            if (s.dst.k == VK::M) {
                if (!s.lane) return pl_fail("a wave statement writes a lane's bit");
                own_here.insert(s.dst.n);
                if (W == 64) own_here.insert(s.dst.n + 1);
            }
            if (s.dst.k == VK::S) {
                if (s.lane) return pl_fail("a lane statement writes a scalar register");
                own_here.erase(s.dst.n);
            }
            if (s.op == Opc::ScalarAddressLoad)
                for (auto& v : s.x)
                    if (v.k == VK::S) own_here.erase(v.n);
            if (s.dst.k == VK::V) written_v.insert(s.dst.n);
        }
        for (int bit = 0; bit < 32; bit++) {
            if ((nd.lds >> bit & 1) && pl_conflict(st.lds, 1u << bit)) nd.order = true;
            if ((nd.glob >> bit & 1) && pl_conflict(st.glob, 1u << bit)) nd.order = true;
        }
        return true;
    }
    bool pl_site(const PlNeed& nd) const {
        return form == 2 ? (!nd.ballot.empty() || nd.value >= 0 || nd.order || nd.barrier) : (nd.order || nd.barrier);
    }
    // sites a set of ballots and a value take in the hybrid form: two ballot words per site
    size_t pl_site_count(size_t ballots) const { return form == 2 ? std::max<size_t>(1, (ballots + 1) / 2) : 1; }
    void pl_apply(PlState& st, const PlNeed& nd, bool site, const ir::Block& b, size_t k, size_t e) const {
        for (uint32_t n : nd.ballot) st.own[n] = kFull;
        if (site) {
            st.lds = st.glob = 0;
            std::fill(st.bindings.begin(), st.bindings.end(), 0);
        }
        if (nd.binding >= 0) st.bindings[nd.binding] |= nd.access;
        st.lds |= nd.lds, st.glob |= nd.glob;
        for (size_t q = k; q < e; q++) {
            const ir::Stmt& s = b.stmts[q];
            if (s.dst.k == VK::M && s.dst.n < 255) {
                st.own[s.dst.n] = kOwn0;
                if (W == 64) st.own[s.dst.n + 1] = kOwn1;
            }
            if (s.dst.k == VK::S && s.dst.n < 256) st.own[s.dst.n] = kFull;
            if (s.op == Opc::ScalarAddressLoad)
                for (auto& v : s.x)
                    if (v.k == VK::S && v.n < 256) st.own[v.n] = kFull;
        }
    }
    void cond_dwords(const ir::Block& b, std::vector<uint32_t>& out) const {
        if (b.term != ir::TermK::Branch) return;
        if (b.cond.k == VK::M) {
            out.push_back(b.cond.n);
            if (W == 64) out.push_back(b.cond.n + 1);
        } else if (b.cond.k == VK::S) {
            out.push_back(b.cond.n);
        }
    }
    // One block from its entry state st; out: the state at its end.
    bool pl_block(size_t bi, PlState st, PlState& out, uint32_t& nsites) {
        const ir::Block& b = f.blocks[bi];
        nsites = 0;
        const size_t n = b.stmts.size();
        for (size_t k = 0; k < n;) {
            size_t e = k + 1;
            while (e < n && b.stmts[e].op != Opc::Note) e++;
            PlNeed nd;
            if (!pl_need(b, k, e, st, nd)) return false;
            const bool site = pl_site(nd);
            if (site) {
                nsites += (uint32_t)pl_site_count(nd.ballot.size());
                pl_order_sites += nd.order || nd.barrier;
            }
            pl_values |= nd.value >= 0;
            pl_ballots |= !nd.ballot.empty();
            pl_ballot_dwords += (uint32_t)nd.ballot.size();
            pl_apply(st, nd, site, b, k, e);
            k = e;
        }
        std::vector<uint32_t> cd;
        cond_dwords(b, cd);
        std::vector<uint32_t> need;
        for (uint32_t r : cd)
            if (r < 256 && st.own[r] != kFull) {
                if (form == 2 && st.own[r] == kOwnX) return pl_fail("a mask register holds the bits of different halves on different paths");
                need.push_back(r);
            }
        if (!need.empty()) {
            if (form == 2) nsites += (uint32_t)pl_site_count(need.size()), st.lds = st.glob = 0;
            pl_ballots = true;
            pl_ballot_dwords += (uint32_t)need.size();
            for (uint32_t r : need) st.own[r] = kFull;
        }
        out = st;
        return true;
    }
    static int8_t join_own(int8_t a, int8_t b) {
        if (a == b) return a;
        if (a == kFull) return b;
        if (b == kFull) return a;
        return kOwnX;
    }
    // The states at block entries (a forward data flow to a fixed point), the sites, the g-loops.
    bool pl_analyse() {
        const size_t n = f.blocks.size();
        PlState initial;
        if (uav_order()) {
            pl_binding_slot.assign(f.resources.size(), -1);
            for (const auto& block : f.blocks)
                for (const auto& s : block.stmts)
                    if (s.res >= 0 && (binding_access(s.op) & 1) && f.resources[s.res].written && pl_binding_slot[s.res] < 0)
                        pl_binding_slot[s.res] = int(pl_rw_bindings++);
            initial.bindings.resize(pl_rw_bindings);
        }
        pl_in.assign(n, initial);
        pl_seen.assign(n, 0);
        pl_nsites.assign(n, 0);
        for (auto& b : f.blocks)
            for (auto& s : b.stmts)
                if (s.op == Opc::GlobalStore || s.op == Opc::GlobalAtomicAdd || s.op == Opc::GlobalAtomicSub || s.op == Opc::GlobalAtomicFmax || s.op == Opc::GlobalAtomicFmin)
                    pl_global_written = true;
        if (!n) return true;
        pl_seen[0] = 1;
        for (bool changed = true; changed;) {
            changed = false;
            pl_values = pl_ballots = false;
            pl_order_sites = pl_ballot_dwords = 0;
            for (size_t i = 0; i < n; i++) {
                const ir::Block& b = f.blocks[i];
                if (!pl_seen[i] || !b.reachable) continue;
                PlState out;
                uint32_t ns = 0;
                if (!pl_block(i, pl_in[i], out, ns)) return false;
                pl_nsites[i] = ns;
                size_t succ[2];
                int m = 0;
                if (b.term == ir::TermK::Jump || b.term == ir::TermK::Branch) succ[m++] = index_of(b.target);
                if (b.term == ir::TermK::Fall || b.term == ir::TermK::Branch) succ[m++] = i + 1;
                for (int q = 0; q < m; q++) {
                    size_t j = succ[q];
                    if (j >= n) continue;
                    if (!pl_seen[j]) {
                        pl_in[j] = out, pl_seen[j] = 1, changed = true;
                        continue;
                    }
                    PlState jn = pl_in[j];
                    for (size_t r = 0; r < jn.own.size(); r++) jn.own[r] = join_own(jn.own[r], out.own[r]);
                    jn.lds |= out.lds, jn.glob |= out.glob;
                    for (unsigned r = 0; r < pl_rw_bindings; ++r) jn.bindings[r] |= out.bindings[r];
                    if (!(jn == pl_in[j])) pl_in[j] = jn, changed = true;
                }
            }
        }
        pl_sites = 0;
        for (uint32_t s : pl_nsites) pl_sites += s;
        gloop.assign(loops.size(), 0);
        pl_gloops = 0;
        for (size_t k = 0; k < loops.size(); k++) {
            for (size_t i = loops[k].first; i <= loops[k].last; i++)
                if (pl_nsites[i]) {
                    ++pl_barrier_loops;
                    gloop[k] = !single_wave_loops();
                    break;
                }
            pl_gloops += gloop[k];
        }
        return true;
    }
    bool is_gloop(const Loop* lp) const { return lp && gloop[(size_t)(lp - loops.data())]; }
    std::string xl_in(const Loop& lp) const {
        uint32_t H = f.blocks[lp.first].offset, E = f.blocks[lp.last].offset + 1;
        return sfmt("(next < 0x%xu || (next >= 0x80000000u && (next & 0x7fffffffu) >= 0x%xu && (next & 0x7fffffffu) < 0x%xu))", E, H, E);
    }
    std::string tag_in(uint32_t H, uint32_t E) const {
        return sfmt("(next >= 0x80000000u && (next & 0x7fffffffu) >= 0x%xu && (next & 0x7fffffffu) < 0x%xu)", H, E);
    }
    // README.md 11.16 / 11.18: in a paired program no plain loop holds a `break` or a `continue`. With a `break`, DXC
    // keeps a second, never taken backward edge on the exit of a loop a wave intrinsic depends on ("dx.break"); such
    // loops did not end on the RTX 5080: inside the g-loop of f08d0079ef441f30 (11.16) and, without any barrier, the
    // two nested loops of a6ddaf8cac41724f (11.18, translator 63). The hybrid form (no wave intrinsic, so no such edge)
    // keeps its text.
    bool tag_loops() const { return form == 1 && !per_lane_break_loops(); }
    // paired: the wave's number of a scalar dword from each lane's own bit (a host wave is one console wave; a thread
    // holds lanes l0 and l0 + 32, which are bit l0 of the low and of the high dword alike)
    std::string ballot_paired(uint32_t r) const {
        return sfmt("%s = WaveActiveBallot(((%s >> xl_l0) & 1u) != 0u).x;", sname(r).c_str(), sname(r).c_str());
    }
    // One or more sites before the instruction (or the block's test): publish, barrier (closing and reopening the block's
    // gate), collect. `gate` is empty in a bare block.
    void emit_sites(int depth, const std::string& gate, const Loop* encl, const std::vector<uint32_t>& ballots, int value, const PlState& st) {
        const size_t chunks = pl_site_count(ballots.size());
        for (size_t c = 0; c < chunks; c++) {
            std::vector<uint32_t> part;
            if (form == 2)
                for (size_t j = 2 * c; j < std::min(ballots.size(), 2 * c + 2); j++) part.push_back(ballots[j]);
            const bool last = c + 1 == chunks;
            for (size_t j = 0; j < part.size(); j++) {
                const uint32_t r = part[j];
                if (W == 64)
                    line(depth, sfmt("if ((xl_lane >> 5) == %uu && ((%s >> (xl_lane & 31u)) & 1u) != 0u) InterlockedOr(XL_M(xl_g, %zuu), 1u << (xl_lane & 31u));  // ballot",
                                     st.own[r] == kOwn1 ? 1u : 0u, sname(r).c_str(), j));
                else
                    line(depth, sfmt("if (((%s >> xl_lane) & 1u) != 0u) InterlockedOr(XL_M(xl_g, %zuu), 1u << xl_lane);  // ballot", sname(r).c_str(), j));
            }
            if (form == 2 && last && value >= 0) line(depth, sfmt("XL_V(xl_g, xl_lane) = v%d;  // value, by every lane", value));
            const int d0 = gate.empty() ? depth : depth - 1;
            if (!gate.empty()) line(d0, "}");
            const bool test = pending_test && pending_test == encl && !test_done;
            if (test) line(d0, "if (xl_lead && " + xl_in(*encl) + ") xl_xa[xl_g & 1u] = xl_g;  // my wave is still inside");
            line(d0, "XL_SYNC");
            if (test) {
                line(d0, "if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;  // no wave is inside: the group leaves together");
                test_done = true;
            }
            if (!gate.empty()) line(d0, gate + " {");
            for (size_t j = 0; j < part.size(); j++) line(depth, sfmt("%s = XL_M(xl_g - 1u, %zuu);", sname(part[j]).c_str(), j));
        }
    }
    // The lane statements [a, z) of one instruction: once per lane this thread runs (paired wave64: two halves).
    void lane_run(int depth, const ir::Block& b, size_t a, size_t z) {
        bool exec_written = false;
        for (size_t q = a; q < z; q++)
            if (b.stmts[q].dst.k == VK::M && b.stmts[q].dst.n == reg::exec_lo) exec_written = true;
        for (uint32_t h = 0; h < R; h++) {
            cur_h = R == 2 ? (int)h : -1;
            line(depth, "{");
            if (R == 2) line(depth + 1, h ? "uint l = xl_l0 + 32u;" : "uint l = xl_l0;");
            std::string eb;
            if (!exec_written) {
                line(depth + 1, "bool xl_e = " + bit(reg::exec_lo, "l") + ";");
                eb = "xl_e";
            }
            for (size_t q = a; q < z; q++) {
                if (b.stmts[q].op == Opc::Note && h) continue;
                stmt(depth + 1, b.stmts[q], eb);
            }
            line(depth, "}");
        }
        cur_h = -1;
    }
    void block_body_pl(int depth, const ir::Block& b, size_t bi, const std::string& gate, const Loop* encl) {
        PlState st = pl_in[bi];
        const size_t n = b.stmts.size();
        for (size_t k = 0; k < n;) {
            size_t e = k + 1;
            while (e < n && b.stmts[e].op != Opc::Note) e++;
            PlNeed nd;
            pl_need(b, k, e, st, nd);  // (pl_analyse proved it)
            const bool site = pl_site(nd);
            if (site) emit_sites(depth, gate, encl, form == 2 ? nd.ballot : std::vector<uint32_t>{}, nd.value, st);
            if (form == 1)
                for (uint32_t r : nd.ballot) line(depth, ballot_paired(r));
            if (form == 1 && nd.lane_read) {
                cur_snap = sfmt("xl_sn%d", snap_id++);
                if (R == 2)
                    line(depth, sfmt("uint %s_0 = v%d_0, %s_1 = v%d_1;  // the operand before the instruction", cur_snap.c_str(), nd.value,
                                     cur_snap.c_str(), nd.value));
                else line(depth, sfmt("uint %s = v%d;  // the operand before the instruction", cur_snap.c_str(), nd.value));
            }
            pl_apply(st, nd, site, b, k, e);
            for (size_t q = k; q < e;) {
                if (!b.stmts[q].lane) {
                    stmt(depth, b.stmts[q], "");
                    if (std::find(nd.uniform.begin(), nd.uniform.end(), q) != nd.uniform.end()) {
                        // one load for the wave, as on the console: the first lane's value in every lane
                        const ir::Stmt& s = b.stmts[q];
                        if (s.dst.k == VK::S || s.dst.k == VK::T) line(depth, name(s.dst) + " = WaveReadLaneFirst(" + name(s.dst) + ");");
                        if (s.op == Opc::ScalarAddressLoad)
                            for (auto& v : s.x) line(depth, name(v) + " = WaveReadLaneFirst(" + name(v) + ");");
                    }
                    q++;
                    continue;
                }
                size_t z = q;
                while (z < e && b.stmts[z].lane) z++;
                lane_run(depth, b, q, z);
                q = z;
            }
            k = e;
        }
        std::vector<uint32_t> cd, need;
        cond_dwords(b, cd);
        for (uint32_t r : cd)
            if (r < 256 && st.own[r] != kFull) need.push_back(r);
        if (!need.empty()) {
            if (form == 2) emit_sites(depth, gate, encl, need, -1, st);
            else
                for (uint32_t r : need) line(depth, ballot_paired(r));
            for (uint32_t r : need) st.own[r] = kFull;
        }
    }
    // 5.3's emission with the group-uniform skeleton of 11.4: a loop that holds a site is a g-loop.
    void range_pl(int depth, size_t lo, size_t hi, size_t from, const Loop* encl) {
        for (size_t i = lo; i <= hi;) {
            size_t k = from;
            while (k < loops.size() && loops[k].first < i) k++;
            if (k < loops.size() && loops[k].first == i && loops[k].last <= hi) {
                const Loop& lp = loops[k];
                const uint32_t H = f.blocks[lp.first].offset, last = f.blocks[lp.last].offset, E = last + 1;
                if (gloop[k]) {
                    line(depth, sfmt("[loop] for (;;) {  // g-loop +0x%x..+0x%x: every thread of the group makes the same rounds", H, last));
                    line(depth + 1, sfmt("if (next >= 0x80000000u && (next & 0x7fffffffu) >= 0x%xu && (next & 0x7fffffffu) < 0x%xu) next &= 0x7fffffffu;  // a tag of this loop: its next round",
                                         H, E));
                    const size_t mark = out.size();
                    const Loop* saved = pending_test;
                    const bool saved_done = test_done;
                    pending_test = &lp, test_done = false;
                    range_pl(depth + 1, lp.first, lp.last, k + 1, &lp);
                    if (!test_done) {
                        // no site at the loop's own level: the exit test at the top of the round
                        std::string ind((size_t)(depth + 1) * 4, ' ');
                        std::string t = ind + "if (xl_lead && " + xl_in(lp) + ") xl_xa[xl_g & 1u] = xl_g;  // my wave is still inside\n" + ind + "XL_SYNC\n" +
                                        ind + "if (xl_xa[(xl_g - 1u) & 1u] != xl_g - 1u) break;  // no wave is inside: the group leaves together\n";
                        out.insert(mark, t);
                        pl_sites++;
                    }
                    pending_test = saved, test_done = saved_done;
                    line(depth + 1, sfmt("if (next < 0x%xu) next = 0x%xu;  // fell out of the bottom: the wave has left", E, E));
                    line(depth, "}");
                } else if (tag_loops()) {
                    // A plain loop (no site inside) without `break` and `continue`: a backward branch is a tag, as in a
                    // g-loop (it closes every later gate of the round); the loop goes round while the wave holds a tag
                    // of this loop and is left at its bottom, also with a tag of a loop further out.
                    line(depth, sfmt("if (next <= 0x%xu) {", last));
                    line(depth + 1, sfmt("do {  // loop +0x%x..+0x%x", H, last));
                    line(depth + 2, "if " + tag_in(H, E) + " next &= 0x7fffffffu;  // a tag of this loop: its next round");
                    range_pl(depth + 2, lp.first, lp.last, k + 1, &lp);
                    line(depth + 2, sfmt("if (next < 0x%xu) next = 0x%xu;  // fell out of the bottom", E, E));
                    line(depth + 1, "} while " + tag_in(H, E) + ";");
                    line(depth, "}");
                } else {
                    line(depth, sfmt("if (next <= 0x%xu) {", last));
                    line(depth + 1, sfmt("while (true) {  // loop +0x%x..+0x%x", H, last));
                    range_pl(depth + 2, lp.first, lp.last, k + 1, &lp);
                    if (encl) line(depth + 2, sfmt("next = max(next, 0x%xu);", E));
                    line(depth + 2, "break;");
                    line(depth + 1, "}");
                    line(depth, "}");
                    if (encl) {
                        if (is_gloop(encl)) line(depth, sfmt("if (next < 0x%xu) next |= 0x80000000u;  // a backward branch out of that loop: a tag", H));
                        else line(depth, sfmt("if (next < 0x%xu) { if (next >= 0x%xu) continue; else break; }", H, f.blocks[encl->first].offset));
                    }
                }
                i = lp.last + 1;
                continue;
            }
            const ir::Block& b = f.blocks[i];
            if (b.reachable) {
                const bool bare = !encl && (i == 0 || uniform[i]);
                const std::string gate = sfmt("if (next <= 0x%xu)", b.offset);
                if (!bare) line(depth, gate + sfmt(" {  // block +0x%x", b.offset));
                else line(depth, sfmt("// block +0x%x", b.offset));
                const int d = bare ? depth : depth + 1;
                block_body_pl(d, b, i, bare ? std::string() : gate, encl);
                if (b.term == ir::TermK::Jump || b.term == ir::TermK::Branch) {
                    line(d, note(b.term_offset));
                    std::string jump = sfmt("next = 0x%xu;", b.target);
                    if (b.target <= b.offset) {
                        if (is_gloop(encl) || tag_loops()) {
                            jump = sfmt("next = 0x%xu;", 0x80000000u | b.target);  // backward: a tag, taken at the top of the next round
                        } else {
                            bool inner = encl && index_of(b.target) >= encl->first;
                            jump += inner ? " continue;" : " break;";
                        }
                    }
                    if (b.term == ir::TermK::Jump) line(d, jump);
                    else line(d, "if (" + cond_text(b) + ") { " + jump + " }");
                }
                if (!bare) line(depth, "}");
            }
            i++;
        }
    }

    std::string run() {
        const uint8_t* hash = c.hash;
        scan();
        find_loops();
        uniform.assign(f.blocks.size(), false);
        compute_uniform();
        find_mesh_barrier_pairs();
        find_mesh_count_join();
        uint32_t total = f.threads[0] * f.threads[1] * f.threads[2];
        const uint32_t K = (total + W - 1) / W;  // console waves per group
        if (pl) {
            // per-lane forms: End only sets `next` (no return: G3), every block that can be skipped has a gate
            has_branches = true;
            if (stage != HwStage::CS) {
                pl_error = "not a compute program";
                return std::string();
            }
            if (!pl_analyse()) return std::string();
            // group memory (D3D12: 32 KiB): the program's LDS (with lds_spare's two cells past it) and the exchange
            // area (11.5)
            const uint64_t area = (form == 2 ? (pl_values ? 2ull * K * W : 0) + (pl_ballots ? 6ull * K : 0) : 0) + 2;
            if (4 * (area + f.lds_dwords + (lds_spare() ? 2 : 0)) > 32768) {
                pl_error = "the program's LDS and the exchange area exceed 32 KiB of group memory";
                return std::string();
            }
        }
        // Limit the private register file DXC can expand across static lanes. This also
        // applies when several software waves in a group use the same shader body.
        keep_lane_loops = wave && !pl && W * used_v.size() >= 2048;
        // One host invocation owns the whole group in this model. Its lane-indexed
        // register rows can use group memory without sharing a cell with another
        // invocation. Reserve native LDS first and respect the CS 6.0 32 KiB limit.
        const size_t register_words = W * (used_v.size() + size_t(uses_snap));
        // The original six-face compute program alone has 6,400 bytes of
        // indexed rows in its compiled DXIL, below the loop-expansion threshold.
        const bool shared_registers = wave && !pl && stage == HwStage::CS && total > 0 && total <= W &&
                                      register_words >= 1024 && register_words + f.lds_dwords <= 8192;
        auto register_rows = [&](unsigned depth, const char* storage) {
            for (uint32_t v : used_v) line(depth, sfmt("%suint v%u[%u];", storage, v, W));
            if (uses_snap) line(depth, sfmt("%suint xl_snap[%u];", storage, W));
        };
        out += sfmt("// Translated by xshader %u from a console program (%s, wave%u, hash ", kTranslatorVersion, hw_stage_name(g.stage), W);
        for (int k = 0; k < 16; k++) out += sfmt("%02x", hash[k]);
        out += sfmt(").\n// %s\n// Compile with: dxc -T %s -E main -Gis -HV 2021\n\n",
                    form == 1 ? "Paired form (README.md 11.12): a 32-lane host wave runs one native wave, a host lane its lanes l and l + 32."
                    : form == 2 ? "Hybrid form (README.md 11.13): one host thread per native lane, lanes meet in group memory at barriers."
                    : wave ? "Wave model: one host thread runs one native wave, lanes in loops." : "Lane model: one host thread is one native lane.",
                    shader_profile(f).c_str());
        declarations();
        if (pl) {
            // the exchange area of the hybrid (11.2), the group word of the g-loops (11.4), the barrier of both forms
            if (form == 2 && pl_values) out += sfmt("groupshared uint xl_xv[%u];  // value slots [g & 1][wave][lane]\n", 2 * K * W);
            if (form == 2 && pl_ballots) out += sfmt("groupshared uint xl_xm[%u];  // ballot accumulators [g %% 3][wave][2]\n", 6 * K);
            if (pl_sites && !single_wave_loops()) out += "groupshared uint xl_xa[2];  // [g & 1]: a wave is still inside the g-loop\n";
            out += sfmt("#define XL_V(g, i) xl_xv[(((g) & 1u) * %uu + xl_w) * %uu + (i)]\n", K, W);
            out += sfmt("#define XL_M(g, h) xl_xm[(((g) %% 3u) * %uu + xl_w) * 2u + (h)]\n", K);
            if (single_wave_loops())
                out += (f.global_window || pl_rw_bindings) ? "#define XL_SYNC AllMemoryBarrierWithGroupSync();\n" : "#define XL_SYNC GroupMemoryBarrierWithGroupSync();\n";
            else if (form == 2 && pl_ballots)
                out += std::string("#define XL_SYNC { if (xl_lead) { XL_M(xl_g + 1u, 0u) = 0u; XL_M(xl_g + 1u, 1u) = 0u; } ") +
                       (f.global_window || pl_rw_bindings ? "AllMemoryBarrierWithGroupSync" : "GroupMemoryBarrierWithGroupSync") + "(); xl_g++; }\n";
            else if (f.global_window || pl_rw_bindings)  // order sites of the global window (and of read-write bindings) order UAV memory too
                out += "#define XL_SYNC { AllMemoryBarrierWithGroupSync(); xl_g++; }\n";
            else
                out += "#define XL_SYNC { GroupMemoryBarrierWithGroupSync(); xl_g++; }\n";
            if (R == 2)
                out += "// console lane `src` of the wave (paired wave64): host lane src % 32, half src / 32; every lane of the host wave runs it\n"
                       "uint xl_pr(uint a, uint b, uint src) { uint x = WaveReadLaneAt(a, src & 31u), y = WaveReadLaneAt(b, src & 31u); return (src & 32u) != 0u ? y : x; }\n";
        }
        if (shared_registers) register_rows(0, "groupshared ");
        out += stage_structs();
        out += R"(
// 0 * x = 0 even for infinities and NaN (v_mul_legacy_f32)
float xl_mul_legacy(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }
// conversions saturate and map NaN to 0, as the GPU's do
uint xl_ftou(float a) { return a >= 4294967296.0 ? 0xffffffffu : (a > 0.0 ? (uint)a : 0u); }
uint xl_ftoi(float a) { return a >= 2147483648.0 ? 0x7fffffffu : (a <= -2147483648.0 ? 0x80000000u : (a == a ? (uint)(int)a : 0u)); }
uint xl_mulhi_u(uint a, uint b) { return (uint)(((uint64_t)a * (uint64_t)b) >> 32); }
uint xl_mulhi_s(uint a, uint b) { return (uint)(((int64_t)(int)a * (int64_t)(int)b) >> 32); }
uint xl_bfe_u(uint v, uint off, uint n) { n &= 127u; v >>= (off & 31u); return n == 0u ? 0u : (n >= 32u ? v : v & ((1u << n) - 1u)); }
uint xl_bfe_s(uint v, uint off, uint n) { n &= 127u; v >>= (off & 31u); if (n == 0u) return 0u; if (n >= 32u) return v; uint s = 32u - n; return (uint)((int)(v << s) >> s); }
// v_perm_b32: each result byte is the byte of {a (high), b (low)} the selector byte names; 8..11 replicate a
// sign bit, 12 gives 0x00, 13 and above 0xff
uint xl_perm_byte(uint a, uint b, uint sel) {
    sel &= 0xffu;
    if (sel >= 13u) return 0xffu;
    if (sel == 12u) return 0u;
    if (sel >= 8u) { uint word = sel == 11u ? a >> 31 : sel == 10u ? (a >> 15) & 1u : sel == 9u ? b >> 31 : (b >> 15) & 1u; return word != 0u ? 0xffu : 0u; }
    return sel >= 4u ? (a >> ((sel - 4u) * 8u)) & 0xffu : (b >> (sel * 8u)) & 0xffu;
}
uint xl_perm_b32(uint a, uint b, uint sel) {
    return xl_perm_byte(a, b, sel) | xl_perm_byte(a, b, sel >> 8) << 8 | xl_perm_byte(a, b, sel >> 16) << 16 | xl_perm_byte(a, b, sel >> 24) << 24;
}
// lane masks of 64 lanes as two dwords
bool xl_bit(uint lo, uint hi, uint l) { return (((l < 32u ? lo : hi) >> (l & 31u)) & 1u) != 0u; }
void xl_setbit(inout uint lo, inout uint hi, uint l, bool b) {
    uint m = 1u << (l & 31u);
    if (l < 32u) lo = b ? (lo | m) : (lo & ~m); else hi = b ? (hi | m) : (hi & ~m);
}
void xl_setbit32(inout uint lo, uint l, bool b) { uint m = 1u << (l & 31u); lo = b ? (lo | m) : (lo & ~m); }
uint xl_first(uint lo, uint hi) { return lo != 0u ? firstbitlow(lo) : (hi != 0u ? 32u + firstbitlow(hi) : 0u); }
// leading zeros (v_ffbh_u32) and redundant sign bits (v_ffbh_i32), 0xffffffff when there is no such bit
uint xl_ffbh(uint a) { return a == 0u ? 0xffffffffu : 31u - firstbithigh(a); }
uint xl_ffbh_s(uint a) { return (a == 0u || a == 0xffffffffu) ? 0xffffffffu : 31u - firstbithigh((int)a); }
uint2 xl_sh64(uint lo, uint hi, uint n, uint kind) {
    uint64_t v = (uint64_t)lo | ((uint64_t)hi << 32);
    n &= 63u;
    uint64_t r = kind == 0u ? v << n : kind == 1u ? v >> n : (uint64_t)((int64_t)v >> n);
    return uint2((uint)r, (uint)(r >> 32));
}
uint xl_bitrep(uint a) { uint r = 0u; for (uint i = 0u; i < 16u; i++) r |= ((a >> i) & 1u) * (3u << (2u * i)); return r; }
// class of a float for v_cmp_class: 0 signaling NaN, 1 quiet NaN, 2 -inf, 3 -normal, 4 -denormal, 5 -0, 6 +0,
// 7 +denormal, 8 +normal, 9 +inf
uint xl_fclass(uint sign, uint e, uint m, uint emax, uint quiet) {
    if (e == emax) return m == 0u ? (sign != 0u ? 2u : 9u) : ((m & quiet) != 0u ? 1u : 0u);
    if (e == 0u) return m == 0u ? (sign != 0u ? 5u : 6u) : (sign != 0u ? 4u : 7u);
    return sign != 0u ? 3u : 8u;
}
uint xl_fclass16(uint h) { return xl_fclass((h >> 15) & 1u, (h >> 10) & 31u, h & 0x3ffu, 31u, 0x200u); }
uint xl_fclass32(uint f) { return xl_fclass(f >> 31, (f >> 23) & 255u, f & 0x7fffffu, 255u, 0x400000u); }
uint xl_alignbit(uint a, uint b, uint c) { c &= 31u; return c == 0u ? b : (b >> c) | (a << (32u - c)); }
// float -> UNORM16 (0..65535) / SNORM16 (-32767..32767, as 16 bits): clamped, scaled and rounded to nearest even
// from the exact product (not from the rounded float product: x * 65535 needs 40 bits)
uint xl_norm16(float f, bool sgn) {
    float c = sgn ? max(-1.0, min(1.0, f)) : saturate(f);
    if (!(c == c)) return 0u;
    uint u = asuint(c), neg = u >> 31, e = (u >> 23) & 0xffu;
    if (e == 0u) return 0u;
    uint64_t p = (uint64_t)((u & 0x7fffffu) | 0x800000u) * (sgn ? 32767u : 65535u);  // value * scale = p * 2^(e - 150)
    uint sh = 150u - e;
    uint64_t q = sh >= 63u ? 0 : p >> sh;
    if (sh >= 1u && sh < 63u) {
        uint64_t rem = p - (q << sh), half = (uint64_t)1 << (sh - 1u);
        if (rem > half || (rem == half && (q & 1) != 0)) q++;
    }
    uint r = (uint)q;
    return (neg != 0u ? (0u - r) : r) & 0xffffu;
}
// 16-bit interpolation: P0 + I (P1 - P0) + J (P2 - P0) from the three vertices' values (as the console's
// v_interp_p1ll_f16 / v_interp_p2_f16 with I, J the weights of vertices 1 and 2)
float xl_interp16(float p0, float p1, float p2, float3 b) { return mad(b.z, p2 - p0, mad(b.y, p1 - p0, p0)); }
// UNORM / SNORM integer -> float, correctly rounded: x / (2^n - 1) in binary is 0.xxxx... (the n bits of x
// repeated), so the mantissa is those bits from the first 1, rounded by the next (never a tie)
float xl_unorm_f(uint x, uint n) {
    uint mx = (1u << n) - 1u;
    if (x >= mx) return 1.0;
    if (x == 0u) return 0.0;
    uint reps = 64u / n, tail = 64u - n * reps;
    uint64_t p = 0;
    for (uint k = 0u; k < reps; k++) p |= (uint64_t)x << (n * k);
    if (tail != 0u) p = (p << tail) | (uint64_t)(x >> (n - tail));
    uint hi = (uint)(p >> 32), lz = hi != 0u ? 31u - firstbithigh(hi) : 63u - firstbithigh((uint)p);
    uint64_t v = p << lz;
    uint mant = (uint)(v >> 40) + (uint)((v >> 39) & 1u);
    return asfloat(((126u - lz) << 23) + mant - 0x800000u);  // mant * 2^-(lz + 24); mant = 2^24 carries into the exponent
}
float xl_snorm_f(uint x, uint n) {
    int c = (int)x;  // sign-extended already
    int mx = (int)((1u << (n - 1u)) - 1u);
    if (c <= -mx) return -1.0;
    float a = xl_unorm_f((uint)abs(c), n - 1u);
    return c < 0 ? -a : a;
}
// A word of the synthetic image descriptor of a view of width w, height h, m levels (lower.cpp desc_value): the view
// as a resource of its own, base level 0; all zero for a null view (GetDimensions gives 0)
uint xl_descword(uint k, uint w, uint h, uint m) {
    if (w == 0u) return 0u;
    uint w1 = w - 1u, h1 = h - 1u;
    if (k == 1u) return (w1 & 3u) << 30 | 1u << 20;  // width-1 low bits; a format so that the word is not 0
    if (k == 2u) return ((w1 >> 2) & 0x3fffu) | ((h1 & 0xffffu) << 14);
    if (k == 3u) return ((m - 1u) & 0xfu) << 16;  // BASE_LEVEL 0, LAST_LEVEL
    return 0u;
}
)";
        // the two f16 helpers: the long forms, or for short_f16 programs the shorter bodies of the same functions
        out += f16_helper_text(true, g.short_f16);
        out += R"(// v_cubeid/sc/tc/ma_f32 as the instruction set defines them: z is the major axis when |z| >= |x| and |z| >= |y|, else y
// when |y| >= |x|, else x (ties: z before y before x; a NaN compares false); a sign test is "< 0" (-0 counts as +)
uint xl_cubeaxis(float x, float y, float z) { return abs(z) >= abs(x) && abs(z) >= abs(y) ? 2u : abs(y) >= abs(x) ? 1u : 0u; }
float xl_cubeid(float x, float y, float z) {
    uint a = xl_cubeaxis(x, y, z);
    float v = a == 2u ? z : a == 1u ? y : x;
    return (float)(a * 2u + (v < 0.0 ? 1u : 0u));
}
float xl_cubesc(float x, float y, float z) {
    uint a = xl_cubeaxis(x, y, z);
    return a == 2u ? (z < 0.0 ? -x : x) : a == 1u ? x : (x < 0.0 ? z : -z);
}
float xl_cubetc(float x, float y, float z) {
    uint a = xl_cubeaxis(x, y, z);
    return a == 2u ? -y : a == 1u ? (y < 0.0 ? -z : z) : -y;
}
float xl_cubema(float x, float y, float z) {
    uint a = xl_cubeaxis(x, y, z);
    return 2.0 * (a == 2u ? z : a == 1u ? y : x);
}
// A cube image instruction takes (u, v, face) with u, v = 1.5 + sc / |2 major| in [1, 2] (the code projects the direction
// itself with v_cube*). The host takes a direction: the one with major axis m (1: a coordinate, 0: a gradient) on that
// face whose projection is s = 2u - 3, t = 2v - 3, i.e. the host's face coordinate (s / |m| + 1) / 2 is u - 1 exactly
// (2u - 3 is exact for u in [0.5, 4), the division by 1 is exact). The face is an integer 0..5 (v_cubeid's values).
float3 xl_cubevec(float s, float t, float m, uint f) {
    return f == 0u ? float3(m, -t, -s) : f == 1u ? float3(-m, -t, s) : f == 2u ? float3(s, m, t) :
           f == 3u ? float3(s, -m, -t) : f == 4u ? float3(s, -t, m) : float3(-s, -t, -m);
}
float3 xl_cubedir(float u, float v, float f) { return xl_cubevec(u * 2.0 - 3.0, v * 2.0 - 3.0, 1.0, (uint)f); }
)";
        out += f16_helper_text(false, g.short_f16);
        out += R"(// float -> half rounded toward zero (v_cvt_pkrtz_f16_f32); NaN stays a quiet NaN
uint xl_f16_rtz(float f) {
    uint u = asuint(f), s = (u >> 16) & 0x8000u, e = (u >> 23) & 0xffu, m = u & 0x7fffffu;
    if (e == 255u) return s | 0x7c00u | (m != 0u ? 0x200u | (m >> 13) : 0u);
    int ee = (int)e - 112;
    if (ee >= 31) return s | 0x7bffu;
    if (ee <= 0) return ee < -10 ? s : s | ((m | 0x800000u) >> (uint)(14 - ee));
    return s | ((uint)ee << 10) | (m >> 13);
}
)";
        if (uses_f16_transcendental) {
            out += R"(// f16 transcendentals (v_rcp/sqrt/rsq/log/exp_f16, fn 0..4): THE ONE DOCUMENTED APPROXIMATION of this translator
// (CONTRIBUTING.md, the user's decision of 2026-12-01; lower.cpp half_transcendental). Only the core value of a finite input
// that is not a special case is the host's: its f32 function of the exact input, rounded once to half, to nearest even.
// Exact around the core: the instruction set's special values, NaN inputs (the same NaN, quiet), denormals.
// Measured on the RTX 5080 for all 65,536 inputs of each function (xshader_f16test, src/shader/README.md 6): rcp, sqrt
// and rsq correctly rounded for every input, log2 and exp2 one half off for 2 inputs each.
// the non-negative half m (below 0x7c00) as an exact float (not f16tof32: its denormal handling is the driver's)
float xl_t_value(uint m) { return m < 0x400u ? (float)m * asfloat(0x33800000u) : asfloat((m << 13) + 0x38000000u); }
uint xl_f16_transcendental(uint h, uint fn) {
    uint s = h & 0x8000u, m = h & 0x7fffu;
    if (m > 0x7c00u) return h | 0x0200u;  // a NaN: the same NaN, quiet
    if (m == 0u) return fn == 0u || fn == 2u ? (s | 0x7c00u) : fn == 1u ? h : fn == 3u ? 0xfc00u : 0x3c00u;
    if (m == 0x7c00u) return fn == 0u ? s : fn == 4u ? (s != 0u ? 0u : 0x7c00u) : s != 0u ? 0xfe00u : fn == 2u ? 0u : 0x7c00u;
    if (s != 0u && fn != 0u && fn != 4u) return 0xfe00u;  // sqrt, rsq, log2 of a negative number
    precise float x = xl_t_value(m);
    if (fn == 4u) return xl_f16_rne(exp2(s != 0u ? -x : x));
    precise float y = fn == 0u ? 1.0 / x : fn == 1u ? sqrt(x) : fn == 2u ? rsqrt(x) : log2(x);
    return xl_f16_rne(y) | (fn == 0u ? s : 0u);  // the sign of rcp
}
)";
        }
        if (f.quad)
            out += R"(// the pixel quad as the wave (quad model): reads of another lane of the quad, "any lane"
uint xl_quad_read(uint v, uint l) { uint r0 = QuadReadLaneAt(v, 0), r1 = QuadReadLaneAt(v, 1), r2 = QuadReadLaneAt(v, 2), r3 = QuadReadLaneAt(v, 3); return l == 0u ? r0 : l == 1u ? r1 : l == 2u ? r2 : r3; }
bool xl_quad_bit(bool b, uint l) { return xl_quad_read(b ? 1u : 0u, l) != 0u; }
bool xl_quad_any(bool b) { uint v = b ? 1u : 0u; return (v | QuadReadAcrossX(v) | QuadReadAcrossY(v) | QuadReadAcrossDiagonal(v)) != 0u; }
uint xl_quad_first(uint v, bool e) {
    uint m = e ? 1u : 0u, e0 = QuadReadLaneAt(m, 0), e1 = QuadReadLaneAt(m, 1), e2 = QuadReadLaneAt(m, 2);
    return xl_quad_read(v, e0 != 0u ? 0u : e1 != 0u ? 1u : e2 != 0u ? 2u : (QuadReadLaneAt(m, 3) != 0u ? 3u : 0u));
}
)";
        if (f.light_sections) {
            // The membership check runs once before guest control flow. Accept only
            // two intact host quads in one aligned octet, one 4x4 tile and one primitive.
            // A single quad falls back to QuadRead intrinsics even on unusual host lane layouts.
            out += R"(
uint xl_partner(uint2 pos, uint4 key) {
    uint lane = WaveGetLaneIndex(), base = lane & ~7u;
    uint4 live = WaveActiveBallot(true);
    uint bits = (live[lane >> 5] >> (base & 31u)) & 255u;
    uint first = lane & ~3u, peer = bits == 255u ? lane ^ 4u : lane;
    uint q = (pos.x & 1u) | ((pos.y & 1u) << 1);
    bool aligned = QuadReadLaneAt(lane, 0) == first && (lane & 3u) == q;
    uint2 p = WaveReadLaneAt(pos, peer);
    uint4 k = WaveReadLaneAt(key, peer);
    bool ok = aligned && all((pos >> 2) == (p >> 2)) && any((pos >> 1) != (p >> 1)) && all(k == key);
    uint4 valid = WaveActiveBallot(ok);
    return (((valid[lane >> 5] >> (base & 31u)) & 255u) == 255u) ? peer : lane;
}
bool xl_pack_any(bool b, uint peer) {
    bool own = xl_quad_any(b);
    return own | WaveReadLaneAt(own, peer);
}
uint xl_pack_first(uint v, bool e, uint peer) {
    if (peer == WaveGetLaneIndex()) return xl_quad_first(v, e);
    uint4 mask = WaveActiveBallot(e);
    uint base = WaveGetLaneIndex() & ~7u;
    uint bits = (mask[base >> 5] >> (base & 31u)) & 255u;
    return WaveReadLaneAt(v, base + (bits ? firstbitlow(bits) : 0u));
}
uint xl_light_min(uint v, uint peer) {
    uint x = min(v, QuadReadAcrossX(v));
    x = min(x, QuadReadAcrossY(x));
    return min(x, WaveReadLaneAt(x, peer));
}
uint xl_light_max(uint v, uint peer) {
    uint x = max(v, QuadReadAcrossX(v));
    x = max(x, QuadReadAcrossY(x));
    return max(x, WaveReadLaneAt(x, peer));
}
uint xl_light_or(uint v, uint peer) {
    uint x = v | QuadReadAcrossX(v);
    x |= QuadReadAcrossY(x);
    return x | WaveReadLaneAt(x, peer);
}
)";
        }
        if (f.lds_dwords)
            out += sfmt(R"(// signed minimum and maximum on LDS: HLSL's InterlockedMin/Max take the type of the cell (unsigned here)
// (past the allocation: no effect, 0 returned, as every LDS atomic on the console)
uint xl_imin(uint idx, uint v) { if (idx >= %uu) return 0u; uint old = xl_lds[idx]; uint seen; for (uint k = 0u; k < 64u; k++) { uint want = (uint)min((int)old, (int)v); InterlockedCompareExchange(xl_lds[idx], old, want, seen); if (seen == old) break; old = seen; } return old; }
uint xl_imax(uint idx, uint v) { if (idx >= %uu) return 0u; uint old = xl_lds[idx]; uint seen; for (uint k = 0u; k < 64u; k++) { uint want = (uint)max((int)old, (int)v); InterlockedCompareExchange(xl_lds[idx], old, want, seen); if (seen == old) break; old = seen; } return old; }
)",
                        f.lds_dwords, f.lds_dwords);
        uint32_t waves = (total + W - 1) / W;
        if (f.lds_sub_bytes) {
            out += sfmt(R"(
bool xl_lds_sub_valid(uint address, uint bytes) {
    return (address & (bytes - 1u)) == 0u && address <= %uu && bytes <= %uu - address;
}
uint xl_lds_sub_load(uint address, uint bytes) {
    if (!xl_lds_sub_valid(address, bytes)) return 0u;
    return (xl_lds[address >> 2] >> ((address & 3u) * 8u)) & ((1u << (bytes * 8u)) - 1u);
}
void xl_lds_sub_store(uint address, uint bytes, uint value) {
    if (!xl_lds_sub_valid(address, bytes)) return;
    uint index = address >> 2;
    uint shift = (address & 3u) * 8u;
    uint mask = ((1u << (bytes * 8u)) - 1u) << shift;
    uint bits = (value << shift) & mask;
    uint old = xl_lds[index];
)", f.lds_sub_bytes, f.lds_sub_bytes);
            // A software wave executes its lanes serially. Separate waves can update distinct
            // bytes of one dword concurrently, so merging their writes needs a single atomic update.
            if (waves == 1 && !pl) out += "    xl_lds[index] = (old & ~mask) | bits;\n";
            else out += R"(    [loop] for (;;) {
        uint seen;
        InterlockedCompareExchange(xl_lds[index], old, (old & ~mask) | bits, seen);
        if (seen == old) break;
        old = seen;
    }
)";
            out += "}\n";
        }
        if (stage == HwStage::VS) {
            std::string instance;
            if (g.export_packing_id) {
                instance = "xl_iid";
                for (size_t k = 0; k < f.vertex_inputs.size(); ++k)
                    if (_stricmp(f.vertex_inputs[k].semantic.c_str(), "SV_InstanceID") == 0)
                        instance = sfmt("xl_in.e%zu", k);
            }
            out += "\nxl_vs_out main(xl_vs_in xl_in";
            if (instance == "xl_iid") out += ", uint xl_iid : SV_InstanceID";
            out += ")\n{\n    xl_vs_out xl_out = (xl_vs_out)0;\n";
            if (!instance.empty()) out += "    xl_out.xl_instance = " + instance + ";\n";
        } else if (stage == HwStage::PS) {
            if (f.early_depth) out += "\n[earlydepthstencil]";
            if (f.light_sections) out += "\n[WaveOpsIncludeHelperLanes]";
            out += "\nxl_ps_out main(xl_ps_in xl_in)\n{\n    xl_ps_out xl_out = (xl_ps_out)0;\n";
            if (f.light_sections) {
                std::string key = g.mesh_link ? "xl_in.xl_key" : "uint4(xl_in.xl_primitive, xl_in.xl_instance, 0, 0)";
                line(1, "uint xl_peer = xl_partner(uint2(" + pos_name() + ".xy), " + key + ");");
            }
        } else if (stage == HwStage::MS) {
            uint32_t n = f.threads[0];
            out += sfmt("\n[outputtopology(\"%s\")]\n[numthreads(%u, 1, 1)]\n", g.out_prim == 2 ? "triangle" : "line", n);
            out += sfmt("void main(uint3 xl_tid : SV_GroupThreadID, uint3 xl_gid : SV_GroupID, out vertices xl_ms_vert xl_v[%u], out indices %s xl_t[%u], "
                        "out primitives xl_ms_prim xl_p[%u])\n{\n", n, g.out_prim == 2 ? "uint3" : "uint2", n, n);
            // every lane's vertex and primitive are outputs; a primitive no lane exports within the counts stays culled
            out += sfmt("    SetMeshOutputCounts(%uu, %uu);\n    xl_t[xl_tid.x] = (%s)0; xl_p[xl_tid.x].cull = true;\n", n, n, g.out_prim == 2 ? "uint3" : "uint2");
            if (g.export_packing_id) line(1, "xl_p[xl_tid.x].key = uint4(xl_gid, xl_tid.x);");
        } else {
            if (form == 1) out += sfmt("\n[WaveSize(32)]\n[numthreads(%u, 1, 1)]\n", K * 32);
            else if (form == 2) out += sfmt("\n[numthreads(%u, 1, 1)]\n", K * W);
            else if (wave) out += sfmt("\n[numthreads(%u, 1, 1)]\n", waves);
            else out += sfmt("\n[numthreads(%u, %u, %u)]\n", f.threads[0], f.threads[1], f.threads[2]);
            out += "void main(uint3 xl_tid : SV_GroupThreadID, uint3 xl_gid : SV_GroupID)\n{\n";
        }
        std::string d;
        if (lds_spare()) line(1, sfmt("xl_lds[%uu] = 0u;  // what reads past the LDS allocation give (lds_spare)", f.lds_dwords));
        for (uint32_t k : used_d)
            line(1, k < 0x10000 ? sfmt("uint xl_d%u = 0u;  // index of the heap descriptor loaded into s%u", k, k)
                                : sfmt("uint xl_d%u = 0u;  // the previous index, kept for a copy at the reload at +0x%x", k, k - 0x10000));
        if (pl) {
            if (form == 1) {
                line(1, "uint xl_w = xl_tid.x >> 5, xl_l0 = xl_tid.x & 31u;  // the console wave = the host wave; its lanes l0 (and l0 + 32)");
                line(1, "bool xl_lead = xl_l0 == 0u;");
                if (R == 1) line(1, "uint l = xl_l0;");
            } else {
                line(1, sfmt("uint xl_w = xl_tid.x / %uu, xl_lane = xl_tid.x %% %uu, l = xl_lane;  // the console wave and lane", W, W));
                line(1, "bool xl_lead = xl_lane == 0u;");
            }
            for (uint32_t v : used_v) {
                if (R == 2) d += sfmt("%sv%u_0 = 0u, v%u_1 = 0u", d.empty() ? "" : ", ", v, v);
                else d += sfmt("%sv%u = 0u", d.empty() ? "" : ", ", v);
            }
        } else if (wave) {
            if (!shared_registers) register_rows(1, "");
        } else {
            for (uint32_t v : used_v) d += sfmt("%sv%u = 0u", d.empty() ? "" : ", ", v);
        }
        for (uint32_t s : used_s) d += sfmt("%s%s = 0u", d.empty() ? "" : ", ", sname(s).c_str());
        if (!d.empty()) line(1, "uint " + d + ";");
        d = "scc = false";
        if (!wave) {
            d += ", exec = true, vcc = false";
            for (uint32_t m : used_m)
                if (m != reg::vcc_lo && m != reg::exec_lo) d += sfmt(", m%u = false", m);
        }
        line(1, "bool " + d + ";");
        // entry values (README.md, "Entry ABI")
        if (pl) {
            // as the wave model's: lanes hold the group's threads in order, a last wave may be partly filled (ghost lanes)
            line(1, sfmt("uint xl_count = min(%uu - min(xl_w * %uu, %uu), %uu);  // lanes of this wave that hold a thread", total, W, total, W));
            line(1, "exec_lo = xl_count >= 32u ? 0xffffffffu : (1u << xl_count) - 1u;");
            if (W == 64) line(1, "exec_hi = xl_count > 32u ? (xl_count >= 64u ? 0xffffffffu : (1u << (xl_count - 32u)) - 1u) : 0u;");
            for (uint32_t h = 0; h < R; h++) {
                std::string lane = R == 2 ? (h ? "(xl_l0 + 32u)" : "xl_l0") : "l";
                std::string flat = sfmt("(xl_w * %uu + %s)", W, lane.c_str());
                for (uint32_t v : used_v) {
                    std::string init;
                    if ((int)v == f.tid_reg[0]) init = sfmt("%s %% %uu", flat.c_str(), f.threads[0]);
                    if ((int)v == f.tid_reg[1]) init = sfmt("(%s / %uu) %% %uu", flat.c_str(), f.threads[0], f.threads[1]);
                    if ((int)v == f.tid_reg[2]) init = sfmt("%s / %uu", flat.c_str(), f.threads[0] * f.threads[1]);
                    if (init.empty()) continue;
                    line(1, (R == 2 ? sfmt("v%u_%u = ", v, h) : sfmt("v%u = ", v)) + init + ";");
                }
            }
        } else if (wave) {
            // lanes hold the group's threads in order; a last wave may be partly filled
            line(1, sfmt("uint xl_count = min(%uu - min(xl_tid.x * %uu, %uu), %uu);  // lanes of this wave that hold a thread", total, W, total, W));
            if (W == 64) {
                line(1, "exec_lo = xl_count >= 32u ? 0xffffffffu : (1u << xl_count) - 1u;");
                line(1, "exec_hi = xl_count > 32u ? (xl_count >= 64u ? 0xffffffffu : (1u << (xl_count - 32u)) - 1u) : 0u;");
            } else {
                line(1, "exec_lo = xl_count >= 32u ? 0xffffffffu : (1u << xl_count) - 1u;");
            }
            line(1, sfmt("%sfor (uint l = 0u; l < %uu; l++) {", keep_lane_loops ? "[loop] " : "", W));
            line(2, sfmt("uint xl_flat = xl_tid.x * %uu + l;", W));
            for (uint32_t v : used_v) {
                std::string init = "0u";
                if ((int)v == f.tid_reg[0]) init = sfmt("xl_flat %% %uu", f.threads[0]);
                if ((int)v == f.tid_reg[1]) init = sfmt("(xl_flat / %uu) %% %uu", f.threads[0], f.threads[1]);
                if ((int)v == f.tid_reg[2]) init = sfmt("xl_flat / %uu", f.threads[0] * f.threads[1]);
                line(2, sfmt("v%u[l] = %s;", v, init.c_str()));
            }
            line(1, "}");
        } else {
            for (int k = 0; k < 3; k++)
                if (f.tid_reg[k] >= 0 && used_v.count(f.tid_reg[k])) line(1, sfmt("v%d = xl_tid.%c;", f.tid_reg[k], "xyz"[k]));
            if (uses_lane && f.light_sections) {
                // Recover the API quad index even when the host's lane numbering or coarse
                // pixel positions rule out pairing. Logical lanes 4..7 exist only for a pair.
                line(1, "uint l = WaveGetLaneIndex();");
                line(1, "uint xl_lane = uint(l == QuadReadLaneAt(l, 1)) + 2u * uint(l == QuadReadLaneAt(l, 2)) + 3u * uint(l == QuadReadLaneAt(l, 3));");
                line(1, "xl_lane |= xl_peer != l ? (l & 4u) : 0u;");
            } else if (uses_lane && f.quad)
                line(1, "uint xl_lane = ((uint)" + pos_name() + ".x & 1u) | (((uint)" + pos_name() + ".y & 1u) << 1);  // lane in the pixel quad");
            else if (uses_lane)
                line(1, sfmt("uint xl_lane = (xl_tid.x + xl_tid.y * %uu + xl_tid.z * %uu) %% %uu;", f.threads[0], f.threads[0] * f.threads[1], W));
            // quad model: EXEC starts with the pixels the triangle covers; helper lanes run but are not in it
            if (f.helper_exec) line(1, "exec = !IsHelperLane();");
            if (f.kills) line(1, "bool xl_live = false;  // valid mask at the last export");
        }
        for (int k = 0; k < 3; k++)
            if (f.gid_reg[k] >= 0 && used_s.count(f.gid_reg[k])) line(1, sfmt("s%d = xl_gid.%c;", f.gid_reg[k], "xyz"[k]));
        for (auto& rc : f.root_consts)
            // (a register only written, never read, has no constant declared for it: trim_root_constants)
            if (used_s.count(rc.sreg) && rc.dword < f.resources[rc.res].count) line(1, sfmt("s%u = %s%u;", rc.sreg, res_name(rc.res).c_str(), rc.dword));
        if (has_branches) line(1, "uint next = 0u;");
        if (pl && pl_sites && !single_wave_loops()) {
            // prologue (phase 0): the group word and the first accumulators are clear before generation 1 (11.2)
            line(1, "uint xl_g = 0u;  // barriers passed: equal in the whole group (11.4, Theorem U)");
            line(1, "if (xl_tid.x == 0u) { xl_xa[0] = 0u; xl_xa[1] = 0u; }");
            line(1, "XL_SYNC");
        }
        if (pl && !f.blocks.empty()) range_pl(1, 0, f.blocks.size() - 1, 0, nullptr);
        else if (!f.blocks.empty()) range(1, 0, f.blocks.size() - 1, 0, nullptr);
        if (stage == HwStage::PS && f.kills) line(1, "if (!xl_live) discard;");
        if (stage != HwStage::CS && stage != HwStage::MS) line(1, "return xl_out;");
        out += "}\n";
        return out;
    }

    // Blocks every thread passes exactly once: they post-dominate the entry and lie in no loop.
    void compute_uniform() {
        size_t n = f.blocks.size();
        std::vector<std::vector<bool>> pdom(n + 1, std::vector<bool>(n + 1, true));  // index n: the exit
        pdom[n].assign(n + 1, false);
        pdom[n][n] = true;
        auto succ = [&](size_t i, size_t out[2]) {
            const ir::Block& b = f.blocks[i];
            int k = 0;
            if (b.term == ir::TermK::End) out[k++] = n;
            if (b.term == ir::TermK::Jump || b.term == ir::TermK::Branch) out[k++] = index_of(b.target);
            if (b.term == ir::TermK::Fall || b.term == ir::TermK::Branch) out[k++] = i + 1 < n ? i + 1 : n;
            return k;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = n; i-- > 0;) {
                if (!f.blocks[i].reachable) continue;
                size_t s[2];
                int k = succ(i, s);
                std::vector<bool> v(n + 1, true);
                for (int q = 0; q < k; q++)
                    for (size_t j = 0; j <= n; j++) v[j] = v[j] && pdom[s[q] <= n ? s[q] : n][j];
                v[i] = true;
                if (v != pdom[i]) pdom[i] = v, changed = true;
            }
        }
        for (size_t i = 0; i < n; i++) {
            bool in_loop = false;
            for (auto& l : loops) in_loop |= i >= l.first && i <= l.last;
            uniform[i] = f.blocks[i].reachable && pdom[0][i] && !in_loop;
        }
    }
};

}  // namespace

std::string shader_profile(const ir::Function& f) {
    // shader model 6.6 for what needs it: helper-lane test and quad reads of the quad model, descriptor heaps
    if (f.light_sections) return "ps_6_7";
    bool sm66 = f.quad || f.runtime_samplers || (f.wave && f.form == 1);  // the paired form: [WaveSize(32)]
    // and 64-bit image atomics
    for (auto& r : f.resources) sm66 = sm66 || r.root_type == 5 || r.root_type == 6 || r.atomic == 2;
    const char* st = f.stage == (uint8_t)HwStage::VS ? "vs" : f.stage == (uint8_t)HwStage::PS ? "ps" : f.stage == (uint8_t)HwStage::MS ? "ms" : "cs";
    if (f.stage == (uint8_t)HwStage::MS) return std::string(st) + (sm66 ? "_6_6" : "_6_5");
    // GetAttributeAtVertex / SV_Barycentrics (16-bit interpolation): 6.1
    return std::string(st) + (sm66 ? "_6_6" : f.bary16 ? "_6_1" : "_6_0");
}

std::string emit_hlsl(const ir::Function& f, const Container& c, const Program& g, EmitInfo* info) {
    Hlsl h(f, c, g);
    std::string text = h.run();
    if (!h.refusal.empty()) {
        text.clear();   // callers refuse an empty text with info->error (translate.cpp)
        if (h.pl_error.empty()) h.pl_error = h.refusal;
    }
    if (info) {
        info->error = h.pl_error;
        info->sites = h.pl_sites, info->order_sites = h.pl_order_sites, info->ballots = h.pl_ballot_dwords, info->gloops = h.pl_gloops;
        info->barrier_loops = h.pl_barrier_loops;
    }
    return text;
}

// ---- restoring the order of LDS accesses (lane model, group no larger than a wave) ---------------------------------
bool restore_lds_order(ir::Function& f, std::string& why) {
    Program dummy;
    Container none;
    Hlsl h(f, none, dummy);
    h.find_loops();
    h.uniform.assign(f.blocks.size(), false);
    h.compute_uniform();
    enum : uint32_t { R = 1, Wr = 2, X = 4, A0 = 16 };  // read, write, atomic with result, atomics by kind from bit 4
    auto kind = [](const ir::Stmt& s) -> uint32_t {
        if (s.op == Opc::LdsLoad) return R;
        if (s.op == Opc::LdsStore) return Wr;
        if (s.op == Opc::LdsAtomic) return s.dst.none() && s.aux != (uint8_t)ir::Atomic::CmpXchg && s.aux != (uint8_t)ir::Atomic::Xchg ? A0 << s.aux : X;
        return 0;
    };
    // does an access of kind k depend on the order with what is pending
    auto conflicts = [](uint32_t pending, uint32_t k) {
        if (!pending) return false;
        if (k == R) return (pending & ~R) != 0;
        if (k >= A0) return (pending & ~k) != 0;  // the same commutative atomic may interleave freely
        return true;
    };
    struct Insert {
        size_t block, at;
    };
    std::vector<Insert> inserts;
    uint32_t pending = 0;
    long pending_block = -1, last_uniform = -1;
    for (size_t i = 0; i < f.blocks.size(); i++) {
        ir::Block& b = f.blocks[i];
        if (!b.reachable) continue;
        bool in_loop = false;
        for (auto& l : h.loops) in_loop |= i >= l.first && i <= l.last;
        for (size_t q = 0; q < b.stmts.size();) {
            // one instruction's statements
            size_t e = q;
            uint32_t k = 0;
            while (e < b.stmts.size() && b.stmts[e].code_offset == b.stmts[q].code_offset) k |= kind(b.stmts[e++]);
            if (b.stmts[q].op == Opc::Barrier) pending = 0;
            if (k) {
                if (in_loop) {
                    why = "LDS access inside a loop of a program that relies on the wave's implicit order";
                    return false;
                }
                if (conflicts(pending, k)) {
                    if (h.uniform[i]) {
                        inserts.push_back({i, q});
                    } else if (last_uniform >= 0 && pending_block <= last_uniform) {
                        inserts.push_back({(size_t)last_uniform, f.blocks[last_uniform].stmts.size()});
                    } else {
                        why = "two LDS accesses whose order matters with no point between them that every thread passes";
                        return false;
                    }
                    pending = 0;
                }
                pending |= k;
                pending_block = (long)i;
            }
            q = e;
        }
        if (h.uniform[i]) last_uniform = (long)i;
    }
    for (size_t k = inserts.size(); k-- > 0;) {
        ir::Stmt s;
        s.op = Opc::Barrier;
        s.code_offset = 0xffffffff;  // not a machine instruction: restored by the translator
        auto& v = f.blocks[inserts[k].block].stmts;
        v.insert(v.begin() + inserts[k].at, s);
    }
    return true;
}

const char* f16_helper_hlsl(bool fma, bool short_form) { return f16_helper_text(fma, short_form); }

}  // namespace xs
