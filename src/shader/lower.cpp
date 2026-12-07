// xshader: native program -> IR, in the lane model or the wave model (ir.h; README.md "Lanes and waves").
//
// Nothing is translated approximately: every scalar register carries a view (data, lane mask, descriptor,
// opaque pointer, unknown), the scalar condition code a "known" flag, and a read that the model does not
// explain refuses the program with the reason. Resources are identified by where their descriptor is loaded
// from (root parameter and offset in its table), never by tracing register values back through arithmetic.
//
// Different from the old layer (read for its list of hard problems only): there, lane masks were typed by an
// SSA pass and cross-lane sections were recovered by symbolic simulation of the wave. Here the wave model
// keeps masks as the machine's dwords and runs cross-lane instructions literally, so no idiom has to be
// recognised for correctness; the lane model is the fast path for programs that never look across lanes.
#include "lower.h"

#include <algorithm>
#include <bit>
#include <bitset>
#include <array>
#include <cmath>
#include <iterator>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>

#include "gfx10.h"
#include "xshader.h"

namespace xs {

bool per_lane_forms_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_PER_LANE");
        return !value || strcmp(value, "0") != 0;
    }();
    return enabled;
}

// `hybrid_step0 probe --adapter hw --pt n` on the RTX 5080 (driver 32.0.16.2114), 2026-12-02: every 1-D group of n = 32 k
// threads (k = 1 .. 32) forms host waves of the 32 consecutive SV_GroupIndex values 32 j .. 32 j + 31, WaveGetLaneIndex =
// SV_GroupIndex % 32, all 32 lanes active at entry, after a lane-divergent branch and in and after a wave-uniform loop
// with a data trip count (README.md 11.12, xl-scratch\claude-hybrid-impl\probe). Bit k - 1: n = 32 k confirmed.
// The adapter and driver of the probe are checked where a result is served (xshader_api.cpp refuse_unqualified_paired).
static constexpr uint32_t kPairedLayoutConfirmed = 0xffffffffu;
bool per_lane_gloops_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_PER_LANE_GLOOPS");
        return value && strcmp(value, "1") == 0;
    }();
    return enabled;
}

bool per_lane_break_loops() {
    static const bool enabled = [] {
        const char* value = getenv("XS_PER_LANE_BREAK_LOOPS");
        return value && strcmp(value, "1") == 0;
    }();
    return enabled;
}

bool paired_layout_confirmed(uint32_t threads) {
    return threads && threads % 32 == 0 && threads <= 1024 && (kPairedLayoutConfirmed >> (threads / 32 - 1) & 1);
}

bool light_packing_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_LIGHT_PACKING");
        return !value || strcmp(value, "0") != 0;
    }();
    return enabled;
}

bool pixel_depth_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_PIXEL_DEPTH");
        return !value || strcmp(value, "0") != 0;
    }();
    return enabled;
}

// The user's decision of 2026-12-01 (CONTRIBUTING.md, "The ONE documented exception"): f16 transcendentals take the host's
// functions (half_transcendental below).
bool f16_transcendentals_exact() {
    static const bool exact = [] {
        // XL_F16_TRANSCENDENTAL_EXACT=1 refuses v_rcp/sqrt/rsq/log/exp_f16 (the translator's one documented approximation) instead of translating them through the host's functions; unset or 0: translated (part of the stage cache key)
        const char* value = getenv("XL_F16_TRANSCENDENTAL_EXACT");
        return value && strcmp(value, "0") != 0;
    }();
    return exact;
}

// XS_IMAGES_WAVE=1: let a program that needs translator 54's forms (cube sampling, v_cube*, gather offsets, d16 on 3D
// images and 2D arrays) run in the wave model. Off by default: a program newly enabled in the wave model must have its
// GPU time per dispatch measured first (CONTRIBUTING.md, the wave-model performance gate), and these are not measured yet.
// Part of the stage cache key. The bench sets it (its wave-model runs are correctness proofs, not timings).
bool images_wave_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("XS_IMAGES_WAVE");
        return value && strcmp(value, "1") == 0;
    }();
    return enabled;
}
bool mixed_wave_enabled() {   // XS_MIXED_WAVE=1 (translator 104): wave-model programs with a resolved mixed texture
    static const bool on = [] {
        const char* value = getenv("XS_MIXED_WAVE");
        return value && value[0] == '1';
    }();
    return on;
}

bool refusal_offsets_enabled() {
    static const bool enabled = getenv("XS_WHERE") != nullptr;
    return enabled;
}

namespace {

using gfx10::Inst;
using gfx10::Op;
using gfx10::Operand;
using ir::Atomic;
using ir::Opc;
using ir::Val;
using ir::VK;
namespace reg = gfx10::reg;

struct Refuse {
    std::string what;
    bool needs_wave;
};
// A pass learned something that changes how an earlier instruction lowers (heap_kind): lower the program again.
struct Again {};

std::string sfmt(const char* f, ...) {
    char buf[512];
    va_list a;
    va_start(a, f);
    vsnprintf(buf, sizeof buf, f, a);
    va_end(a);
    return buf;
}

bool has(const char* s, const char* p) { return strstr(s, p) != nullptr; }
bool starts(const char* s, const char* p) { return !strncmp(s, p, strlen(p)); }

// RegView::res of the pointer to the table of spilled user data (s[0:1] of a compute program with more user data
// than user SGPRs).
constexpr int16_t kSpillTable = -2;
// Offline vertex stage (README.md, 2b): s[0:1] the table of vertex buffer descriptors (16 bytes per input slot), s2
// the base vertex, s3 the start instance, s[4:5] the return address of a separate fetch stage.
constexpr int16_t kVertexTable = -3, kBaseVertex = -4, kStartInstance = -5, kFetchReturn = -6;
// Offline mesh stage: s3, the merged wave information (bits 24..27: the wave's number in the group)
constexpr int16_t kWaveInfo = -7;
// ir::Resource::root_type of a vertex buffer slot: no host binding, its loads become input-assembler elements
constexpr uint8_t kVertexSlot = 0xfe;

// What a scalar register holds at a program point.
// DescBits: a value the code computed from descriptor words (a stride, a size): it only goes back into them.
enum class View : uint8_t { Undef, Data, MaskLo, MaskHi, Desc, Ptr, Conflict, DescBits, HeapAddress, PcLow, PcHigh, TgSize };
struct RegView {
    View v = View::Undef;
    int16_t res = -1;  // Desc: resource index. Ptr: the user-data dword the pointer arrived in. Undef: the user dword
                       // whose entry value it is (-1: its own register; -2: none, padding of a wider load)
    bool known = false;  // Data: the value is the constant `value` (immediate samplers are built from constants)
    uint32_t value = 0;
    int32_t idx = -1;  // Desc: the code offset of the load whose computed index (Val::d) selects the descriptor
    uint8_t word = 0xff, dwords = 0;  // Desc: which dword of a descriptor of `dwords` dwords (4 buffer, 8 image)
    uint32_t fmask = 0xffffffffu;     // DescBits: the bits that are exact in the host's synthetic descriptor (desc_fmask)
    // Data (lane model): a uniform lane mask, every bit of the register (pair, wave64) one wave-uniform boolean (the
    // code's s_cselect -1, 0 or a constant 0 / -1). Its number is the same in every lane, so it is exact as data;
    // its lane bit is that boolean, which the lowering also keeps in the mask variable m<r> (set_umask). Both
    // readings are therefore exact; any write of the register as data or as a mask ends it. 1: the register (the
    // low dword of a wave64 pair), 2: the high dword of a pair (valid only with 1 below it).
    uint8_t umask = 0;
    // (translator 52, unread_on_edge) the register arrived here over an edge after which the code provably never reads
    // it before writing it: at a join it takes the view of the other paths. Cleared by every write of the register.
    bool dc = false;
    // Ptr of a root descriptor (translator 132, note_root_far): which dword of the address it is (0 low, 1 high, 0xff not
    // known), and whether the code changed it (s_bitset1 / s_and / s_or / s_bfe on the pointer: no longer the address
    // word). Joins merge them to the weaker claim (join: as before 132, a pointer on both paths stays that pointer).
    uint8_t ptr_half = 0xff;
    bool ptr_edited = false;
    bool operator==(const RegView&) const = default;
};
// Lane model: scalar values the compiler parks in lanes of a vector register (SGPR spills: v_writelane / v_readlane with
// a constant lane, the register used for nothing else) are scalar registers of their own, at kSlot0 + slot.
constexpr int kSlot0 = 128, kSlots = 256, kRegs = kSlot0 + kSlots;
// A bounded low EXEC dword is not necessarily bounded in the upper 32 lanes. Retain
// both proofs independently across scalar copies, overlapping writes, spills and joins.
struct VacantBounds {
    std::bitset<kRegs> low, high;
    unsigned get(unsigned r) const { return unsigned(low[r]) | (unsigned(high[r]) << 1); }
    void set(unsigned r, unsigned bits) { low[r] = bits & 1; high[r] = bits & 2; }
    void intersect(const VacantBounds& other) { low &= other.low; high &= other.high; }
    bool operator==(const VacantBounds&) const = default;
};
// A comparison of two live SGPR values or literals. A write ends the identity
// of a register operand, even when the new value has the same register view.
struct ScalarComparison {
    Op op = Op::unknown;
    uint64_t a = 0, b = 0;
    bool operator==(const ScalarComparison&) const = default;
};
struct ScalarPredicate {
    ScalarComparison comparison;
    int8_t value = -1;
    bool operator==(const ScalarPredicate&) const = default;
};
struct ScalarAlternatives {
    uint8_t reg;
    RegView by_value[2];
    bool operator==(const ScalarAlternatives&) const = default;
};
struct State {
    RegView s[kRegs];
    VacantBounds vacant_zero;  // SGPR and scalar spill dwords clear outside occupied pixel quads
    bool scc_known = false;
    bool scc_unread = false;  // Incoming SCC is undemanded until the next SCC definition, like RegView::dc.
    int8_t scc_val = -1;  // SCC's value when the code computed it from constants (-1 unknown)
    ScalarComparison scc_comparison;
    ScalarPredicate predicate;
    ScalarComparison split_comparison;
    std::vector<ScalarAlternatives> split_views;
    bool reached = false;
    bool soft = false;  // reached only by "no lane active" edges so far (join: their views give way)
    bool wave_exec_zero = false;  // wave32: every arrival on this edge has EXEC == 0
    // MODE bits 0..3, the rounding modes (0..1 f32, 2..3 f16 and f64: 0 nearest even, 3 toward zero), as set at
    // entry by the float mode and changed by s_round_mode / s_setreg; 0xff: different on different paths
    uint8_t round = 0;
    // vector registers whose lanes hold scalar registers spilled into them since their last ordinary write (spill_move)
    uint64_t spill_dirty[4] = {};
    // README.md 10.1 (translator 21, lane and quad model): facts about the CONSOLE's lane masks and validity windows of
    // the host's values. Names (8 bits): a scalar register holding a lane mask or uniform mask (the low register of a
    // wave64 pair), VCC 106, EXEC 126, kZ the empty mask. sub: sorted pairs a << 8 | b, "every lane of a is a lane of
    // b" (must-facts: a join keeps what both sides have). win: sorted p << 16 | r << 8 | q, "in every lane of r that is
    // not in q (kNo: none), the host's value of p equals the console's"; p is a scalar register (a lane mask: its low
    // register; data: each dword) or kScc. A register with no entry is valid everywhere (Full).
    std::vector<uint16_t> sub;
    std::vector<uint32_t> win;
    // README.md 5.1b (translator 161, lane model of compute and mesh programs): the console wave's EXEC where the code
    // moved a constant into it (exec_known), scalar registers holding such a constant mask (low register, bits), the
    // vector registers whose lane-0 copy v<kLane0 + r> holds lane 0's value in every host thread of the wave
    // (lane0_valid), and those written under a constant mask of some lanes only (lane0_partial: their lanes disagree)
    bool exec_known = false;
    uint64_t exec_bits = 0;
    std::vector<std::pair<uint32_t, uint64_t>> mask_consts;
    uint64_t lane0_valid[4] = {}, lane0_partial[4] = {};
    bool scc_lane = false;  // SCC came from lane masks (in the lane model it is the lane's own, not the wave's)
    bool operator==(const State&) const = default;
};
constexpr uint8_t kZ = 0xff, kNo = 0xfe, kScc = 0xfd;
// State::win key of the LANE-BIT reading (m<r>) of a uniform mask r: its number may be exact everywhere while its lane bit
// is not (a uniform mask on one path, any number on another)
constexpr uint32_t kLb = 0x100;

bool kind_fixed(char k) { return k == 'c' || k == 'e' || k == 'E' || k == 'X' || k == 'm' || k == 'i'; }
// Kind letter (gfx10_opcodes.inc) of the i-th explicit operand.
char src_kind(const Inst& in, int i) {
    int n = 0;
    for (const char* k = gfx10::info(in.op).uses; *k; k++) {
        if (kind_fixed(*k)) continue;
        if (n++ == i) return *k;
    }
    return 'u';
}

struct Lower {
    const Program& g;
    const bool wave;
    const uint32_t W;
    bool guarded_validity = false;
    bool correlated_validity = false;
    bool isolated_validity = false;
    bool guard_loop_validity=false;
    unsigned guard_loop_proofs=0;
    std::vector<size_t> guard_loop_heads;
    bool dead_mask_pair_join=false;
    unsigned dead_mask_pair_joins=0;
    bool copied_exclusion = false;
    bool mask_permutation = false;
    bool pixel_mask_permutation=false;
    bool independent_orphan_neighbor=false;
    unsigned orphan_neighbor_sites=0, mask_perm_orphan_neighbors=0;
    bool accum_restore = false;
    bool interleaved_spill = false;
    bool extended_spill_gap=false, extended_permutation=false, extra_read_spill_gap=false;
    unsigned scalar_spill_gaps=0, extended_permutation_sites=0, exec_spill_gaps=0, read_spill_gaps=0;
    bool spill_logic_gap=false;
    unsigned logic_spill_gaps=0;
    unsigned interleaved_spills = 0;
    bool reverse_read_spill=false;
    unsigned reverse_spill_sites=0;
    int spill_extra_fact_write=-1;
    bool dead_vec_copy=false;
    bool masked_scalar_alu=false;
    unsigned masked_scalar_alu_sites=0, masked_data_join_sites=0;
    std::bitset<106> masked_scalar_inputs;
    bool mesh_guard_checked=false;
    size_t mesh_guard_overwrite=SIZE_MAX,mesh_guard_export=SIZE_MAX;
    bool dead_vec_windows=false;
    bool dead_vec_byte_overwrite=false;
    unsigned dead_vec_byte_sites=0;
    bool dead_vec_mixpair=false;
    unsigned dead_vec_mixpair_sites=0;
    unsigned dead_vec_window_sites=0;
    unsigned dead_vec_sites=0;
    unsigned dead_vec_proven=0;
    unsigned accum_restores = 0;
    uint32_t isolated_queries = 0, isolated_pruned = 0;
    uint32_t quad_taint_overwrites = 0;
    std::span<const uint32_t> split_points;
    size_t native_instructions = 0;
    ir::Function f;
    std::vector<Inst> insts;
    std::map<uint32_t, State> entry;  // state at block entry
    State st;
    ir::Block* cur = nullptr;
    const Inst* in = nullptr;
    size_t in_index = 0;
    Val guard;     // guard of the current instruction's lane statements
    Val dpp_val;   // DPP: the first operand, fetched from another lane
    std::vector<uint8_t> code;  // the program's code (pixel stage: with the export code for 32-bit targets put in)
    std::map<uint32_t, uint32_t> original_pc; // relocated s_getpc_b64 instructions
    std::set<uint32_t> split_branches;
    // pixel stage: vector register -> barycentrics it holds at entry (the I of an I,J pair), and what the first
    // half of an interpolation (v_interp_p1) left pending in a register
    std::map<uint32_t, ir::StageInKind> bary;
    struct HalfInterp {
        uint32_t attr_chan, bary_reg;
    };
    std::map<uint32_t, HalfInterp> half;
    // 16-bit interpolation: what v_interp_p1ll_f16 left in a register (f32: P0 + I * P10)
    struct Half16 {
        uint32_t attr, chan, hi, bary_reg;
    };
    std::map<uint32_t, Half16> half16;
    std::map<uint32_t, ir::StageInKind> row_kind;
    std::map<uint32_t, uint32_t> ps_sysval;
    const std::vector<SigElement>* c_isg = nullptr;  // the container's input signature (vertex id)
    const std::vector<SigElement>* c_osg = nullptr;  // and its output signature (clip/cull distance rows)
    int vertex_id_row = -1;  // pixel stage: entry vector register -> 0..3 position x..w, 4 front face
    // Offline vertex stage: vector registers that hold an index of the vertex fetch (README.md, 2b). They have no
    // host value: the loads they index become input-assembler elements, which the host indexes the same way.
    enum class VTag : uint8_t { None, VertexId, InstanceId, VertexIndex, InstF, InstScaled, InstDiv, InstanceIndex };
    struct VT {
        VTag t = VTag::None;
        uint32_t k = 0;  // InstScaled: the factor's bits; InstDiv, InstanceIndex: the step rate
    };
    std::map<uint32_t, VT> vtag;
    bool scc_val_set = false;  // the current instruction set State::scc_val itself
    // offline programs: heaps found by their use (code offset of the load -> 5 resource heap, 6 sampler heap);
    // kept across the lowering passes
    std::map<uint32_t, uint8_t> heap_kind;
    bool in_fetch = false;  // lowering the instructions of the fetch stage (called by s_swappc_b64)
    int vid_input = -1, iid_input = -1;  // offline vertex stage: v0 / v3 also read as SV_VertexID / SV_InstanceID

    // Graphics stages: a vector register read that no path has written holds an entry value of the stage
    // (vertex id, instance id, position, face...). Those are not modelled yet, so such a program is refused
    // instead of reading a zero.
    void check_entry_reads() {
        size_t n = f.blocks.size();
        typedef std::vector<bool> Set;
        std::vector<Set> out(n, Set(256, false));
        auto index_of = [&](uint32_t off) {
            for (size_t i = 0; i < n; i++)
                if (f.blocks[i].offset == off) return i;
            return n;
        };
        auto walk = [&](size_t i, Set cur, bool check) {
            for (auto& s : f.blocks[i].stmts) {
                if (check)
                    for (const Val* v : {&s.a, &s.b, &s.c, &s.d, &s.e, &s.f})
                        if (v->k == VK::V && v->n < 256 && !cur[v->n] && !(s.aux == 0x80 && s.op == Opc::And))
                            refuse(sfmt("v%u is read at +%#x before anything wrote it: an entry value of this stage that is not modelled yet", v->n,
                                        s.code_offset));
                if (s.dst.k == VK::V && s.dst.n < 256) cur[s.dst.n] = true;
            }
            return cur;
        };
        std::vector<Set> in(n, Set(256, false));
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = 0; i < n; i++) {
                if (!f.blocks[i].reachable) continue;
                Set o = walk(i, in[i], false);
                out[i] = o;
                size_t succ[2];
                int k = 0;
                const ir::Block& b = f.blocks[i];
                if (b.term == ir::TermK::Jump || b.term == ir::TermK::Branch) succ[k++] = index_of(b.target);
                if (b.term == ir::TermK::Fall || b.term == ir::TermK::Branch) succ[k++] = i + 1;
                for (int q = 0; q < k; q++) {
                    if (succ[q] >= n) continue;
                    for (int r = 0; r < 256; r++)
                        if (o[r] && !in[succ[q]][r]) in[succ[q]][r] = true, changed = true;
                }
            }
        }
        for (size_t i = 0; i < n; i++)
            if (f.blocks[i].reachable) walk(i, in[i], true);
    }

    bool allow_runtime_samplers = false;
    Lower(const Program& p, bool w) : g(p), wave(w), W(p.wave32 ? 32 : 64) {}

    // XS_WHERE=1: refusals name the instruction's code offset (for investigating; verdict classes stay without)
    std::string where() const {
        return refusal_offsets_enabled() && in ? sfmt(" [at +%#x]", in->offset) : std::string();
    }
    [[noreturn]] void refuse(const std::string& what) { throw Refuse{what + where(), false}; }
    // The lane model cannot express this; the wave model can.
    [[noreturn]] void cross_lane(const std::string& what) {
        throw Refuse{what + (wave ? "" : " (lane model)") + where(), !wave};
    }

    Val tmp() { return Val::t(f.ntemps++); }
    Val btmp() { return Val::b(f.nbtemps++); }
    Val exec() const { return Val::m(reg::exec_lo); }

    ir::Stmt& put(Opc op, Val dst, Val a, Val b, Val c, bool lane) {
        ir::Stmt s;
        s.op = op, s.dst = dst, s.a = a, s.b = b, s.c = c, s.lane = lane;
        s.code_offset = in ? in->offset : 0;
        cur->stmts.push_back(s);
        f.statements++;
        return cur->stmts.back();
    }
    // A statement of the wave as a whole (scalar registers, SCC).
    ir::Stmt& S(Opc op, Val dst, Val a = {}, Val b = {}, Val c = {}) { return put(op, dst, a, b, c, false); }
    // A statement every lane runs; writes to registers, masks and memory happen only under the guard.
    ir::Stmt& L(Opc op, Val dst, Val a = {}, Val b = {}, Val c = {}) {
        ir::Stmt& s = put(op, dst, a, b, c, true);
        if (dst.k != VK::T && dst.k != VK::B && dst.k != VK::Q) s.guard = guard;
        return s;
    }

    // ---- views ----
    void set_data(uint32_t r) {
        if (r >= 108) return;  // s0..s105 and VCC (106, 107): VCC can hold data too (vcc_data)
        // overwriting the high half of a mask pair ends the mask
        if (st.s[r].v == View::MaskHi && r > 0 && st.s[r - 1].v == View::MaskLo) st.s[r - 1] = {View::Conflict, -1};
        st.s[r] = {View::Data, -1};
    }
    // A heap descriptor is about to be loaded into d, whose index variable (keyed by the destination register) a copy
    // of the previous descriptor in other registers still names: the copy gets an index variable of its own, keyed by
    // this load (0x10000 + code offset), holding the previous index.
    void keep_heap_copies(const Operand& d) {
        int32_t fresh = 0x10000 + (int32_t)in->offset;
        bool copied = false;
        for (int r = 0; r < nregs; r++)
            if ((r < 108 || r >= kSlot0) && st.s[r].v == View::Desc && st.s[r].idx == (int32_t)d.enc && (r < (int)d.enc || r >= (int)d.enc + d.width)) st.s[r].idx = fresh, copied = true;
        if (copied) S(Opc::Copy, Val::d((uint32_t)fresh), Val::d(d.enc));
    }
    // A heap descriptor is about to be loaded into d. The registers of the previous descriptor loaded at d that this
    // load does not cover (an 8-dword image at s[12:19], now a sampler into s[12:15]) are left-overs, not copies:
    // their index variable is about to change, so they stop being a descriptor (any later use is refused). A copy in
    // other registers (a word at a register other than d + its word number: the ACO cook's raw rewrite copies word 0
    // and edits words 1..3 elsewhere) keeps the previous descriptor through an index variable of its own
    // (keep_heap_copies; proofs: tests/heapcopy, tests/mesh/heapreload).
    void heap_reload_check(const Operand& d) {
        for (int r = 0; r < 106; r++) {  // (a slot is never a left-over: it is a copy, kept by keep_heap_copies)
            const RegView& v = st.s[r];
            if (v.v != View::Desc || v.idx != (int32_t)d.enc || (r >= (int)d.enc && r < (int)d.enc + d.width)) continue;
            if (v.word != 0xff && r - (int)v.word == (int)d.enc) st.s[r] = {View::Conflict, -1};
        }
        keep_heap_copies(d);
    }
    void set_desc(uint32_t r, int res, uint32_t word, uint32_t dwords, int32_t idx = -1) {
        st.s[r] = {View::Desc, (int16_t)res, false, 0, idx};
        st.s[r].word = (uint8_t)word, st.s[r].dwords = (uint8_t)dwords;
    }
    // Descriptor words read as data (README.md, 2c). The host has no console descriptors; what the code computes from
    // one is a property of the view (the compiler reads fields only to implement view queries such as GetDimensions),
    // so the translation reads the words of a SYNTHETIC descriptor that describes the host's view as if it were a
    // resource of its own: width, levels from the view, base level 0, all words 0 for a null view. These bits are
    // exact; everything else in it is not, so a value is only used where every bit it depends on is exact.
    uint32_t desc_fmask(const RegView& v) const {
        if (v.v == View::DescBits) return v.fmask;
        if (v.v != View::Desc) return 0xffffffffu;
        if (v.dwords == 8) {
            // image: word1 [31:30] width-1 (low bits); word2 [13:0] width-1 (high bits), [29:14] height-1; word3 [15:12] BASE_LEVEL,
            // [19:16] LAST_LEVEL (proven by tests/mesh/dims)
            static const uint32_t m[8] = {0, 0xc0000000u, 0x3fffffffu, 0x000ff000u, 0, 0, 0, 0};
            return v.word < 8 ? m[v.word] : 0;
        }
        if (v.dwords == 4 && v.res >= 0 && (f.resources[v.res].cls == 0 || f.resources[v.res].cls == 1)) {
            // buffer view (shader-resource or unordered-access; not a constant buffer): word2 NUM_RECORDS whole (elements
            // of a structured or typed view, bytes of a raw one), word1 [29:16] STRIDE (structured views; check_desc_words
            // refuses it for the other kinds). Proven by tests/bufdims.
            if (v.word == 2) return 0xffffffffu;
            if (v.word == 1 && f.resources[v.res].stride > 1) return 0x3fff0000u;
        }
        return 0;
    }
    // A whole word is zero exactly when the console's is: word1 of an image (non-zero for every format; zero in the
    // null descriptor), used by the compiler's null test
    static bool desc_zero_exact(const RegView& v) { return v.v == View::Desc && v.dwords == 8 && v.word == 1; }
    bool fields_mode = false;  // descriptor_edit is lowering an instruction on descriptor words (use32 reads them)
    std::set<int> desc_as_data;  // resources whose descriptor words (or values computed from them) are read as data
    // The host value of the descriptor word in register r (a synthetic word, desc_fmask)
    Val desc_value(uint32_t r) {
        const RegView& v = st.s[r];
        // (bits with no exact bit may have no host value at all: descriptor_edit could not lower what made them)
        if (v.v == View::DescBits) {
            if (v.fmask == 0) refuse(sfmt("s%u read as data but it holds bits taken from a descriptor", r));
            return Val::s(r);
        }
        if (v.res < 0 || v.word == 0xff) refuse(sfmt("s%u read as data but it holds a descriptor word of unknown position", r));
        // synthetic words exist for images and buffer views (desc_fmask); a sampler's or constant buffer's have no host value
        if (v.dwords != 8 && !(v.dwords == 4 && v.res >= 0 && (f.resources[v.res].cls == 0 || f.resources[v.res].cls == 1)))
            refuse(sfmt("s%u read as data but it holds a word of a sampler or constant-buffer descriptor", r));
        Val t = tmp();
        auto& s = S(Opc::DescWord, t);
        s.res = v.res, s.imm = v.word, s.aux = v.dwords;
        if (v.idx >= 0) s.ri = Val::d((uint32_t)v.idx);
        return t;
    }
    // after def32: the register now holds a known constant
    void set_known(const Operand& d, uint32_t v) {
        if (d.enc > 107) return;  // (VCC too: the compiler parks constants there, e.g. immediate sampler words)
        st.s[d.enc].known = true, st.s[d.enc].value = v;
    }
    bool known_value(const Operand& o, uint32_t& v) const {
        if (o.is_const()) return v = o.const_bits(), true;
        if (o.enc <= 107 && st.s[o.enc].v == View::Data && st.s[o.enc].known) return v = st.s[o.enc].value, true;
        return false;
    }
    void set_mask(uint32_t r) {
        if (r >= 108) return;
        st.s[r] = {View::MaskLo, -1};
        if (W == 64) st.s[r + 1] = {View::MaskHi, -1};
    }
    // Lane model: VCC is tracked like an SGPR pair (views at 106, 107). Mask writes make it a lane mask (m106); the
    // compiler also parks numbers in it (loads into s[104:107], spills of other registers' values) and reads them
    // back as numbers (s106/s107). Each reading is allowed only where VCC holds that kind of thing. In a 32-lane
    // program vcc_hi is an ordinary register (a number, or a lane mask of its own in m107).
    bool vcc_mask_ok() const {
        // Undef: VCC not written since the entry (res -1); an undescribed entry value moved into it (res >= 0 or -2) is
        // a number, not a mask (translator 21: before, any Undef passed)
        const RegView& v = st.s[reg::vcc_lo];
        return v.v == View::MaskLo || (v.v == View::Undef && v.res == -1);
    }
    // A number the code computes into VCC (lane model): every source a register holding data, or a constant, and at
    // least one such register (constants alone, 0 and -1 above all, stay lane masks as before).
    bool reg_data(const Operand& o) const {
        bool r = o.enc <= 105 || o.enc == reg::vcc_lo || o.enc == reg::vcc_hi;
        if (!r) return false;
        const RegView& v = st.s[o.enc];
        return (v.v == View::Data && !v.umask) || (fields_mode && (v.v == View::Desc || v.v == View::DescBits));
    }
    bool vcc_number(const Operand& d, int nsrc) const {
        if (wave || (d.enc != reg::vcc_lo && d.enc != reg::vcc_hi)) return false;
        bool any = false;
        for (int i = 0; i < nsrc; i++) {
            if (in->src[i].is_const()) continue;
            if (!reg_data(in->src[i])) return false;
            any = true;
        }
        return any;
    }
    Val vcc_bit() {
        if (wave && (opaque_vcc(reg::vcc_lo) || (W == 64 && opaque_vcc(reg::vcc_hi))))
            refuse("VCC used as a lane mask while its descriptor bits are unknown");
        if (!wave && (partial_reg(st, reg::vcc_lo) || partial_reg(st, reg::vcc_hi))) {
            // Only an explicitly guarded vector select can observe a
            // partial VCC. Its result writes under current EXEC; any
            // scalar, branch, carry or other mask read still refuses.
            if (local_vcc_validity() && in->op == Op::v_cndmask_b32 && in->nsrc == 3 &&
                in->src[2].enc == reg::vcc_lo && st.s[reg::vcc_lo].v == View::MaskLo &&
                st.s[reg::vcc_hi].v == View::MaskHi && valid_in_exec(st, reg::vcc_lo) &&
                valid_in_exec(st, reg::vcc_hi)) return Val::m(reg::vcc_lo);
            refuse_partial("VCC");
        }
        // a constant the code moved into VCC (lane model, vcc_const): its lane bits, where those are known (compute, mesh)
        if (!wave && st.s[reg::vcc_lo].v == View::Data && st.s[reg::vcc_lo].known &&
            (W == 32 || (st.s[reg::vcc_hi].v == View::Data && st.s[reg::vcc_hi].known)))
            return const_lane_bit(st.s[reg::vcc_lo].value, W == 32 ? 0 : st.s[reg::vcc_hi].value);
        if (!wave && !vcc_mask_ok()) cross_lane(sfmt("vcc used as a lane mask but it holds %s", view_name(st.s[reg::vcc_lo].v)));
        return Val::m(reg::vcc_lo);
    }
    // a uniform lane mask (RegView::umask) in r (and r + 1 for 64 lanes)
    bool umask_at(uint32_t r) const {
        if (wave || r > 105 || (W == 64 && r > 104)) return false;
        return umask_in(st, r);
    }
    bool umask_in(const State& s, uint32_t r) const {
        if (wave || r > 105 || (W == 64 && r > 104)) return false;
        return s.s[r].v == View::Data && s.s[r].umask == 1 && (W == 32 || (s.s[r + 1].v == View::Data && s.s[r + 1].umask == 2));
    }
    // An operand whose every bit is the same wave-uniform boolean: the constants 0 and -1 (as the operand's width
    // reads them), a register holding one of them, a uniform mask.
    bool uniform_mask(const Operand& o, bool b64) const {
        if (o.is_const()) {
            uint32_t lo = o.const_bits(), hi = b64 ? ((o.enc >= reg::neg_first && o.enc <= reg::neg_last) ? 0xffffffffu : 0) : lo;
            return (lo == 0 && hi == 0) || (lo == 0xffffffffu && hi == 0xffffffffu);
        }
        if (o.enc > 105 || (b64 && o.enc > 104)) return false;
        if (umask_at(o.enc)) return true;
        const RegView &a = st.s[o.enc], &b = st.s[b64 ? o.enc + 1 : o.enc];
        return a.v == View::Data && a.known && b.v == View::Data && b.known && a.value == b.value && (a.value == 0 || a.value == 0xffffffffu);
    }
    // The register (pair) d now holds a uniform mask: its number has been written (def32), the lane bit is its low
    // dword != 0 (every bit is the same), kept in m<d> so that joins with real masks find it there.
    void set_umask(const Operand& d) {
        const bool independent_vcc = W == 32 && g.stage == HwStage::PS && d.enc == reg::vcc_hi;
        if (wave || (d.enc > 105 && !independent_vcc) || (W == 64 && d.enc > 104)) return;
        S(Opc::CmpNe, Val::m(d.enc), Val::s(d.enc), Val::imm(0));
        st.s[d.enc].umask = 1;
        if (W == 64) st.s[d.enc + 1].umask = 2;
    }
    // VCC holding words of a descriptor the code copied into s[104:107]: read and edit it as descriptor data.
    bool desc_in_vcc(uint32_t r) const {
        return (r == reg::vcc_lo || r == reg::vcc_hi) && (st.s[r].v == View::Desc || st.s[r].v == View::DescBits);
    }
    bool opaque_vcc(uint32_t r) const {
        return desc_in_vcc(r) || st.s[r].v == View::Conflict;
    }
    bool is_mask(const Operand& o) const {
        if (o.enc == reg::exec_lo) return true;
        if (o.enc == reg::vcc_lo) return wave || vcc_mask_ok();
        if (o.enc == reg::vcc_hi) return !wave && W == 32 && st.s[reg::vcc_hi].v == View::MaskLo;
        return o.enc <= 105 && st.s[o.enc].v == View::MaskLo;
    }
    const char* view_name(View v) const {
        switch (v) {
            case View::Undef: return "nothing known (an entry value the root layout does not describe)";
            case View::Ptr: return "a table, heap or buffer pointer";
            case View::HeapAddress: return "an opaque computed heap address";
            case View::PcLow: case View::PcHigh: return "an s_getpc_b64 program address";
            case View::Desc: return "a descriptor word";
            case View::Conflict: return "different things on different paths";
            case View::DescBits: return "bits taken from a descriptor";
            case View::MaskLo: case View::MaskHi: return "a lane mask";
            case View::TgSize: return "COMPUTE_PGM_RSRC2 threadgroup information with unmodelled bits";
            default: return "data";
        }
    }

    // ---- operands ----
    // A 32-bit value read. dword > 0 names the following register of a wide operand.
    Val use32(const Operand& o, int dword = 0) {
        Val v;
        if (o.is_vgpr()) v = Val::v(o.enc - 256 + dword);
        else if (o.is_const()) {
            uint32_t bits = o.const_bits();
            // the high dword of a 64-bit constant operand: sign extension of an inline integer
            if (dword) bits = (o.enc >= reg::neg_first && o.enc <= reg::neg_last) ? 0xffffffffu : 0;
            v = Val::imm(bits);
        } else if (o.enc <= 105 || desc_in_vcc(o.enc + dword)) {
            uint32_t r = o.enc + dword;
            View w = st.s[r].v;
            if (wave && (w == View::MaskLo || w == View::MaskHi)) w = View::Data;
            if (!wave && (w == View::MaskLo || w == View::MaskHi)) cross_lane(sfmt("s%u holds a lane mask and is read as a number", r));
            if (w == View::Desc || w == View::DescBits) {
                // a descriptor word as data: inside descriptor_edit (the result keeps track of its exact bits), or
                // where all its bits are exact, or in a test of the whole word against 0 where that is exact
                bool zero_test = (in->op == Op::s_cmp_eq_u32 || in->op == Op::s_cmp_eq_i32 || in->op == Op::s_cmp_lg_u32 || in->op == Op::s_cmp_lg_i32) &&
                                 in->nsrc == 2 && in->src[0].enc == o.enc && in->src[1].is_const() && in->src[1].const_bits() == 0 && desc_zero_exact(st.s[r]);
                // (the null test: proven by tests/mesh/nulltest, the title's forms patched into an own program by the cook)
                if (!fields_mode && desc_fmask(st.s[r]) != 0xffffffffu && !zero_test)
                    refuse(sfmt("s%u read as data but it holds %s", r, w == View::Desc ? "a descriptor word" : "bits taken from a descriptor"));
                if (!fields_mode && st.s[r].res >= 0) desc_as_data.insert(st.s[r].res);
                v = desc_value(r);
                v.neg = o.neg, v.abs = o.abs;
                return v;
            }
            if (w != View::Data) refuse(sfmt("s%u read as data but it holds %s", r, view_name(w)));
            v = Val::s(r);
        } else if (o.enc == reg::null) {
            v = Val::imm(0);
        } else if (o.enc == reg::vcc_lo || o.enc == reg::vcc_hi || o.enc == reg::exec_lo || o.enc == reg::exec_hi) {
            uint32_t r = o.enc + dword;
            if (wave && r <= reg::vcc_hi && opaque_vcc(r)) refuse("VCC read as a number with unknown descriptor bits");
            if (!wave && !((r == reg::vcc_lo || r == reg::vcc_hi) && st.s[r].v == View::Data))
                cross_lane(sfmt("%s read as a number", gfx10::operand_to_string(o).c_str()));
            v = Val::s(r);
        } else {
            if (o.enc == reg::m0 && !dword && g.stage == HwStage::MS) {
                v = Val::s(reg::m0);
            } else if (o.enc == reg::scc) {
                // src_scc: SCC as the number 0 or 1
                Val t = tmp();
                S(Opc::Select, t, Val::imm(1), Val::imm(0), use_scc());
                v = t;
            } else {
                refuse(sfmt("operand %s read as a 32-bit value", gfx10::operand_to_string(o).c_str()));
            }
        }
        v.neg = o.neg, v.abs = o.abs;
        return v;
    }
    // A 32-bit result. None for the null register (the caller's statement is then dropped by the back end).
    Val def32(const Operand& o, int dword = 0) {
        if (o.is_vgpr()) return Val::v(o.enc - 256 + dword);
        if (o.enc <= 105) {
            set_data(o.enc + dword);
            return Val::s(o.enc + dword);
        }
        if (o.enc == reg::null) return tmp();
        if (o.enc == reg::vcc_lo || o.enc == reg::vcc_hi) {
            set_data(o.enc + dword);  // VCC holds a number now (vcc_data)
            return Val::s(o.enc + dword);
        }
        if (o.enc == reg::exec_lo || o.enc == reg::exec_hi) {
            if (!wave) cross_lane(sfmt("%s written as a number", gfx10::operand_to_string(o).c_str()));
            return Val::s(o.enc + dword);
        }
        // mesh stage: M0 is a number (the output counts for s_sendmsg GS_ALLOC_REQ), whichever instruction makes it
        if (o.enc == reg::m0 && !dword && g.stage == HwStage::MS) return Val::s(reg::m0);
        refuse(sfmt("result written to %s", gfx10::operand_to_string(o).c_str()));
    }
    // The operand's abs/neg as bit operations on its sign bit (a value read as bits, not as a float).
    Val sign_mods(Val v) {
        bool ab = v.abs, ng = v.neg;
        v.abs = v.neg = false;
        if (ab) {
            Val t = tmp();
            L(Opc::And, t, v, Val::imm(0x7fffffffu));
            v = t;
        }
        if (ng) {
            Val t = tmp();
            L(Opc::Xor, t, v, Val::imm(0x80000000u));
            v = t;
        }
        return v;
    }
    // A W64 numeric pair contains the exact native mask bits even
    // when its separately tracked uniform-mask projection is partial.
    // In CS/MS the native lane number is known. Use the current scalar
    // dwords only if both are exact on every path, and emit unpredicated
    // scalar statements (a SALU OR reads inactive lanes too).
    bool numeric_or_mask(const State& state, const Operand& o) const {
        return mask_permutation && !wave && W==64 &&
            (g.stage==HwStage::CS || g.stage==HwStage::MS) &&
            in && in->op==Op::s_or_b64 && o.width==2 && o.enc<=104 &&
            state.s[o.enc].v==View::Data && state.s[o.enc+1].v==View::Data &&
            !state.s[o.enc].dc && !state.s[o.enc+1].dc &&
            !partial_reg(state,o.enc) && !partial_reg(state,o.enc+1) &&
            (!umask_in(state,o.enc) || partial_reg(state,kLb+o.enc));
    }
    Val exact_numeric_mask_bit(const Operand& o) {
        Val l=Val::lane(), hi=btmp(), word=tmp(), shift=tmp(), bit=tmp(), result=btmp();
        S(Opc::CmpGeU,hi,l,Val::imm(32));
        S(Opc::Select,word,Val::s(o.enc+1),Val::s(o.enc),hi);
        S(Opc::And,shift,l,Val::imm(31));
        S(Opc::LShr,bit,word,shift);
        Val low=tmp();
        S(Opc::And,low,bit,Val::imm(1));
        S(Opc::CmpNe,result,low,Val::imm(0));
        f.uses_lane=true;
        return result;
    }
    // A lane mask read as this lane's bit.
    Val mask_bit(const Operand& o) {
        if (o.enc == reg::exec_lo) return Val::m(o.enc);
        if (o.enc == reg::vcc_lo) return vcc_bit();
        if (o.enc == reg::vcc_hi && W == 32) {
            // Wave32 gives this independent mask one full SGPR, just like an ordinary scalar register.
            View view = st.s[reg::vcc_hi].v;
            if (view == View::MaskLo || (view == View::Data && (wave || st.s[reg::vcc_hi].umask == 1)))
                return Val::m(reg::vcc_hi);
            if (!wave && view == View::Data && st.s[reg::vcc_hi].known)
                return const_lane_bit(st.s[reg::vcc_hi].value, 0);
        }
        if (o.enc == reg::zero) return Val::bimm(false);
        if (o.enc == reg::neg_first) return Val::bimm(true);  // -1: every lane
        if (o.enc == reg::scc) return use_scc();               // src_scc as a mask: every lane or none
        if (o.enc <= 105) {
            if (wave) {
                for (uint32_t i = 0; i < W / 32; i++)
                    if (st.s[o.enc + i].v != View::Data && st.s[o.enc + i].v != View::MaskLo && st.s[o.enc + i].v != View::MaskHi)
                        refuse(sfmt("s%u used as a lane mask but it holds %s", o.enc + i, view_name(st.s[o.enc + i].v)));
                return Val::m(o.enc);
            }
            if (numeric_or_mask(st,o)) return exact_numeric_mask_bit(o);
            if (st.s[o.enc].v == View::MaskLo || umask_at(o.enc)) return Val::m(o.enc);
            // a constant the code put into the register pair
            if (!wave && st.s[o.enc].v == View::Data && st.s[o.enc].known && (W == 32 || (st.s[o.enc + 1].v == View::Data && st.s[o.enc + 1].known)))
                return const_lane_bit(st.s[o.enc].value, W == 32 ? 0 : st.s[o.enc + 1].value);
            // TODO (not proven, so refused): a number the code computed (s_bfm, shifts) used as a lane mask would be
            // lane_bit_of(Val::s(o.enc), Val::s(o.enc + 1)) in compute and mesh; no compiler of the SDK makes one
            // for our test programs yet
        }
        if (!wave && o.is_const()) {
            uint32_t lo = o.const_bits(), hi = (o.enc >= reg::neg_first && o.enc <= reg::neg_last) ? 0xffffffffu : 0;
            return const_lane_bit(lo, hi);
        }
        if (!wave) cross_lane(sfmt("%s used as a lane mask but it does not hold one", gfx10::operand_to_string(o).c_str()));
        refuse(sfmt("%s used as a lane mask", gfx10::operand_to_string(o).c_str()));
    }
    // ---- README.md 5.1b: constant EXEC masks and lane 0's values in the lane model (translator 161) ----
    // The title's mesh programs move the constant 1 into EXEC, let lane 0 compute a value (SV_GroupID.x from v5, or
    // counts from LDS) and broadcast it with v_readfirstlane once EXEC is -1 again. In the lane model the other lanes
    // took their own register (README.md 5.1: "v_readfirstlane is the identity"), which they never wrote: lane 0's
    // value is kept for each host thread in v<kLane0 + r> wherever it is computable from constants and lane-0 values.
    static constexpr uint32_t kLane0 = 1024;
    bool lane0_model() const { return !wave && !f.quad && (g.stage == HwStage::CS || g.stage == HwStage::MS); }
    uint64_t all_lanes() const { return W == 64 ? ~0ull : 0xffffffffull; }
    static bool reg_bit(const uint64_t* b, uint32_t r) { return r < 256 && (b[r >> 6] >> (r & 63) & 1); }
    static void reg_set(uint64_t* b, uint32_t r, bool v) {
        if (r >= 256) return;
        if (v) b[r >> 6] |= 1ull << (r & 63);
        else b[r >> 6] &= ~(1ull << (r & 63));
    }
    bool pending_scc_lane = false;
    bool mask_operand(const Operand& o) const {
        if (o.enc == reg::vcc_lo || o.enc == reg::vcc_hi || o.enc == reg::exec_lo || o.enc == reg::exec_hi) return true;
        if (o.enc > 105) return false;
        for (uint32_t p = 0; p < o.width && o.enc + p <= 105; p++)
            if (st.s[o.enc + p].v == View::MaskLo || st.s[o.enc + p].v == View::MaskHi || st.s[o.enc + p].umask) return true;
        return false;
    }
    // lane 0's value of an operand: a constant, or a vector register whose lane-0 copy is valid
    Val lane0_src(const Operand& o) const {
        if (o.neg || o.abs) return {};
        if (o.is_const()) return o.enc == reg::literal ? Val::imm(o.lit) : Val::imm(o.const_bits());
        if (o.is_vgpr() && reg_bit(st.lane0_valid, o.enc - 256)) return Val::v(kLane0 + o.enc - 256);
        return {};
    }
    // lane 0's result of the instruction (one vector register written), where it is computable; none otherwise
    Val lane0_value() {
        if (in->has_sdwa || in->has_dpp || in->has_dpp8 || in->clamp || in->omod || in->opsel || in->ndst != 1 ||
            in->dst[0].width != 1)
            return {};
        Opc op = Opc::Copy;
        bool rev = false;
        switch (in->op) {
            case Op::v_mov_b32: {
                Val a = lane0_src(in->src[0]);
                if (a.none()) return {};
                Val t = tmp();
                L(Opc::Copy, t, a);
                return t;
            }
            case Op::ds_read_b32: {
                if (in->gds || !g.lds_bytes) return {};
                Val a = lane0_src(in->src[0]);
                if (a.none()) return {};
                Val t = tmp();
                L(Opc::LdsLoad, t, a).imm = (uint32_t)in->imm & 0xffff;
                return t;
            }
            case Op::v_lshrrev_b32: op = Opc::LShr, rev = true; break;
            case Op::v_lshlrev_b32: op = Opc::Shl, rev = true; break;
            case Op::v_add_nc_u32: op = Opc::Add; break;
            case Op::v_and_b32: op = Opc::And; break;
            case Op::v_or_b32: op = Opc::Or; break;
            default: return {};
        }
        if (in->nsrc != 2) return {};
        Val a = lane0_src(in->src[0]), b = lane0_src(in->src[1]);
        if (a.none() || b.none()) return {};
        Val t = tmp();
        if (rev) L(op, t, b, a);  // v_<op>rev: src1 <op> src0
        else L(op, t, a, b);
        return t;
    }
    // before an instruction: the vector registers it writes (their lane-0 copies, and whether a constant mask of some
    // lanes wrote them)
    void lane0_pre() {
        if (!lane0_model()) return;
        pending_scc_lane = false;
        if (strchr(gfx10::info(in->op).defs, 'c')) {
            for (int d = 0; d < in->ndst; d++) pending_scc_lane = pending_scc_lane || mask_operand(in->dst[d]);
            for (int s = 0; s < in->nsrc; s++) pending_scc_lane = pending_scc_lane || mask_operand(in->src[s]);
            const char* u = gfx10::info(in->op).uses;
            pending_scc_lane = pending_scc_lane || writes_exec(*in) || strchr(u, 'e') || strchr(u, 'E') || strchr(u, 'X') ||
                               strchr(u, 'M');
        }
        const char* n = gfx10::name(in->op);
        const bool known = st.exec_known;
        const uint64_t e = st.exec_bits & all_lanes();
        if (starts(n, "v_movrel") || starts(n, "v_swap")) {  // registers chosen by M0, or a source written too
            for (int i = 0; i < 4; i++) st.lane0_valid[i] = 0;
            const bool some = known && e && e != all_lanes();
            if (in->op == Op::v_swap_b32 && in->dst[0].is_vgpr() && in->src[0].is_vgpr()) {
                // two named registers trade places: under EXEC -1 or an EXEC that is not a known constant their marks trade too
                const uint32_t a = in->dst[0].enc - 256, b = in->src[0].enc - 256;
                const bool pa = reg_bit(st.lane0_partial, a), pb = reg_bit(st.lane0_partial, b);
                if (known && !e) return;
                reg_set(st.lane0_partial, a, some || pb);
                reg_set(st.lane0_partial, b, some || pa);
                return;
            }
            // M0 picks the registers: a constant partial mask, or any marked register (M0 may pick it as the source),
            // may reach any of them
            bool any = false;
            for (int i = 0; i < 4; i++) any = any || st.lane0_partial[i];
            if (some || (any && (!known || e)))
                for (int i = 0; i < 4; i++) st.lane0_partial[i] = ~0ull;
            return;
        }
        // under an EXEC that is not a known constant (the lane model's own case: a lane reads what it wrote) and under
        // EXEC -1, a result differs between lanes by a constant mask only if a source does
        // a source that a constant mask wrote in some lanes makes the result differ the same way
        bool src_partial = false;
        for (int s = 0; s < in->nsrc; s++)
            if (in->src[s].is_vgpr())
                for (uint32_t p = 0; p < in->src[s].width; p++) src_partial = src_partial || reg_bit(st.lane0_partial, in->src[s].enc - 256 + p);
        Val value;
        bool computed = false;
        for (int d = 0; d < in->ndst; d++) {
            if (!in->dst[d].is_vgpr()) continue;
            for (uint32_t p = 0; p < in->dst[d].width; p++) {
                const uint32_t r = in->dst[d].enc - 256 + p;
                if (known && e && e != all_lanes()) reg_set(st.lane0_partial, r, true);
                else if (known && e) reg_set(st.lane0_partial, r, src_partial);
                else if (!known) reg_set(st.lane0_partial, r, src_partial);
                if (known && !(e & 1)) continue;  // lane 0 keeps its value
                if (known && !computed) value = lane0_value(), computed = true;
                if (!value.none()) {
                    auto& s = L(Opc::Copy, Val::v(kLane0 + r), value);
                    s.guard = Val{};  // every host thread keeps lane 0's value
                    reg_set(st.lane0_valid, r, true);
                } else {
                    reg_set(st.lane0_valid, r, false);
                }
            }
        }
    }
    // after an instruction: EXEC as a known constant, and copies of it in scalar registers
    void lane0_post() {
        if (!lane0_model()) return;
        if (strchr(gfx10::info(in->op).defs, 'c')) st.scc_lane = pending_scc_lane;
        const uint32_t pair = W == 64 ? 2 : 1;
        const Op mov = W == 64 ? Op::s_mov_b64 : Op::s_mov_b32;
        // a copy of a scalar pair that holds a known mask (the title saves s[8:9] in s[48:49] and restores it)
        bool copied = false;
        uint64_t copied_bits = 0;
        if (in->op == mov && in->src[0].is_sgpr())
            for (const auto& m : st.mask_consts)
                if (m.first == in->src[0].enc) copied = true, copied_bits = m.second;
        for (int d = 0; d < in->ndst; d++) {
            const Operand& o = in->dst[d];
            if (o.enc > 105) continue;
            std::erase_if(st.mask_consts, [&](const std::pair<uint32_t, uint64_t>& m) {
                return m.first < o.enc + o.width && o.enc < m.first + pair;
            });
        }
        if (!writes_exec(*in)) {
            if (in->op == mov && st.exec_known && in->src[0].enc == reg::exec_lo && in->dst[0].enc <= 106 - pair)
                st.mask_consts.push_back({in->dst[0].enc, st.exec_bits & all_lanes()});
            else if (copied && in->dst[0].enc <= 106 - pair)
                st.mask_consts.push_back({in->dst[0].enc, copied_bits});
            return;
        }
        st.exec_known = false, st.exec_bits = 0;
        if (in->op != mov || in->ndst != 1 || in->dst[0].enc != reg::exec_lo) return;
        const Operand& s = in->src[0];
        if (s.is_const() && s.enc != reg::literal) {
            const uint64_t lo = s.const_bits(), hi = (s.enc >= reg::neg_first && s.enc <= reg::neg_last) ? 0xffffffffull : 0;
            st.exec_known = true, st.exec_bits = (W == 64 ? (hi << 32 | lo) : lo) & all_lanes();
        } else if (s.is_sgpr()) {
            for (const auto& m : st.mask_consts)
                if (m.first == s.enc) st.exec_known = true, st.exec_bits = m.second;
        }
    }
    // This lane's bit of a constant lane mask: exact where the lane's number in its wave is known (compute and mesh:
    // the thread index modulo the wave size); a vertex or pixel program's lanes are not (README.md, 5.1).
    Val const_lane_bit(uint32_t lo, uint32_t hi) {
        if (lo == 0 && hi == 0) return Val::bimm(false);
        if (lo == 0xffffffffu && (W == 32 || hi == 0xffffffffu)) return Val::bimm(true);
        if (g.stage != HwStage::CS && g.stage != HwStage::MS) cross_lane("a constant other than 0 or -1 used as a lane mask");
        return lane_bit_of(Val::imm(lo), Val::imm(hi));
    }
    // This lane's bit of the 64-bit number hi:lo (compute and mesh only: see const_lane_bit).
    Val lane_bit_of(Val lo, Val hi) {
        Val l = Val::lane(), hi_half = btmp(), w = tmp(), sh = tmp(), b = tmp(), r = btmp();
        L(Opc::CmpGeU, hi_half, l, Val::imm(32));
        L(Opc::Select, w, hi, lo, hi_half);
        L(Opc::And, sh, l, Val::imm(31));
        L(Opc::LShr, b, w, sh);
        L(Opc::CmpNe, r, b, Val::imm(0));  // (any bit of the shifted word is not enough: test bit 0)
        Val one = tmp(), r2 = btmp();
        L(Opc::And, one, b, Val::imm(1));
        L(Opc::CmpNe, r2, one, Val::imm(0));
        f.uses_lane = true;
        return r2;
    }
    void invalidate_mask_high(const Operand& o) {
        // A b64 scalar write replaces both words even when the wave mask uses only the low word.
        // If we lowered just that word, the high word has no value a later scalar read can use.
        if (W == 32 && o.width == 2 && o.enc < reg::vcc_hi)
            st.s[o.enc + 1] = {View::Conflict, -1};
    }
    Val def_mask_bit(const Operand& o) {
        if (o.enc == reg::exec_lo) return Val::m(o.enc);
        invalidate_mask_high(o);
        if (o.enc == reg::vcc_lo) {
            if (wave) {
                set_data(reg::vcc_lo);
                if (W == 64) set_data(reg::vcc_hi);
            }
            else set_mask(reg::vcc_lo);
            return Val::m(o.enc);
        }
        bool vcc_hi32 = o.enc == reg::vcc_hi && W == 32;  // an ordinary register in a 32-lane program
        if (o.enc > 105 && !vcc_hi32) refuse("mask written to a special register");
        if (wave) {
            for (uint32_t i = 0; i < W / 32; i++) set_data(o.enc + i);
        } else {
            set_mask(o.enc);
        }
        return Val::m(o.enc);
    }

    // ---- resources ----
    const UsedResource* used_at(uint32_t user_dword, uint32_t table_dwords) const {
        for (auto& u : g.used)
            if (u.root_type == 3 && u.user_dword == user_dword && u.table_offset_dwords == table_dwords) return &u;
        return nullptr;
    }
    int resource(uint8_t cls, uint8_t root_param, uint8_t root_type, uint32_t table_index) {
        for (size_t i = 0; i < f.resources.size(); i++) {
            auto& r = f.resources[i];
            if (r.cls == cls && r.root_param == root_param && r.table_index == table_index && r.root_type == root_type) return (int)i;
        }
        ir::Resource r;
        r.cls = cls, r.root_param = root_param, r.root_type = root_type, r.table_index = table_index;
        f.resources.push_back(r);
        return (int)f.resources.size() - 1;
    }
    static uint8_t cls_of_used(uint8_t t) { return t == 0 ? 0 : t == 3 ? 1 : t == 2 ? 2 : 3; }
    // The descriptor index value of a descriptor operand loaded from a heap (none for tables and roots).
    Val desc_index(const Operand& o) const {
        if (o.enc <= 105 && st.s[o.enc].v == View::Desc && st.s[o.enc].idx >= 0) return Val::d((uint32_t)st.s[o.enc].idx);
        return Val{};
    }

    // Root views past their run (translator 132, README.md "Root views past their run (132)"): what this access site
    // proves of the four descriptor words around a root SRV's address, s[r..r+3]. The routed form (xl_rf<i>) reads 4 GiB
    // from the address, so it needs exactly the view the console then has: words 0 and 1 the address's two halves as the
    // root argument gave them (no stride, swizzle or other bits ORed in), word 2 NUM_RECORDS -1, word 3 a raw view
    // (TYPE 0, OOB_SELECT 3 = raw bounds, ADD_TID_ENABLE 0, a FORMAT that is not INVALID: RDNA2 ISA 8.1.5, 8.1.8). The
    // first site that does not prove them leaves its reason (sticky); translate.cpp root_far_route decides the rest.
    void note_root_far(int res, uint32_t r) {
        auto& x = f.resources[res];
        if (x.root_far) return;
        if (r + 3 > 105) {
            x.root_far = RootFarControls;
            return;
        }
        const RegView &w0 = st.s[r], &w1 = st.s[r + 1];
        if (w0.ptr_edited || w1.ptr_edited || w0.ptr_half != 0 || w1.v != View::Ptr || w1.res != w0.res || w1.ptr_half != 1) {
            x.root_far = RootFarAddress;
            return;
        }
        uint32_t records = 0, controls = 0;
        if (!known_value(Operand{(uint16_t)(r + 2)}, records) || records != 0xffffffffu) {
            x.root_far = RootFarNumRecords;
            return;
        }
        if (!known_value(Operand{(uint16_t)(r + 3)}, controls) || (controls >> 30) != 0 || (controls >> 28 & 3) != 3 ||
            (controls >> 23 & 1) || (controls >> 12 & 0x7f) == 0)
            x.root_far = RootFarControls;
    }

    // The descriptor a memory instruction names with its resource operand.
    int desc_of(const Operand& o, bool as_sampler = false) {
        if (o.enc > 105) refuse("resource operand is not a scalar register range");
        const RegView r = st.s[o.enc];
        if (r.v == View::Ptr && r.res >= 0) {
            // A buffer descriptor built around a root descriptor's address (dword 0 = address low, dword 1 =
            // address high with descriptor bits ORed in): the root layout says which parameter that is.
            for (auto& rl : g.root_layout)
                if (rl.root_type == 1 && rl.user_dword == (uint32_t)r.res) {
                    uint8_t cls = 2;
                    uint32_t stride = 0;
                    for (auto& u : g.used)
                        if (u.root_type == 1 && u.root_slot == rl.root_slot) cls = cls_of_used(u.resource_type), stride = u.stride;
                    int i = resource(cls, rl.root_slot, 1, 0);
                    if (!f.resources[i].kind) f.resources[i].kind = cls == 2 ? 13 : stride > 1 ? 12 : 11;
                    f.resources[i].stride = stride;
                    if (cls == 0) note_root_far(i, o.enc);
                    return i;
                }
            refuse("descriptor built around a pointer that is not a root descriptor");
        }
        if (r.v != View::Desc || r.res < 0) {
            if (r.v == View::Data) {
                if (in->fmt == gfx10::Fmt::MIMG && !as_sampler) {
                    if (getenv("XS_DESC")) fprintf(stderr, "computed image operand at +%#x, s%u\n", in->offset, o.enc);
                    refuse("computed image descriptor without a proven image view");
                }
                refuse("descriptor built by the code itself (immediate sampler or computed address)");
            }
            refuse(sfmt("resource operand s%u holds %s, not a loaded descriptor", o.enc, view_name(r.v)));
        }
        // words 1..3: the load's own, or values the code computed from that descriptor's words (descriptor_edit:
        // the ACO cooker's raw view of a structured buffer, built in other registers)
        for (int i = 1; i < 4; i++) {
            const RegView& w = st.s[o.enc + i];
            bool same = w.v == r.v && w.res == r.res && w.idx == r.idx && (r.word == 0xff || w.word == r.word + i);
            if (!same && !(w.v == View::DescBits && w.res == r.res)) {
                if (getenv("XS_DESC")) fprintf(stderr, "desc_of s%u: word %d view %d res %d (operand res %d)\n", o.enc, i, (int)w.v, w.res, r.res);
                refuse("descriptor operand whose words do not all come from one load");
            }
        }
        // An offline program's 8-dword load from a heap no record names is taken as an image (unnamed path of the
        // loads). Used as a sampler from its words 0..3 or 4..7, it is two neighbouring samplers of the sampler heap that
        // the compiler loaded with one instruction (the title: s_load_dwordx8 at +0x420 = samplers 66 and 67): the
        // load is lowered again as such (heap_kind 7). An image use of the same load is then refused (decide_heap).
        if (as_sampler && r.dwords == 8 && (r.word == 0 || r.word == 4)) {
            auto& x = f.resources[r.res];
            if (x.root_type == 5 && x.heap_shift == 5 && !x.kind && !heap_kind.count(x.load_offset)) {
                heap_kind[x.load_offset] = 7;
                throw Again{};
            }
        }
        decide_heap(r.res, as_sampler);
        return r.res;
    }

    // A heap whose kind its load left open: its first use decides (and the next pass loads it as such).
    void decide_heap(int res, bool sampler) {
        auto& r = f.resources[res];
        if (r.root_type == 0xfd) {
            r.root_type = sampler ? 6 : 5, r.cls = sampler ? 3 : 0, r.heap_shift = sampler ? 4 : 5;
            if (sampler) r.kind = 14;
            heap_kind[r.load_offset] = r.root_type;
        } else if (r.heap_shift && (r.root_type == 6) != sampler) {
            refuse("a descriptor from a heap used both as a sampler and as a resource");
        }
    }

    // Decides, once per typed resource, whether the code treats its channels as floats or integers: the
    // container does not say (README.md, "Typed resources"). Evidence: the kind of the first instruction
    // that reads a loaded value, or that produced a stored one.
    void note_channel_type(int res, int evidence /* -1 none, 0 integer, 1 float */) {
        if (evidence < 0) return;
        auto& r = f.resources[res];
        if (r.mixed) return;
        if (r.is_float >= 0 && r.is_float != (int8_t)evidence) {
            // A typed BUFFER used both ways (the title's vertex programs: Buffer<uint4> read as indices and, through
            // asfloat, as positions): declared uint, so a load gives the view's integers and every float use reads
            // their bits, as on the console with an integer-format view. Exact for integer views (tests/mixedbuf);
            // the device module checks the format (Binding::typed_proof, the class check). A texture (translator 107): a
            // full-width load or store carries the register's bits whatever the code does with them, so channel-class twins
            // (translate.cpp channel_classes) make it exact; a fixed offline Texture2D whose every access is d32 X keeps
            // translator 100's proof instead (an exact R32_UINT view, check_exact_uint_textures); otherwise
            // translate_program refuses it by this name (mixed_texture_refusal: sampled, d16 where the IR shaped the results,
            // atomics, out of bits).
            if (r.d16_store_components) refuse("d16 typed buffer store with conflicting channel types");
            r.is_float = 0, r.mixed = true;
            return;
        }
        r.is_float = (int8_t)evidence;
    }
    // An instruction that treats its operands as bits whatever they hold: logic, and integer compares that are bit
    // tests (equality, the sign against 0). The title's vertex programs test loaded floats so (v_cmp_gt_i32 0, x;
    // v_cmp_eq_i32 -1, x) before their float arithmetic; such a use says nothing about the channel type.
    static bool bit_use(const Inst& i) {
        switch (i.op) {
            case Op::v_and_b32: case Op::v_or_b32: case Op::v_xor_b32: case Op::v_not_b32: case Op::v_bfi_b32: return true;
            default: break;
        }
        const char* n = gfx10::name(i.op);
        if (!starts(n, "v_cmp_") && !starts(n, "v_cmpx_")) return false;
        const char* c = n + (starts(n, "v_cmpx_") ? 7 : 6);
        bool i32 = has(n, "_i32") || has(n, "_u32");
        if (!i32) return false;
        if (starts(c, "eq_") || starts(c, "ne_") || starts(c, "lg_")) return true;
        if (!has(n, "_i32") || i.nsrc < 2) return false;
        // the signed relations with the constant 0: a test of the sign bit
        return (starts(c, "lt_") || starts(c, "gt_") || starts(c, "le_") || starts(c, "ge_")) && (i.src[0].enc == reg::zero || i.src[1].enc == reg::zero);
    }
    // How the code uses registers [vreg, vreg + n) loaded here: the first arithmetic instruction that reads one
    // of them before it is overwritten or the block ends (bit tests skipped: bit_use).
    // `lane_reads_move`: v_readfirstlane / v_readlane count as moves (2D image loads of compute programs, translator 60).
    int loaded_value_type(uint32_t vreg, uint32_t n, bool lane_reads_move = false) const {
        uint32_t alive = n >= 32 ? 0xffffffffu : (1u << n) - 1;
        for (size_t k = in_index + 1; k < insts.size() && alive; k++) {
            const Inst& i = insts[k];
            if (i.is_branch() || i.op == Op::s_endpgm) break;
            // v_readfirstlane / v_readlane copy the bits into a scalar register: no evidence either (translator 60;
            // the world's lighting program 47ab95d0 reads one texel so, and was declared uint for it). Only where the
            // channel class follows the bound view (translate.cpp channel_classes): elsewhere the old rule stays.
            const bool lane_move = lane_reads_move && (i.op == Op::v_readfirstlane_b32 || i.op == Op::v_readlane_b32);
            bool arith = (i.fmt == gfx10::Fmt::VOP1 || i.fmt == gfx10::Fmt::VOP2 || i.fmt == gfx10::Fmt::VOP3 || i.fmt == gfx10::Fmt::VOPC) &&
                         i.op != Op::v_mov_b32 && i.op != Op::v_cndmask_b32 && !lane_move && !bit_use(i);
            for (int q = 0; q < i.nsrc && arith; q++) {
                uint32_t r = i.src[q].enc - 256u;
                if (i.src[q].is_vgpr() && r >= vreg && r < vreg + n && (alive >> (r - vreg) & 1)) return src_kind(i, q) == 'f';
            }
            // the accumulating forms read their destination too, as a float
            if (i.op == Op::v_fmac_f32 || i.op == Op::v_mac_f32 || i.op == Op::v_fmac_legacy_f32 || i.op == Op::v_fmac_f16 || i.op == Op::v_dot2c_f32_f16) {
                uint32_t r = i.dst[0].enc - 256u;
                if (i.dst[0].is_vgpr() && r >= vreg && r < vreg + n && (alive >> (r - vreg) & 1)) return 1;
            }
            for (int q = 0; q < i.ndst; q++)
                for (uint32_t w = 0; w < i.dst[q].width; w++) {
                    uint32_t r = i.dst[q].enc - 256u + w;
                    if (i.dst[q].is_vgpr() && r >= vreg && r < vreg + n) alive &= ~(1u << (r - vreg));
                }
        }
        return -1;
    }
    // d16 image loads (translator 54, 3D images and 2D arrays): registers of packed halves. 32-bit integer
    // instructions on them (shifts, logic, v_perm, SDWA word selects, v_pack_b32_f16) move bits and say nothing about
    // the view's channel type (the ACO cook unpacks half-float texels with v_lshlrev_b32 / v_xor_b32 WORD_0: taken as
    // integer evidence, the R16_FLOAT view was declared uint; tests/imgd16v); only 16-bit arithmetic does: a half-float
    // operand (kind h, not a pack) says float, a 16-bit integer one (v_*_u16 / _i16 arithmetic) says integer.
    int d16_loaded_type(uint32_t vreg, uint32_t n) const {
        uint32_t alive = n >= 32 ? 0xffffffffu : (1u << n) - 1;
        for (size_t k = in_index + 1; k < insts.size() && alive; k++) {
            const Inst& i = insts[k];
            if (i.is_branch() || i.op == Op::s_endpgm) break;
            const bool valu = i.fmt == gfx10::Fmt::VOP1 || i.fmt == gfx10::Fmt::VOP2 || i.fmt == gfx10::Fmt::VOP3 ||
                              i.fmt == gfx10::Fmt::VOP3P || i.fmt == gfx10::Fmt::VOPC;
            const char* name = gfx10::name(i.op);
            const bool moves = i.op == Op::v_mov_b32 || i.op == Op::v_cndmask_b32 || i.op == Op::v_pack_b32_f16 || bit_use(i) ||
                               has(name, "_b16") || has(name, "_b32");
            for (int q = 0; q < i.nsrc && valu && !moves; q++) {
                uint32_t r = i.src[q].enc - 256u;
                if (!i.src[q].is_vgpr() || r < vreg || r >= vreg + n || !(alive >> (r - vreg) & 1)) continue;
                const char kind = src_kind(i, q);
                if (kind == 'h') return 1;
                if (kind == 'w' && (has(name, "_u16") || has(name, "_i16"))) return 0;
            }
            for (int q = 0; q < i.ndst; q++)
                for (uint32_t w = 0; w < i.dst[q].width; w++) {
                    uint32_t r = i.dst[q].enc - 256u + w;
                    if (i.dst[q].is_vgpr() && r >= vreg && r < vreg + n) alive &= ~(1u << (r - vreg));
                }
        }
        return -1;
    }
    // What produced the register stored here: the nearest definition on EVERY path into the store (translator 66; before,
    // only the store's own block was looked at, so a value merged from two paths had no evidence: the HDR producer
    // e7c9a221c8ed1615 stores `v_mul_f32` on one path and `v_mov_b32 0` on the other into its R8_UNORM UAV, root 1
    // entry 18). Copies are followed (v_mov_b32, v_lshrrev_b64 by 0, both inputs of v_cndmask_b32); a constant says
    // nothing (its bits are the same value either way); any other VALU definition gives its result type. All paths with
    // evidence must agree and at least one must have it. A path that reaches a definition that is not a VALU result
    // (a load, a scalar operand of v_cndmask), a second destination, the program's start (an entry value), or code
    // whose successors are not known (s_setpc / s_swappc anywhere: the old block-local rule) leaves the type open (-1).
    //
    // Path evidence is WEAK: the store's own block decides first (stored_value_type_local, the rule before, applied at
    // once); only when it has none is the path evidence kept per resource (weak_store_type) and applied after the whole
    // program is lowered, to a resource that has no channel type by then (no load, d16 access or local store evidence)
    // and only when all its weak stores agree. So no program translated before changes unless a resource had no
    // evidence at all (the cold recount against translator 61 found five programs refused when path evidence was
    // applied at once: d16 stores had made the view float and a merged 32-bit store said integer).
    std::map<int, int> weak_store_type;   // resource -> 0 integer, 1 float, -2 the paths of its stores disagree
    void note_store_type(int res, uint32_t vreg) {
        // Keep the existing channel checks on previously translated programs. In particular,
        // changing the two volume stores in c687 to float removes their dispatch-time refusal.
        const bool hdr_store = (f.compute_wave_number || f.compute_group_base) && !wave && f.resources[res].kind == 2;
        const int local = stored_value_type_local(vreg, hdr_store);
        if (local >= 0) {
            note_channel_type(res, local);
            return;
        }
        // XS_STORE_TYPE_LOCAL=1: the rule before translator 66 (the store's own block only): the control of
        // shader_test's merged-store fixture (read at each call, so that the test can switch it)
        if (!hdr_store) return;
        if (const char* old = getenv("XS_STORE_TYPE_LOCAL"); old && old[0] == '1') return;
        const int paths = stored_value_paths(vreg);
        auto [it, fresh] = weak_store_type.emplace(res, paths);
        if (!fresh && it->second != paths) it->second = -2;
    }
    void apply_weak_store_types() {
        for (auto [res, evidence] : weak_store_type) {
            auto& r = f.resources[res];
            if (evidence >= 0 && r.is_float < 0 && !r.mixed && !r.d16_uint_view) r.is_float = (int8_t)evidence;
        }
    }
    int stored_value_paths(uint32_t vreg) const {
        for (const Inst& i : insts)
            if (i.op == Op::s_setpc_b64 || i.op == Op::s_swappc_b64) return -1;   // successors unknown
        // reg's value just before insts[end]; edge: along an edge into the block that ends at insts[end - 1]
        struct Item { size_t end; uint32_t reg; bool edge; };
        std::vector<Item> work;
        std::set<std::tuple<size_t, uint32_t, bool>> seen;
        int evidence = -1;
        auto give = [&](int e) {   // false: the evidence conflicts
            if (evidence >= 0 && evidence != e) return false;
            evidence = e;
            return true;
        };
        // the paths into the block that starts at instruction k
        auto preds = [&](size_t k, uint32_t reg) {
            if (k == 0) return false;   // the program's start: an entry value
            const Inst& before = insts[k - 1];
            if (before.op != Op::s_branch && !ends_program(before)) work.push_back({k, reg, true});   // falls through
            for (size_t b = 0; b < insts.size(); b++)
                if (insts[b].is_branch() && insts[b].target == insts[k].offset) work.push_back({b + 1, reg, true});
            return true;
        };
        work.push_back({in_index, vreg, false});
        while (!work.empty()) {
            const Item it = work.back();
            work.pop_back();
            if (!seen.insert({it.end, it.reg, it.edge}).second) continue;
            if (seen.size() > 512) return -1;
            const uint32_t reg = it.reg;
            if (!it.edge && it.end < insts.size() && leaders.count(insts[it.end].offset)) {
                if (!preds(it.end, reg)) return -1;
                continue;
            }
            bool settled = false;
            for (size_t k = it.end; k-- > 0;) {
                const Inst& i = insts[k];
                int defines = -1;   // the destination operand that writes reg
                for (int q = 0; q < i.ndst; q++)
                    if (i.dst[q].is_vgpr() && i.dst[q].enc - 256u <= reg && reg < i.dst[q].enc - 256u + i.dst[q].width) defines = q;
                if (defines > 0) return -1;
                if (defines == 0) {
                    const uint32_t at = reg - (i.dst[0].enc - 256u);
                    if (i.fmt != gfx10::Fmt::VOP1 && i.fmt != gfx10::Fmt::VOP2 && i.fmt != gfx10::Fmt::VOP3) return -1;
                    if (i.op == Op::v_mov_b32) {
                        if (i.src[0].is_vgpr()) work.push_back({k, uint32_t(i.src[0].enc - 256), false});
                        else if (!i.src[0].is_const()) return -1;
                    } else if (i.op == Op::v_lshrrev_b64 && i.src[0].is_const() && i.src[0].const_bits() == 0) {
                        if (i.src[1].is_vgpr()) work.push_back({k, uint32_t(i.src[1].enc - 256) + at, false});
                        else if (!i.src[1].is_const()) return -1;
                    } else if (i.op == Op::v_cndmask_b32) {
                        for (int q = 0; q < 2; q++) {
                            if (i.src[q].is_vgpr()) work.push_back({k, uint32_t(i.src[q].enc - 256), false});
                            else if (!i.src[q].is_const()) return -1;
                        }
                    } else if (!give(gfx10::info(i.op).defs[0] == 'f')) {
                        return -1;
                    }
                    settled = true;
                    break;
                }
                if (leaders.count(i.offset)) {   // the start of this block: every path into it
                    if (!preds(k, reg)) return -1;
                    settled = true;
                    break;
                }
            }
            if (!settled) return -1;
        }
        return evidence;
    }
    // The rule before translator 66 (looking back in the store's block only, through copies): kept for code whose
    // successors are not known.
    int stored_value_type_local(uint32_t vreg, bool follow_pair_copies) const {
        for (size_t k = in_index; k-- > 0;) {
            const Inst& i = insts[k];
            if (i.is_branch()) break;
            if (i.ndst && i.dst[0].is_vgpr() && i.dst[0].enc - 256u <= vreg && vreg < i.dst[0].enc - 256u + i.dst[0].width) {
                if (follow_pair_copies && i.op == Op::v_lshrrev_b64 &&
                    i.src[0].is_const() && !i.src[0].const_bits() && i.src[1].is_vgpr()) {
                    vreg = i.src[1].enc - 256u + (vreg - (i.dst[0].enc - 256u));
                    continue;
                }
                if (i.op == Op::v_mov_b32 && i.src[0].is_vgpr()) {
                    vreg = i.src[0].enc - 256;  // follow the copy
                    continue;
                }
                if (i.fmt != gfx10::Fmt::VOP1 && i.fmt != gfx10::Fmt::VOP2 && i.fmt != gfx10::Fmt::VOP3) return -1;
                if (i.op == Op::v_mov_b32 || i.op == Op::v_cndmask_b32) return -1;
                return gfx10::info(i.op).defs[0] == 'f';
            }
        }
        return -1;
    }

    // Follow the first stored half through local copies and the compiler's two-half packs. The pack
    // instructions move bits, so neither v_perm_b32 nor v_pack_b32_f16 identifies the view's type.
    int d16_store_type(uint32_t vreg) const {
        for (size_t k = in_index; k-- > 0;) {
            const Inst& i = insts[k];
            if (i.offset < cur->offset) break;
            const uint32_t reg = 256 + vreg;
            if (!i.ndst || !i.dst[0].is_vgpr() || reg < i.dst[0].enc || reg >= uint32_t(i.dst[0].enc) + i.dst[0].width) continue;
            if (i.dst[0].enc != reg || i.has_dpp) break;
            if (i.has_sdwa) {
                if (i.sdwa_dst_sel == 5 && i.sdwa_dst_unused == 2) continue;  // preserve the low word
                if (i.sdwa_dst_sel != 4 || i.sdwa_src_sel[0] != 4) break;
            }
            if (i.op == Op::v_fma_mixhi_f16) continue;
            const Operand* source = nullptr;
            if (i.op == Op::v_mov_b32 ||
                (i.op == Op::v_pack_b32_f16 && !(i.opsel & 1)) ||
                (i.op == Op::v_perm_b32 && i.src[2].is_const() && i.src[2].const_bits() == 0x01000504u))
                source = &i.src[0];
            if (i.op == Op::v_and_b32 && !i.has_sdwa) {
                if (i.src[0].is_const() && i.src[0].const_bits() == 0xffffu) source = &i.src[1];
                if (i.src[1].is_const() && i.src[1].const_bits() == 0xffffu) source = &i.src[0];
            }
            if (source) {
                if (!source->is_vgpr()) break;
                vreg = source->enc - 256;
                continue;
            }
            if (i.vop3 && (i.opsel & 8)) break;
            const auto& op = gfx10::info(i.op);
            if (i.op == Op::v_cvt_pkrtz_f16_f32 || op.defs[0] == 'h') return 1;
            if (op.defs[0] == 'w' && std::string_view(op.name).ends_with("_u16")) return 0;
            break;
        }
        return -1;
    }

    // ---- vector instructions: operands and results with SDWA, DPP, clamp ----
    Val vsrc(int i, Val raw = {}) {
        Val v = raw;
        if (v.none()) {
            if (i == 0 && !dpp_val.none()) {
                v = dpp_val;
                v.neg = in->src[0].neg, v.abs = in->src[0].abs;
            } else {
                v = use32(in->src[i]);
            }
        }
        if (in->has_sdwa && i < 2 && in->sdwa_src_sel[i] != 6) {
            uint32_t sel = in->sdwa_src_sel[i], bits = sel < 4 ? 8 : 16, shift = sel < 4 ? sel * 8 : (sel - 4) * 16;
            Val plain = v;
            plain.neg = plain.abs = false;
            Val t = tmp();
            if (in->sdwa_sext[i]) {
                Val t1 = tmp();
                L(Opc::Shl, t1, plain, Val::imm(32 - bits - shift));
                L(Opc::AShr, t, t1, Val::imm(32 - bits));
            } else {
                Val t1 = plain;
                if (shift) {
                    t1 = tmp();
                    L(Opc::LShr, t1, plain, Val::imm(shift));
                }
                L(Opc::And, t, t1, Val::imm(bits == 8 ? 0xff : 0xffff));
            }
            t.neg = v.neg, t.abs = v.abs;
            v = t;
        }
        return v;
    }
    bool post_needed() const { return in->clamp || in->omod || (in->has_sdwa && in->sdwa_dst_sel != 6); }
    bool omod_done = false;  // the instruction's output modifier was applied (else lower_inst refuses it)
    Val vdst_begin() { return post_needed() ? tmp() : def32(in->dst[0]); }
    // A packed pixel temporary may begin with an SDWA halfword write.
    // Where the preserved half is never observed, its initial bits need
    // not be an entry value of the stage. Keep the ordinary PRESERVE
    // lowering; only exempt the implicit read from check_entry_reads.
    // Prove the reads and full overwrite in one straight-line region,
    // under the very same EXEC as the write. The title saves and restores
    // that mask around samples; the saved SGPR pair must not be changed
    // before a restoration used in this proof.
    // After a proven low/high-half consumer the packed temporary
    // may simply die, rather than receive an explicit full overwrite.
    // Follow every native successor; no later mention of this VGPR
    // (including a write that might implicitly read it) is allowed.
    bool sdwa_tail_dead(size_t from, uint32_t target) const {
        std::vector<bool> seen(insts.size(),false);
        std::vector<size_t> pending{from};
        unsigned budget=0;
        auto hits=[&](const Operand& o){
            return o.is_vgpr()&&o.enc<=target&&target<o.enc+std::max<unsigned>(o.width,1);
        };
        while(!pending.empty()){
            size_t k=pending.back();pending.pop_back();
            if(k>=insts.size()||++budget>8192)return false;
            if(seen[k])continue;
            seen[k]=true;
            const Inst& i=insts[k];
            if(opaque_sgpr_use(i)||i.op==Op::unknown||i.op==Op::data_word)return false;
            for(unsigned q=0;q<i.nsrc;++q)if(hits(i.src[q]))return false;
            for(unsigned q=0;q<i.ndst;++q)if(hits(i.dst[q]))return false;
            for(unsigned q=0;q<i.naddr;++q)if(hits(i.addr[q]))return false;
            if(hits(i.rsrc)||hits(i.samp)||hits(i.soffset))return false;
            if(ends_program(i))continue;
            if(i.is_branch()){
                auto t=std::lower_bound(insts.begin(),insts.end(),i.target,
                    [](const Inst& v,uint32_t offset){return v.offset<offset;});
                if(t==insts.end()||t->offset!=i.target)return false;
                pending.push_back(size_t(t-insts.begin()));
            }
            if(i.op!=Op::s_branch)pending.push_back(k+1);
        }
        return true;
    }
    bool sdwa_dead_preserve() const {
        if (g.stage != HwStage::PS || in->op != Op::v_mov_b32 || in->sdwa_dst_unused != 2 ||
            (in->sdwa_dst_sel != 4 && in->sdwa_dst_sel != 5)) return false;
        const uint32_t target = in->dst[0].enc, selected = in->sdwa_dst_sel - 4;
        auto contains = [](const Operand& o, uint32_t r) {
            return o.enc != reg::none && o.enc <= r && r < uint32_t(o.enc) + o.width;
        };
        auto restore = [&](const Inst& i) {
            return i.op == (W == 32 ? Op::s_mov_b32 : Op::s_mov_b64) && i.ndst == 1 && i.nsrc == 1 &&
                   i.dst[0].enc == reg::exec_lo && i.src[0].is_sgpr() && i.src[0].enc + W / 32 <= 106;
        };
        uint32_t saved = reg::none;
        if (in_index && !leaders.count(in->offset) && restore(insts[in_index - 1]))
            saved = insts[in_index - 1].src[0].enc;
        bool same_exec = true, saved_valid = saved != reg::none;
        const size_t end = std::min(insts.size(), in_index + 65);
        for (size_t k = in_index + 1; k < end; ++k) {
            const Inst& i = insts[k];
            if (leaders.count(i.offset) || i.is_branch() || i.op == Op::unknown || i.op == Op::s_endpgm ||
                opaque_sgpr_use(i)) return false;
            bool half_read=false;
            for (unsigned j = 0; j < i.nsrc; ++j) {
                if (!contains(i.src[j], target)) continue;
                if (!same_exec || i.op != Op::v_fma_mix_f32 || i.src[j].width != 1 || j >= 3) return false;
                const unsigned sel = (i.raw[0] >> 11) & 7;
                const unsigned halves = (i.raw[1] >> 27 & 3) | (i.raw[0] >> 14 & 1) << 2;
                if (!(halves & (1u << j)) || (sel >> j & 1) != selected) return false;
                half_read=true;
            }
            for (unsigned j = 0; j < i.naddr; ++j) if (contains(i.addr[j], target)) return false;
            if (contains(i.rsrc, target) || contains(i.samp, target) || contains(i.soffset, target)) return false;
            for (unsigned j = 0; j < i.ndst; ++j) {
                if (contains(i.dst[j], target)) {
                    return same_exec && i.dst[j].enc == target && i.dst[j].width == 1 &&
                           !i.has_sdwa && !i.has_dpp && !i.has_dpp8 &&
                           (i.op == Op::v_interp_mov_f32 || i.op == Op::v_mov_b32);
                }
                if (saved_valid)
                    for (uint32_t word = 0; word < W / 32; ++word)
                        if (contains(i.dst[j], saved + word)) saved_valid = false;
            }
            if(half_read && sdwa_tail_dead(k+1,target))return true;
            if (writes_exec(i))
                same_exec = saved_valid && restore(i) && i.src[0].enc == saved;
        }
        return false;
    }
    // A partial f16 conversion may preserve a physically uninitialised
    // halfword, but no use is allowed to observe those preserved bits.
    // All native successors up to the ordinary full conversion must
    // retain the same EXEC. Only explicit SDWA reads of the newly written
    // half by the two scalar-width f16 consumers are followed. Require a
    // full overwrite on EVERY path, including both arms of scalar branches.
    bool sdwa_conversion_dead_preserve() const {
        if (wave || (g.stage != HwStage::MS && g.stage != HwStage::PS) ||
            in->op != Op::v_cvt_f16_f32 || !in->has_sdwa || in->sdwa_dst_unused != 2 ||
            (in->sdwa_dst_sel != 4 && in->sdwa_dst_sel != 5) || !in->dst[0].is_vgpr()) return false;
        const uint32_t target = in->dst[0].enc, selected = in->sdwa_dst_sel;
        auto hits = [&](const Operand& o) { return o.is_vgpr() && o.enc <= target && target < o.enc + std::max<unsigned>(o.width, 1); };
        // A forward-only walk keeps its proof finite, with no loop
        // assumptions or reliance on SCC values which may differ per wave.
        constexpr size_t limit=1024;
        const size_t start=in_index+1;
        std::bitset<limit> seen;
        std::vector<size_t> pending{start};
        unsigned count=0;
        while (!pending.empty()) {
            const size_t k=pending.back();pending.pop_back();
            if(k>=insts.size() || k-start>=limit || ++count>limit) return false;
            if(seen.test(k-start)) continue;
            seen.set(k-start);
            const Inst& i=insts[k];
            if(opaque_sgpr_use(i)||ends_program(i)||writes_exec(i)) return false;
            for(unsigned j=0;j<i.nsrc;++j) if(hits(i.src[j])) {
                const bool consumer=i.op==Op::v_cvt_f32_f16||i.op==Op::v_cmp_class_f16;
                if(!consumer||j!=0||!i.has_sdwa||i.has_dpp||i.has_dpp8||i.src[j].enc!=target||
                   i.src[j].width!=1||i.sdwa_src_sel[j]!=selected) return false;
            }
            for(unsigned j=0;j<i.naddr;++j) if(hits(i.addr[j])) return false;
            if(hits(i.rsrc)||hits(i.samp)||hits(i.soffset)) return false;
            bool overwritten=false;
            for(unsigned j=0;j<i.ndst;++j) if(hits(i.dst[j])) {
                if(j!=0||i.op!=Op::v_cvt_f16_f32||i.dst[j].enc!=target||i.dst[j].width!=1||
                   i.has_sdwa||i.has_dpp||i.has_dpp8||i.opsel||i.omod||i.clamp) return false;
                overwritten=true;
            }
            if(overwritten) continue;
            if(i.is_branch()) {
                if(i.op!=Op::s_branch&&i.op!=Op::s_cbranch_scc0&&i.op!=Op::s_cbranch_scc1) return false;
                auto t=std::lower_bound(insts.begin(),insts.end(),i.target,
                    [](const Inst& a,uint32_t off){return a.offset<off;});
                if(t==insts.end()||t->offset!=i.target||size_t(t-insts.begin())<=k) return false;
                pending.push_back(size_t(t-insts.begin()));
            }
            if(i.op!=Op::s_branch) pending.push_back(k+1);
        }
        return true;
    }
    void vdst_end(Val r) {
        if (!post_needed()) return;
        if (in->omod && !omod_done) {
            // output modifier, before the clamp: times 2, 4 or 0.5 (float results only)
            if (gfx10::info(in->op).defs[0] != 'f') refuse(std::string(gfx10::name(in->op)) + " with an output modifier");
            static const uint32_t k[4] = {0, 0x40000000u, 0x40800000u, 0x3f000000u};
            Val t = tmp();
            L(Opc::FMul, t, r, Val::imm(k[in->omod & 3]));
            r = t;
            omod_done = true;
        }
        if (in->clamp) {
            if (gfx10::info(in->op).defs[0] != 'f') refuse(std::string(gfx10::name(in->op)) + " with integer clamp");
            Val t = tmp();
            L(Opc::FSat, t, r);
            r = t;
        }
        if (in->has_sdwa && in->sdwa_dst_sel != 6) {
            uint32_t sel = in->sdwa_dst_sel, bits = sel < 4 ? 8 : 16, shift = sel < 4 ? sel * 8 : (sel - 4) * 16;
            uint32_t mask = bits == 8 ? 0xff : 0xffff;
            Val t = tmp();
            if (in->sdwa_dst_unused == 1) {  // sign-extend above the field, zero below
                Val t1 = tmp();
                L(Opc::Shl, t1, r, Val::imm(32 - bits));
                L(Opc::AShr, t, t1, Val::imm(32 - bits - shift));
            } else {
                Val t1 = tmp(), t2 = tmp();
                L(Opc::And, t1, r, Val::imm(mask));
                L(Opc::Shl, t2, t1, Val::imm(shift));
                if (in->sdwa_dst_unused == 2) {  // keep the other bits of the register
                    Val t3 = tmp();
                    auto& keep = L(Opc::And, t3, Val::v(in->dst[0].enc - 256), Val::imm(~(mask << shift)));
                    if (sdwa_dead_preserve() || sdwa_conversion_dead_preserve()) keep.aux = 0x80;
                    L(Opc::Or, t, t3, t2);
                } else {
                    t = t2;
                }
            }
            r = t;
        }
        L(Opc::Copy, def32(in->dst[0]), r);
    }
    void vec1(Opc op) {
        Val a = vsrc(0);
        Val d = vdst_begin();
        L(op, d, a);
        vdst_end(d);
    }
    void vec2(Opc op, bool rev = false) {
        Val a = vsrc(0), b = vsrc(1);
        Val d = vdst_begin();
        if (rev) L(op, d, b, a);
        else L(op, d, a, b);
        vdst_end(d);
    }
    // RDNA2 ISA 6.5: integer CLAMP saturates to the representable
    // range, not [0,1]. Do the comparison before any destination write.
    void vec_unsigned_nc(Opc op, bool rev = false) {
        if (!in->clamp) return vec2(op, rev);
        if (in->has_sdwa || in->has_dpp || in->has_dpp8 || in->omod || in->opsel ||
            in->src[0].abs || in->src[0].neg || in->src[1].abs || in->src[1].neg)
            refuse("unsigned NC clamp with another modifier");
        f.unsigned_nc_clamp = true;
        Val a = vsrc(0), b = vsrc(1), r = tmp(), sat = btmp();
        if (rev) std::swap(a, b);
        L(op, r, a, b);
        if (op == Opc::Add) L(Opc::CmpLtU, sat, r, a);
        else L(Opc::CmpLtU, sat, a, b);
        L(Opc::Select, def32(in->dst[0]), Val::imm(op == Opc::Add ? ~0u : 0u), r, sat);
    }
    void vec3(Opc op) {
        Val a = vsrc(0), b = vsrc(1), c = use32(in->src[2]);
        Val d = vdst_begin();
        L(op, d, a, b, c);
        vdst_end(d);
    }
    void vec3x_from2(Opc first, Opc second) {  // (FIRST a) SECOND b
        Val a = vsrc(0), b = vsrc(1);
        Val t = tmp(), d = vdst_begin();
        L(first, t, a);
        L(second, d, t, b);
        vdst_end(d);
    }
    void vec3x(Opc first, Opc second) {  // (a FIRST b) SECOND c
        Val a = vsrc(0), b = vsrc(1), c = use32(in->src[2]);
        Val t = tmp(), d = vdst_begin();
        L(first, t, a, b);
        L(second, d, t, c);
        vdst_end(d);
    }

    // DPP: the first operand comes from another lane of the wave (LLVM AMDGPU: "DPP control"; AMD's public
    // RDNA instruction-set reference for the meaning of bound_ctrl and fi).
    // vgpr_dest: the instruction writes a vector register only (VOP1/VOP2): DPP16 row and bank masks apply to it.
    void prepare_dpp(bool vgpr_dest = false) {
        if (!in->has_dpp) return;
        bool quad = !wave && f.quad && !in->has_dpp8 && in->dpp_ctrl < 0x100;  // quad_perm stays inside the pixel quad
        if (!wave && !quad) cross_lane(std::string(gfx10::name(in->op)) + " in DPP form reads another lane");
        const bool masks = !in->has_dpp8 && (in->dpp_row_mask != 0xf || in->dpp_bank_mask != 0xf);
        if (masks && !vgpr_dest) refuse("DPP with row or bank masks on a lane-mask destination");
        if (!in->src[0].is_vgpr()) refuse("DPP operand is not a vector register");
        uint32_t c = in->dpp_ctrl;
        Val l = Val::lane(), src = tmp(), ok = btmp();
        if (in->has_dpp8) {  // lane l reads lane sel[l & 7] of its group of eight; the selectors are 3 bits each
            uint32_t sels = in->raw[in->words - 1] >> 8;
            Val t1 = tmp(), t2 = tmp(), t3 = tmp(), t4 = tmp(), t5 = tmp();
            L(Opc::And, t1, l, Val::imm(7));
            L(Opc::Mul, t2, t1, Val::imm(3));
            L(Opc::LShr, t3, Val::imm(sels), t2);
            L(Opc::And, t4, t3, Val::imm(7));
            L(Opc::And, t5, l, Val::imm(~7u));
            L(Opc::Or, src, t5, t4);
            L(Opc::BCopy, ok, Val::bimm(true));
        } else if (c >= 0x111 && c <= 0x11f) {  // row_shr:n  lane l reads lane l-n of its row of 16
            uint32_t n = c & 15;
            Val p = tmp();
            L(Opc::Sub, src, l, Val::imm(n));
            L(Opc::And, p, l, Val::imm(15));
            L(Opc::CmpGeU, ok, p, Val::imm(n));
        } else if (c >= 0x101 && c <= 0x10f) {  // row_shl:n
            uint32_t n = c & 15;
            Val p = tmp();
            L(Opc::Add, src, l, Val::imm(n));
            L(Opc::And, p, l, Val::imm(15));
            L(Opc::CmpLtU, ok, p, Val::imm(16 - n));
        } else if (c >= 0x121 && c <= 0x12f) {  // row_ror:n
            uint32_t n = c & 15;
            Val t1 = tmp(), t2 = tmp(), t3 = tmp();
            L(Opc::Sub, t1, l, Val::imm(n));
            L(Opc::And, t2, t1, Val::imm(15));
            L(Opc::And, t3, l, Val::imm(~15u));
            L(Opc::Or, src, t3, t2);
            L(Opc::BCopy, ok, Val::bimm(true));
        } else if (c < 0x100) {  // quad_perm:[a,b,c,d]
            Val t1 = tmp(), t2 = tmp(), t3 = tmp(), t4 = tmp(), t5 = tmp();
            L(Opc::And, t1, l, Val::imm(3));
            L(Opc::Shl, t2, t1, Val::imm(1));
            L(Opc::LShr, t3, Val::imm(c), t2);
            L(Opc::And, t4, t3, Val::imm(3));
            L(Opc::And, t5, l, Val::imm(~3u));
            L(Opc::Or, src, t5, t4);
            L(Opc::BCopy, ok, Val::bimm(true));
        } else if (c == 0x140 || c == 0x141) {  // row_mirror, row_half_mirror
            L(Opc::Xor, src, l, Val::imm(c == 0x140 ? 15 : 7));
            L(Opc::BCopy, ok, Val::bimm(true));
        } else {
            refuse(sfmt("DPP control %#x", c));
        }
        // Without fetch-inactive (fi = 0) a source lane outside EXEC is not fetched. DPP16: it counts as out of range
        // (bound_ctrl decides: 0 is read, or this lane's result is not written). DPP8 has no bound_ctrl: the ISA's FI
        // field reads zero for an inactive source lane and the lane's result IS written (RDNA2 ISA 13.3.9 "FI: 0 = read
        // zero for any inactive lanes"; translator 62, tests dpp8_proof; before 62 DPP8 left the lane's result alone).
        Val act;
        if (!in->dpp_fi) {
            act = btmp();
            if (quad) L(Opc::QuadBit, act, exec(), src);
            else L(Opc::LaneBit, act, Val::s(reg::exec_lo), src);
            if (!in->has_dpp8) {
                Val ok2 = btmp();
                L(Opc::BAnd, ok2, ok, act);
                ok = ok2;
            }
        }
        Val val = tmp();
        L(quad ? Opc::QuadRead : Opc::LaneRead, val, Val::v(in->src[0].enc - 256), src);
        if (in->has_dpp8 && !in->dpp_fi) {  // an inactive source lane reads 0
            Val z = tmp();
            L(Opc::Select, z, val, Val::imm(0), act);
            val = z;
        }
        if (in->dpp_bound_ctrl) {  // an invalid source reads 0
            Val v2 = tmp();
            L(Opc::Select, v2, val, Val::imm(0), ok);
            dpp_val = v2;
        } else {  // an invalid source leaves this lane's result alone
            Val g2 = btmp();
            L(Opc::BAnd, g2, exec(), ok);
            guard = g2;
            dpp_val = val;
        }
        if (masks) {
            // RDNA2 ISA 13.3.9: the row mask (lanes 16 r .. 16 r + 15) and the bank mask (lanes with (lane >> 2) & 3 = b)
            // disable the VGPR write of their lanes; the fetch of the source is not affected
            Val t1 = tmp(), t2 = tmp(), t3 = tmp(), t4 = tmp(), t5 = tmp(), t6 = tmp(), en = btmp(), g3 = btmp();
            L(Opc::LShr, t1, l, Val::imm(4));
            L(Opc::LShr, t2, Val::imm(in->dpp_row_mask), t1);
            L(Opc::LShr, t3, l, Val::imm(2));
            L(Opc::And, t4, t3, Val::imm(3));
            L(Opc::LShr, t5, Val::imm(in->dpp_bank_mask), t4);
            Val t7 = tmp();
            L(Opc::And, t6, t2, t5);
            L(Opc::And, t7, t6, Val::imm(1));
            L(Opc::CmpNe, en, t7, Val::imm(0));
            L(Opc::BAnd, g3, guard.none() ? exec() : guard, en);
            guard = g3;
        }
    }

    // Prove a whole-wave region before lowering its opener. Every permitted write assigns
    // the same constant in every native lane. A swap needs that proof for both inputs.
    // No instruction in this grammar observes or changes the saved scalar mask.
    // A full-wave write behind an EXEC-dependent branch can execute for a remote quad even
    // when this quad skips it. Limit proofs to the prefix with packing-independent control flow.
    uint32_t common_prefix_end = UINT32_MAX;
    size_t full_restore = 0;
    std::map<unsigned, uint32_t> full_values;
    std::map<size_t, uint32_t> full_float_results;

    // MIN/MAX with identical *bit patterns* can quiet a signaling NaN or flush a subnormal.
    // Only use an integer constant when the packet and native FP mode determine every bit.
    bool identical_extremum(uint32_t& bits) const {
        uint32_t magnitude = bits & 0x7fffffffu;
        if (magnitude > 0x7f800000u) {
            if (!g.ieee_mode || g.dx10_clamp) return false;
            bits |= 0x00400000u;
        } else if (magnitude && magnitude < 0x00800000u && (g.float_mode & 0x30) != 0x30) {
            // The mode specifies a flush. Its zero sign for a negative MIN/MAX operand
            // has no native reference vector here, and the shader can read it as an integer.
            if (bits >> 31) return false;
            bits = 0;
        }
        return true;
    }

    enum class LightStep { Reduce, Identity, Broadcast, Folded };
    struct LightAction {
        LightStep step;
        uint32_t value; // reduction kind (0 MIN, 1 MAX, 2 OR) or identity
    };
    std::map<size_t, LightAction> light_actions;
    std::map<size_t, size_t> light_restores;

    // Prove the entire integer reduction before folding any instruction. Only named
    // scalar arithmetic may be scheduled between its VALU instructions. Its original
    // ordering, SCC effects and the saved EXEC restore are retained by normal lowering.
    void find_light_section(size_t open) {
        const Inst& opener = insts[open];
        if (opener.op != (W == 32 ? Op::s_or_saveexec_b32 : Op::s_or_saveexec_b64) ||
            opener.src[0].enc != reg::neg_first) return;
        unsigned save = opener.dst[0].enc;
        if (save + W / 32 > 106) return;
        std::map<size_t, LightAction> actions;
        size_t k = open + 1;
        auto body = [&]() { return k < insts.size() && !leaders.count(insts[k].offset); };
        auto scalar_gap = [&]() {
            while (body()) {
                const Inst& i = insts[k];
                if (i.op == Op::s_nop) { ++k; continue; }
                const auto prior = light_actions.find(k);
                const bool delayed_read = prior != light_actions.end() && prior->second.step == LightStep::Broadcast;
                if (i.op != Op::s_lshr_b32 && i.op != Op::s_lshl_b32 && i.op != Op::s_sub_i32 &&
                    i.op != Op::s_add_u32 && !delayed_read) break;
                if (!i.dst[0].is_sgpr() || (i.dst[0].enc >= save && i.dst[0].enc < save + W / 32)) return false;
                ++k;
            }
            return body();
        };
        if (!scalar_gap()) return;
        const Inst& select = insts[k++];
        if (select.op != Op::v_cndmask_b32 || select.words != 2 || !select.dst[0].is_vgpr() ||
            !select.src[1].is_vgpr() || select.src[2].enc != save || !select.src[0].is_const()) return;
        unsigned acc = select.dst[0].enc, v = acc - 256;
        if (select.raw[0] != (0xd5010000u | v) ||
            select.raw[1] != (select.src[0].enc | (select.src[1].enc << 9) | (save << 18))) return;
        if (!scalar_gap()) return;
        Op op = insts[k].op;
        if (op != Op::v_or_b32 && op != Op::v_min_u32 && op != Op::v_max_u32) return;
        uint32_t kind = op == Op::v_min_u32 ? 0 : op == Op::v_max_u32 ? 1 : 2;
        uint32_t ident = kind == 0 ? UINT32_MAX : 0;
        if (select.src[0].const_bits() != ident) return;
        for (unsigned ctrl : {0xb1u, 0x4eu, 0x141u, 0x140u}) {
            if (!scalar_gap()) return;
            const Inst& i = insts[k];
            if (i.op != op || i.vop3 || !i.has_dpp || i.words != 2 || i.dst[0].enc != acc ||
                i.src[0].enc != acc || i.src[1].enc != acc || i.raw[1] != (0xff040000u | (ctrl << 8) | v)) return;
            actions[k++] = {ctrl == 0xb1 ? LightStep::Reduce : LightStep::Folded, kind};
        }
        if (!scalar_gap()) return;
        const Inst& perm = insts[k];
        unsigned other = perm.dst[0].enc;
        if (perm.op != Op::v_permlanex16_b32 || !perm.dst[0].is_vgpr() || other == acc || perm.words != 2 ||
            perm.raw[0] != (0xd7780000u | (other - 256)) || perm.raw[1] != (0x02010000u | acc)) return;
        actions[k++] = {LightStep::Identity, ident}; // paired quads occupy only the first row
        if (!scalar_gap()) return;
        auto combine = [&](unsigned a, unsigned b) {
            const Inst& i = insts[k];
            if (i.op != op || i.words != 1 || i.dst[0].enc != acc ||
                !((i.src[0].enc == a && i.src[1].enc == b) || (i.src[0].enc == b && i.src[1].enc == a))) return false;
            actions[k++] = {LightStep::Folded, 0};
            return true;
        };
        auto read = [&](unsigned lane) {
            const Inst& i = insts[k];
            return i.op == Op::v_readlane_b32 && i.dst[0].is_sgpr() && i.words == 2 &&
                   i.raw[0] == (0xd7600000u | i.dst[0].enc) &&
                   i.raw[1] == (acc | ((128 + lane) << 9));
        };
        if (!combine(acc, other) || !scalar_gap()) return;
        if (W == 64) {
            if (!read(0)) return;
            unsigned temp = insts[k].dst[0].enc;
            if (temp >= save && temp < save + 2) return;
            actions[k++] = {LightStep::Broadcast, 0};
            // No intervening write to the scalar supplying the final half-wave combine.
            if (!body() || !combine(temp, acc) || !scalar_gap()) return;
        }
        size_t restore = k;
        if (insts[k].op != (W == 32 ? Op::s_mov_b32 : Op::s_mov_b64) ||
            insts[k].dst[0].enc != reg::exec_lo || insts[k].src[0].enc != save) return;
        // The cooker sometimes reads the answer after opening the next section.
        // Do not propagate it across a leader or a write overlapping its VGPR.
        for (++k; body() && k - restore <= 12; ++k) {
            if (read(W - 1)) {
                actions[k] = {LightStep::Broadcast, 0};
                light_actions.insert(actions.begin(), actions.end());
                light_restores[open] = restore;
                return;
            }
            const Inst& i = insts[k];
            if (i.is_branch() || i.op == Op::s_endpgm) break;
            for (unsigned d = 0; d < i.ndst; ++d)
                if (i.dst[d].enc <= acc && acc < i.dst[d].enc + i.dst[d].width) return;
        }
    }

    // A native W64 minimum-index waterfall with a lane-local, read-only body.
    // Each active lane repeatedly reads its own next index; only the lanes whose
    // index equals the wave minimum consume an item. The UINT_MAX sentinel
    // never consumes an item. A lane-local schedule can choose its own index
    // immediately: neither the order between lanes nor repeated immutable
    // loads by waiting lanes is observable. This proof covers the *whole* loop,
    // not the value of the wave reduction, which is generally different.
    std::set<size_t> min_local_reads;
    bool test_min_waterfall = false; // only the synthetic CPU/GPU fixture below can request it for CS
    bool min_waterfall(size_t open) {
        if (W != 64 || wave || (!(g.offline_gfx && g.stage == HwStage::MS) && !(test_min_waterfall && g.stage == HwStage::CS)) ||
            open < 2 || open + 21 >= insts.size()) return false;
        const Inst& o = insts[open];
        if (o.op != Op::s_or_saveexec_b64 || o.nsrc != 1 || o.src[0].enc != reg::neg_first ||
            o.ndst != 1 || o.dst[0].width != 2 || o.dst[0].enc > 104) return false;
        const uint32_t save=o.dst[0].enc;
        auto at=[&](size_t k)->const Inst& { return insts[k]; };
        auto dst=[&](size_t k,unsigned r,unsigned w=1) { return at(k).ndst==1&&at(k).dst[0].enc==r&&at(k).dst[0].width==w; };
        auto unary=[&](size_t k,Op op,unsigned d,unsigned a,unsigned w=1) {
            return at(k).op==op&&dst(k,d,w)&&at(k).nsrc==1&&at(k).src[0].enc==a;
        };
        auto binary=[&](size_t k,Op op,unsigned d,unsigned a,unsigned b,unsigned w=1) {
            return at(k).op==op&&dst(k,d,w)&&at(k).nsrc==2&&at(k).src[0].enc==a&&at(k).src[1].enc==b;
        };
        auto cmp=[&](size_t k,Op op,unsigned a,unsigned b) {
            return at(k).op==op&&at(k).nsrc==2&&at(k).src[0].enc==a&&at(k).src[1].enc==b;
        };
        auto plain=[&](const Inst& i) {
            if(i.has_dpp||i.has_dpp8||i.has_sdwa||i.clamp||i.omod||i.opsel)return false;
            for(unsigned q=0;q<i.nsrc;++q)if(i.src[q].neg||i.src[q].abs)return false;
            return true;
        };
        auto hasreg=[](const Operand& a,unsigned r,unsigned w=1) {
            return a.enc!=reg::none&&a.enc<r+w&&r<a.enc+std::max<unsigned>(1,a.width);
        };
        auto mentions=[&](const Inst& i,unsigned r,unsigned w=1) {
            for(unsigned q=0;q<i.nsrc;++q)if(hasreg(i.src[q],r,w))return true;
            for(unsigned q=0;q<i.ndst;++q)if(hasreg(i.dst[q],r,w))return true;
            for(unsigned q=0;q<i.naddr;++q)if(hasreg(i.addr[q],r,w))return true;
            return hasreg(i.rsrc,r,w)||hasreg(i.samp,r,w)||hasreg(i.soffset,r,w);
        };
        const size_t head=open-2, load=open-1;
        const Inst& ld=at(load);
        if(ld.op!=Op::buffer_load_dword||ld.ndst!=1||!ld.dst[0].is_vgpr()||ld.dst[0].width!=1||
           ld.nsrc!=1||ld.src[0].enc!=ld.dst[0].enc||ld.src[0].width!=1||!ld.offen||ld.idxen||ld.lds||ld.tfe||ld.glc||ld.slc||ld.dlc||
           ld.rsrc.width!=4||!ld.rsrc.is_sgpr()||!ld.soffset.is_const())return false;
        const unsigned index=ld.dst[0].enc;
        const Inst& add=at(head);
        if(add.op!=Op::v_add_lshl_u32||!dst(head,index)||add.nsrc!=3||!add.src[0].is_vgpr()||!add.src[1].is_vgpr()||
           !add.src[2].is_const()||add.src[2].const_bits()!=2||!plain(add))return false;
        const unsigned cursor=add.src[0].enc, base=add.src[1].enc;
        if(cursor==base||index==cursor||index==base||(at(open+1).op!=Op::s_waitcnt||(at(open+1).imm&0xc00f)))return false;
        const Inst& select=at(open+2);
        if(select.op!=Op::v_cndmask_b32||select.ndst!=1||!select.dst[0].is_vgpr()||select.nsrc!=3||
           select.src[0].enc!=reg::neg_first||select.src[1].enc!=index||select.src[2].enc!=save||select.words!=2||
           select.raw[0]!=(0xd5010000u|(select.dst[0].enc-256))||
           select.raw[1]!=(reg::neg_first|(index<<9)|(save<<18)))return false;
        const unsigned acc=select.dst[0].enc;
        if(acc==index||acc==cursor||acc==base)return false;
        size_t k=open+3;
        for(unsigned ctrl:{0xb1u,0x4eu,0x141u,0x140u}) {
            const Inst& i=at(k++);
            if(i.op!=Op::v_min_u32||i.vop3||!i.has_dpp||i.words!=2||i.dst[0].enc!=acc||
               i.src[0].enc!=acc||i.src[1].enc!=acc||i.raw[1]!=(0xff040000u|(ctrl<<8)|(acc-256)))return false;
        }
        const Inst& perm=at(k++); const unsigned other=perm.dst[0].enc;
        if(perm.op!=Op::v_permlanex16_b32||!perm.dst[0].is_vgpr()||other==acc||other==index||other==cursor||other==base||
           perm.words!=2||perm.raw[0]!=(0xd7780000u|(other-256))||perm.raw[1]!=(0x02010000u|acc))return false;
        if(!binary(k,Op::v_min_u32,acc,acc,other)||!plain(at(k)))return false; ++k;
        const unsigned chosen=at(k).dst[0].enc;
        auto readlane=[&](size_t a,unsigned lane) { const Inst& i=at(a);return i.op==Op::v_readlane_b32&&i.words==2&&
           i.dst[0].enc==chosen&&i.raw[0]==(0xd7600000u|chosen)&&i.raw[1]==(acc|((128+lane)<<9)); };
        if(chosen>105||(chosen>=save&&chosen<save+2)||!readlane(k,0))return false; ++k;
        if(!binary(k,Op::v_min_u32,acc,chosen,acc)||!plain(at(k)))return false; ++k;
        if(!unary(k++,Op::s_mov_b64,reg::exec_lo,save,2))return false;
        const size_t final_read=k;
        if(!readlane(k++,63)||!cmp(k++,Op::s_cmp_eq_i32,chosen,reg::neg_first)||at(k).op!=Op::s_cbranch_scc1)return false;
        const uint32_t exit_offset=at(k++).target;
        if(!unary(k++,Op::s_mov_b64,save,reg::exec_lo,2)||!plain(at(k))||!cmp(k++,Op::v_cmpx_eq_i32,chosen,index)||
           at(k).op!=Op::s_cbranch_execz)return false;
        const uint32_t advance_offset=at(k++).target;
        // Locate the only tail, its remaining-selected save, and the loop exit.
        size_t advance=k;
        while(advance<insts.size()&&at(advance).offset<advance_offset)++advance;
        if(advance>=insts.size()||advance<k+10||advance+5>=insts.size()||at(advance).offset!=advance_offset)return false;
        const size_t tail=advance+3, exit=advance+4;
        if(at(exit).offset!=exit_offset||!unary(advance,Op::s_mov_b64,reg::exec_lo,save,2)||
           at(advance+1).op!=Op::v_cmpx_ge_u32||at(advance+1).src[0].enc!=cursor||!at(advance+1).src[1].is_vgpr()||
           !unary(advance+2,Op::s_andn2_wrexec_b64,save,save,2)||at(tail).op!=Op::s_cbranch_scc1||at(tail).target!=at(head).offset)return false;
        if(!plain(at(advance+1))||!plain(at(advance-6))||!plain(at(advance-1)))return false;
        const unsigned count=at(advance+1).src[1].enc;
        if(count==cursor||count==index||count==base||count==acc||count==other)return false;
        const unsigned selected=at(advance-5).dst[0].enc;
        if(selected>104||!binary(advance-5,Op::s_andn2_b64,selected,selected,reg::exec_lo,2)||
           !binary(advance-4,Op::s_andn2_b64,save,save,reg::exec_lo,2)||at(advance-3).op!=Op::s_cbranch_scc0||
           at(advance-3).target!=exit_offset||!unary(advance-2,Op::s_mov_b64,reg::exec_lo,selected,2)||
           !binary(advance-1,Op::v_add_nc_u32,cursor,128+1,cursor)||at(advance-6).op!=Op::v_cmpx_le_f32||
           at(advance-6).src[0].enc!=reg::f_1||!at(advance-6).src[1].is_vgpr())return false;
        // The body begins by reading a fixed descriptor and the selected record.
        const Inst& descriptor=at(k);const Inst& record=at(k+3);
        if(descriptor.op!=Op::s_load_dwordx4||descriptor.ndst!=1||descriptor.dst[0].width!=4||!descriptor.dst[0].is_sgpr()||
           !descriptor.rsrc.is_sgpr()||descriptor.rsrc.width!=2||descriptor.soffset.enc!=reg::null||descriptor.glc||descriptor.slc||
           !binary(k+1,Op::s_mul_i32,chosen,chosen,128+48)||(at(k+2).op!=Op::s_waitcnt||(at(k+2).imm&0x3f00))||
           record.op!=Op::s_buffer_load_dwordx8||record.ndst!=1||record.dst[0].width!=8||!record.dst[0].is_sgpr()||
           record.rsrc.enc!=descriptor.dst[0].enc||record.rsrc.width!=4||record.soffset.enc!=chosen||record.glc||record.slc||
           (at(k+4).op!=Op::s_waitcnt||(at(k+4).imm&0x3f00)))return false;
        const unsigned desc=descriptor.dst[0].enc, data=record.dst[0].enc;
        // A lane that reaches the value threshold earlier leaves with EXEC
        // set locally, but a later native wave iteration may have cleared
        // that bit. The very first exit instruction MUST discard that EXEC
        // and restore an unchanged scalar mask (no intervening observation).
        const Inst& restore=at(exit);
        if(restore.op!=Op::s_mov_b64||!dst(exit,reg::exec_lo,2)||restore.nsrc!=1||
           !restore.src[0].is_sgpr()||restore.src[0].enc>104||restore.src[0].width!=2)return false;
        const unsigned outer=restore.src[0].enc;
        auto overlap=[](unsigned a,unsigned aw,unsigned b,unsigned bw){return a<b+bw&&b<a+aw;};
        if(selected!=desc||desc+4>106||data+8>106||overlap(save,2,desc,4)||overlap(save,2,data,8)||
           overlap(chosen,1,desc,4)||overlap(chosen,1,data,8)||overlap(desc,4,data,8))return false;
        for(auto [r,w]:{std::pair{save,2u},std::pair{chosen,1u},std::pair{desc,4u},std::pair{data,8u}})
            if(mentions(ld,r,w)||hasreg(descriptor.rsrc,r,w)||overlap(outer,2,r,w))return false;
        bool selected_saved=false,vcc_defined=false;
        for(size_t j=k+5;j<advance-6;++j) {
            const Inst& i=at(j);
            if(unary(j,Op::s_mov_b64,selected,reg::exec_lo,2)) {
                if(selected_saved)return false; selected_saved=true;continue;
            }
            if(i.has_dpp||i.has_dpp8||i.is_branch()||writes_exec(i)||opaque_sgpr_use(i))return false;
            switch(i.op) {
                case Op::v_fma_mix_f32:case Op::v_cvt_f32_f16:case Op::v_mul_f32:case Op::v_fmac_f32:
                case Op::v_sqrt_f32:case Op::v_fma_f32:case Op::v_max_f32:break;
                case Op::v_cmp_gt_f32:if(i.ndst!=1||i.dst[0].enc!=reg::vcc_lo||i.dst[0].width!=2)return false;vcc_defined=true;break;
                case Op::v_cndmask_b32:if(!vcc_defined||i.src[2].enc!=reg::vcc_lo)return false;break;
                default:return false;
            }
            for(unsigned d=0;d<i.ndst;++d)
                if(hasreg(i.dst[d],cursor)||hasreg(i.dst[d],base)||hasreg(i.dst[d],count)||
                   (!i.dst[d].is_vgpr()&&i.dst[d].enc!=reg::vcc_lo))return false;
            for(unsigned n=0;n<i.nsrc;++n) {
                const Operand& src=i.src[n];
                if(hasreg(src,reg::vcc_lo,2)) {
                    if(i.op!=Op::v_cndmask_b32||n!=2||src.enc!=reg::vcc_lo||src.width!=2)return false;
                } else if(!src.is_vgpr()&&!src.is_sgpr()&&!src.is_const())return false;
            }
            if(mentions(i,acc)||mentions(i,other)||mentions(i,save,2)||mentions(i,desc,4))return false;
        }
        if(!selected_saved)return false;
        // The repeated native loads may not race a different lane's earlier
        // write. No global-memory store/atomic anywhere in this graphics stage.
        for(const Inst& i:insts) {
            const char* name=gfx10::name(i.op);
            if ((i.fmt==gfx10::Fmt::SMEM||i.fmt==gfx10::Fmt::MUBUF||i.fmt==gfx10::Fmt::MTBUF||
                 i.fmt==gfx10::Fmt::MIMG||i.fmt==gfx10::Fmt::FLAT||i.fmt==gfx10::Fmt::GLOBAL) &&
                (has(name,"store")||has(name,"atomic")||has(name,"wbinvl")))return false;
        }
        // No entry into the region except its head and the two named internal edges.
        for(size_t j=0;j<insts.size();++j)if(at(j).is_branch()) {
            if(at(j).target>at(head).offset&&at(j).target<=at(tail).offset&&
               !(j==k-1&&at(j).target==advance_offset))return false;
            if(at(j).target==at(head).offset&&j!=tail)return false;
        }
        if(live_in.empty())compute_live_in();
        if(exit>=live_in.size()||live_in[exit].test(kSccDemand))return false;
        for(auto [r,w]:{std::pair{save,2u},std::pair{chosen,1u},std::pair{desc,4u},std::pair{data,8u}})
            for(unsigned n=0;n<w;++n)if(live_in[exit].test(r+n))return false;
        if(vgpr_read_from(exit,acc-256)||vgpr_read_from(exit,other-256))return false;
        // VCC may have been cleared by a later native iteration of another lane.
        // Every path out must overwrite it before observing either word.
        std::vector<char> seen(insts.size());std::vector<size_t> work{exit};
        while(!work.empty()) {
            const size_t j=work.back();work.pop_back();if(j>=insts.size())return false;
            if(seen[j])continue;seen[j]=1;const Inst& i=at(j);
            if(opaque_sgpr_use(i)||i.op==Op::unknown||i.op==Op::data_word)return false;
            bool writes=i.ndst==1&&i.dst[0].enc==reg::vcc_lo&&i.dst[0].width==2&&starts(gfx10::name(i.op),"v_cmp_");
            for(unsigned n=0;n<i.nsrc;++n)if(hasreg(i.src[n],reg::vcc_lo,2)||i.src[n].enc==reg::vccz)return false;
            if(i.op==Op::s_cbranch_vccz||i.op==Op::s_cbranch_vccnz||hasreg(i.rsrc,reg::vcc_lo,2)||
               hasreg(i.samp,reg::vcc_lo,2)||hasreg(i.soffset,reg::vcc_lo,2))return false;
            if(writes||ends_program(i))continue;
            if(mentions(i,reg::vcc_lo,2))return false;
            if(i.is_branch())work.push_back(index_of(i.target));
            if(i.op!=Op::s_branch)work.push_back(j+1);
        }
        // Retain all native offsets and CFG edges. Only remove the unobservable
        // reduction and replace its final lane read by this lane's loaded index.
        auto replace=[&](size_t j,Op op,gfx10::Fmt fmt) {
            Inst i; i.op=op;i.fmt=fmt;i.offset=at(j).offset;i.words=at(j).words;insts[j]=i;
        };
        replace(open,Op::s_mov_b64,gfx10::Fmt::SOP1);
        insts[open].ndst=insts[open].nsrc=1;insts[open].dst[0]={uint16_t(save),2};insts[open].src[0]={reg::exec_lo,2};
        for(size_t j=open+2;j<final_read-1;++j)replace(j,Op::s_nop,gfx10::Fmt::SOPP);
        replace(final_read,Op::v_readfirstlane_b32,gfx10::Fmt::VOP1);
        insts[final_read].ndst=insts[final_read].nsrc=1;insts[final_read].dst[0]={uint16_t(chosen),1};insts[final_read].src[0]={uint16_t(index),1};
        min_local_reads.insert(final_read); // synthetic own-lane index, NOT native readfirstlane
        live_in.clear(); // subsequent dataflow sees only the normalized schedule
        return true;
    }
    bool constant_section() {
        if (in->offset >= common_prefix_end || in->src[0].enc != reg::neg_first || in->dst[0].enc + W / 32 > 106 ||
            in->op != (W == 32 ? Op::s_or_saveexec_b32 : Op::s_or_saveexec_b64)) return false;
        std::map<unsigned, uint32_t> values;
        std::map<size_t, uint32_t> floats;
        for (size_t k = in_index + 1; k < insts.size(); ++k) {
            const Inst& i = insts[k];
            if (leaders.count(i.offset)) break;
            if (i.op == (W == 32 ? Op::s_mov_b32 : Op::s_mov_b64) &&
                i.dst[0].enc == reg::exec_lo && i.src[0].enc == in->dst[0].enc) {
                full_restore = k;
                full_values = std::move(values);
                full_float_results = std::move(floats);
                return true;
            }
            if (i.op == Op::s_nop) continue;
            if (i.has_dpp || i.has_sdwa || i.vop3 || i.ndst != 1 || !i.dst[0].is_vgpr()) break;
            if (i.op == Op::v_mov_b32 && i.src[0].is_const()) {
                values[i.dst[0].enc] = i.src[0].const_bits();
            } else if (i.op == Op::v_swap_b32 && values.count(i.dst[0].enc) && values.count(i.src[0].enc)) {
                std::swap(values[i.dst[0].enc], values[i.src[0].enc]);
            } else if ((i.op == Op::v_min_f32 || i.op == Op::v_max_f32) &&
                       values.count(i.src[0].enc) && values.count(i.src[1].enc)) {
                uint32_t bits = values.at(i.src[0].enc);
                if (bits != values.at(i.src[1].enc) || !identical_extremum(bits)) break;
                floats.emplace(k, bits);
                values[i.dst[0].enc] = bits;
            } else break;
        }
        return false;
    }

    // ---- quad model (pixel stage): the pixel quad is the wave (README.md, "Quad model") ----
    // A wave-wide "is any bit set" of a lane mask: the lane's own bit in the lane model, any lane of the quad here.
    Val any_bit(Val bit) {
        if (!f.quad) return bit;
        Val b = btmp();
        S(light_restores.empty() ? Opc::QuadAny : Opc::PackedAny, b, bit);
        return b;
    }

    // ---- scalar helpers ----
    void scc_from_nonzero(Val v) {
        S(Opc::CmpNe, Val::scc(), v, Val::imm(0));
        st.scc_known = true;
    }
    void scc_set(Opc op, Val a, Val b) {
        S(op, Val::scc(), a, b);
        st.scc_known = true;
        // a compare of two constants: its result is known too (the code tests driver-given bits this way)
        auto kv = [&](const Val& v, uint32_t& out) {
            if (v.k == VK::Imm) return out = v.n, true;
            if (v.k == VK::S && v.n <= 105 && st.s[v.n].v == View::Data && st.s[v.n].known) return out = st.s[v.n].value, true;
            return false;
        };
        uint32_t x, y;
        scc_val_set = true;
        st.scc_val = -1;
        if (!kv(a, x) || !kv(b, y)) return;
        int32_t sx = (int32_t)x, sy = (int32_t)y;
        bool r;
        switch (op) {
            case Opc::CmpEq: r = x == y; break;
            case Opc::CmpNe: r = x != y; break;
            case Opc::CmpLtU: r = x < y; break;
            case Opc::CmpLeU: r = x <= y; break;
            case Opc::CmpGtU: r = x > y; break;
            case Opc::CmpGeU: r = x >= y; break;
            case Opc::CmpLtS: r = sx < sy; break;
            case Opc::CmpLeS: r = sx <= sy; break;
            case Opc::CmpGtS: r = sx > sy; break;
            case Opc::CmpGeS: r = sx >= sy; break;
            default: return;
        }
        st.scc_val = r ? 1 : 0;
    }
    Val use_scc() {
        if (!st.scc_known) refuse("SCC read after an instruction whose condition result is not modelled yet");
        if (!wave && !scc_partial_ok && partial_reg(st, kScc)) refuse_partial("SCC");
        return Val::scc();
    }
    void scalar2(Opc op, int scc /* 0 none, 1 result != 0 */) {
        Val a = use32(in->src[0]), b = use32(in->src[1]);
        Val d = def32(in->dst[0]);
        S(op, d, a, b);
        if (scc == 1) scc_from_nonzero(d);
    }
    // signed overflow of r = a + b (sub: a - b), into SCC
    void scc_overflow(Val a, Val b, Val r, bool sub) {
        Val t1 = tmp(), t2 = tmp(), t3 = tmp(), t4 = tmp();
        S(Opc::Xor, t1, a, r);
        S(Opc::Xor, t2, sub ? a : b, sub ? b : r);  // add: (a^r)&(b^r); sub: (a^r)&(a^b)
        S(Opc::And, t3, t1, t2);
        S(Opc::LShr, t4, t3, Val::imm(31));
        scc_from_nonzero(t4);
    }
    // An SCC-writing SALU instruction whose operands have no host value (unlowered descriptor_edit, or pointer
    // address edits): set SCC when a known operand provably fixes its value per RDNA2 ISA, else leave SCC unknown.
    void scc_unknown_op() {
        uint32_t k0 = 0, k1 = 0;
        bool h0 = in->nsrc > 0 && known_value(in->src[0], k0);
        bool h1 = in->nsrc > 1 && known_value(in->src[1], k1);
        int8_t known = -1;
        switch (in->op) {
            case Op::s_or_b32:
                if ((h0 && k0 != 0) || (h1 && k1 != 0)) known = 1;
                break;
            case Op::s_orn2_b32:
                if ((h0 && k0 != 0) || (h1 && k1 != 0xffffffffu)) known = 1;
                break;
            case Op::s_and_b32:
                if ((h0 && k0 == 0) || (h1 && k1 == 0)) known = 0;
                break;
            case Op::s_andn2_b32:
                if ((h0 && k0 == 0) || (h1 && k1 == 0xffffffffu)) known = 0;
                break;
            case Op::s_nand_b32:
                if ((h0 && k0 == 0) || (h1 && k1 == 0)) known = 1;
                break;
            case Op::s_nor_b32:
                if ((h0 && k0 == 0xffffffffu) || (h1 && k1 == 0xffffffffu)) known = 0;
                break;
            case Op::s_bfe_u32: case Op::s_bfe_i32:
                if (h1 && ((k1 >> 16) & 0x7fu) == 0) known = 0;
                break;
            case Op::s_add_u32:
                if ((h0 && k0 == 0) || (h1 && k1 == 0)) known = 0;
                break;
            case Op::s_sub_u32:
                if (h1 && k1 == 0) known = 0;
                break;
            default: break;
        }
        if (known >= 0) {
            S(Opc::BCopy, Val::scc(), Val::bimm(known != 0));
            st.scc_known = true;
            st.scc_val = known;
            scc_val_set = true;
        } else {
            st.scc_known = false;
            st.scc_val = -1;
        }
    }

    // 64-bit (wave: two dwords; wave32 or lane: one) logical operation on masks.
    // invert: the result negated (s_nand, s_nor, s_xnor)
    // Lane model, wave64: a 64-bit scalar operation on numbers, not lane masks. Both operands numbers (or
    // constants), one of them not a known constant (a known pair can be a constant mask), the result in SGPRs.
    bool number64(const Operand& a, const Operand& b, const Operand& d) const {
        if (wave || W != 64 || d.width != 2 || d.enc > 104) return false;
        bool num = false;
        auto pair = [&](const Operand& o) {
            if (o.is_const()) return true;
            if (o.enc > 104) return false;
            for (int i = 0; i < 2; i++) {
                const RegView& v = st.s[o.enc + i];
                if (v.v != View::Data) return false;
                if (!v.known) num = true;
            }
            return true;
        };
        return pair(a) && pair(b) && num;
    }
    void mask_result_scc(Val nonzero) {
        const unsigned r = in->dst[0].enc;
        S(Opc::BCopy, Val::scc(), nonzero);
        // A complement or an unbounded operand may set SCC solely through absent lanes.
        // Keep the projected mask for lane consumers and refuse a subsequent scalar consumer.
        st.scc_known = g.stage != HwStage::PS ||
            (r + W / 32 <= 128 && st.vacant_zero.low[r] && (W == 32 || st.vacant_zero.high[r + 1]));
    }
    void mask_op(Opc bop, Opc iop, bool invert = false) {
        const Operand &d = in->dst[0], &a = in->src[0], &b = in->src[1];
        bool data = number64(a, b, d);
        if (!wave && !data) {
            Val x = mask_bit(a), y = mask_bit(b);
            Val r = def_mask_bit(d);
            if (invert) {
                Val t = btmp();
                S(bop, t, x, y);
                S(Opc::BNot, r, t);
            } else {
                S(bop, r, x, y);
            }
            mask_result_scc(any_bit(r));
            return;
        }
        uint32_t n = d.width;
        Val lo[2], acc;
        for (uint32_t i = 0; i < n; i++) {
            Val x = use32(a, i), y = use32(b, i);
            // andn2/orn2: second operand inverted
            if (iop == Opc::BAndNot || iop == Opc::BOrNot) {
                Val t = tmp();
                S(Opc::Not, t, y);
                y = t;
            }
            lo[i] = tmp();
            S(iop == Opc::BAndNot ? Opc::And : iop == Opc::BOrNot ? Opc::Or : iop, lo[i], x, y);
            if (invert) {
                Val t = tmp();
                S(Opc::Not, t, lo[i]);
                lo[i] = t;
            }
        }
        bool uni = uniform_mask(a, n == 2) && uniform_mask(b, n == 2) && n * 32 == W;
        for (uint32_t i = 0; i < n; i++) S(Opc::Copy, def32(d, i), lo[i]);
        if (uni) set_umask(d);  // logic of uniform masks is one (the operation of their booleans)
        acc = lo[0];
        if (n == 2) {
            acc = tmp();
            S(Opc::Or, acc, lo[0], lo[1]);
        }
        scc_from_nonzero(acc);
    }
    void exec_nonzero_to_scc() {
        if (!wave) {
            S(Opc::BCopy, Val::scc(), any_bit(exec()));
        } else if (W == 64) {
            Val t = tmp();
            S(Opc::Or, t, Val::s(reg::exec_lo), Val::s(reg::exec_hi));
            S(Opc::CmpNe, Val::scc(), t, Val::imm(0));
        } else {
            S(Opc::CmpNe, Val::scc(), Val::s(reg::exec_lo), Val::imm(0));
        }
        st.scc_known = true;
    }
    // Induction over native scalar writes. Entry EXEC covers rasterized quads. Intersection at each
    // CFG join keeps a restore valid only when all incoming paths carry a bounded mask. Unknown
    // operations kill their destination dwords, including overlapping writes to a saved mask pair.
    void check_pixel_exec() {
        if (g.stage != HwStage::PS || wave) return;
        const char* name = gfx10::name(in->op);
        const char* defs = gfx10::info(in->op).defs;
        bool save = has(name, "_saveexec_"), wr = has(name, "_wrexec_");
        bool cmp = starts(name, "v_cmp");
        auto bounded = [&](const Operand& o, unsigned part) {
            if (o.is_const()) return o.const_bits() == 0 ? 3u : 0u;
            return o.enc + part < 128 ? st.vacant_zero.get(o.enc + part) : 0u;
        };
        int read_slot = -1;
        if (in->op == Op::v_readlane_b32 || in->op == Op::v_writelane_b32) {
            const bool write = in->op == Op::v_writelane_b32;
            const Operand& v = write ? in->dst[0] : in->src[0];
            uint32_t lane;
            if (v.is_vgpr() && spill_base[v.enc - 256] >= 0 && lane_const(in->src[1], W, lane) &&
                lane <= (uint32_t)spill_top[v.enc - 256]) {
                const int slot = kSlot0 + spill_base[v.enc - 256] + lane;
                if (write) st.vacant_zero.set(slot, bounded(in->src[0], 0));
                else read_slot = slot;
            }
        }
        if (in_index > full_restore && in->op != Op::v_readlane_b32) full_values.clear();
        bool implicit = save || wr || starts(name, "v_cmpx_") || strchr(defs, 'e') || strchr(defs, 'E') || strchr(defs, 'X');
        if (!implicit && std::none_of(in->dst, in->dst + in->ndst,
                                     [](const Operand& d) { return d.enc <= reg::exec_hi; })) return;
        auto next = st.vacant_zero;
        bool full = false;
        if (save) {
            auto it = light_restores.find(in_index);
            if (it != light_restores.end()) {
                full_restore = it->second;
                full_values.clear();
                full_float_results.clear();
                ++f.light_sections;
                full = true;
            } else if ((full = constant_section())) ++f.wave_sections;
        }
        if ((save || wr) && W == 64 && has(name, "_b32")) refuse(std::string(name) + " whole-wave section: mixed EXEC width");
        unsigned width = W == 64 && !has(name, "_b32") ? 2 : 1;
        auto reject = [&]() {
            refuse(std::string(name) + " whole-wave section: EXEC may enable unrepresented lanes; packing independence is unproven");
        };
        for (unsigned part = 0; part < 2; ++part) {
            unsigned a = in->nsrc ? bounded(in->src[0], part) : 0;
            unsigned b = in->nsrc > 1 ? bounded(in->src[1], part) : 0;
            unsigned e = st.vacant_zero.get(reg::exec_lo + part);
            unsigned result = 0;
            if (save || wr) {
                unsigned exec_bounds = 0;
                if (starts(name, "s_andn1_")) exec_bounds = e;
                else if (starts(name, "s_andn2_")) exec_bounds = a;
                else if (starts(name, "s_and_")) exec_bounds = a | e;
                else if (starts(name, "s_or_") || starts(name, "s_xor_")) exec_bounds = a & e;
                if (part < width) {
                    if (!((full ? e : exec_bounds) & (1u << part))) reject();
                    next.set(reg::exec_lo + part, full ? 0 : exec_bounds);
                }
                result = save ? e : exec_bounds;
            } else if (read_slot >= 0) result = st.vacant_zero.get(read_slot);
            else if (cmp) result = e;
            else if (starts(name, "s_mov_b") || starts(name, "s_wqm_b")) result = a;
            else if (starts(name, "s_and_b")) result = a | b;
            else if (starts(name, "s_andn2_b")) result = a;
            else if (starts(name, "s_or_b") || starts(name, "s_xor_b") || starts(name, "s_cselect_b")) result = a & b;
            if (implicit && part < width && !save && !wr && !(cmp && (e & (1u << part)))) reject();
            for (int k = 0; k < in->ndst; ++k) {
                const auto& d = in->dst[k];
                unsigned count = d.width;
                if (cmp && d.enc <= reg::exec_hi) count = W / 32;
                if (d.enc + part >= 128 || part >= count) continue;
                unsigned r = d.enc + part;
                unsigned bits = k == 0 ? result : 0;
                if (r >= reg::exec_lo && !(bits & (1u << (r - reg::exec_lo)))) reject();
                next.set(r, bits);
            }
        }
        for (int k = 0; k < in->ndst; ++k) {
            const auto& d = in->dst[k];
            for (unsigned j = 2; j < d.width && d.enc + j < 128; ++j) {
                if (d.enc + j >= reg::exec_lo) reject();
                next.set(d.enc + j, 0);
            }
        }
        st.vacant_zero = next;
    }
    // Save EXEC, combine it with the source, and set SCC from the new mask.
    void saveexec(int kind) {
        const Operand &d = in->dst[0], &a = in->src[0];
        if (!wave) {
            // A raster invocation cannot reconstruct the other occupied quads of the console wave.
            if ((kind == 1 || kind == 4 || kind == 9) && a.enc == reg::neg_first && !(g.stage == HwStage::PS && full_restore > in_index))
                cross_lane(std::string(gfx10::name(in->op)) + " whole-wave section: packing independence is unproven");
            Val x = mask_bit(a);
            Val t = btmp();
            S(Opc::BCopy, t, exec());
            // EXEC is written by one statement of these kinds (the structurizer reads the form)
            switch (kind) {
                case 0: S(Opc::BAnd, exec(), x, t); break;
                case 1: S(Opc::BOr, exec(), x, t); break;
                case 2: S(Opc::BAndNot, exec(), x, t); break;
                case 3: S(Opc::BXor, exec(), x, t); break;
                case 4: S(Opc::BOrNot, exec(), x, t); break;
                case 8: S(Opc::BAndNot, exec(), t, x); break;
                case 9: S(Opc::BOrNot, exec(), t, x); break;
                default: {
                    Val q = btmp();
                    S(kind == 5 ? Opc::BAnd : kind == 6 ? Opc::BOr : Opc::BXor, q, x, t);
                    S(Opc::BNot, exec(), q);
                }
            }
            S(Opc::BCopy, def_mask_bit(d), t);
        } else {
            for (uint32_t i = 0; i < W / 32; i++) {
                Val x = use32(a, i);
                Val t = tmp(), e = Val::s(reg::exec_lo + i), n = tmp(), q = tmp();
                S(Opc::Copy, t, e);
                switch (kind) {
                    case 0: S(Opc::And, e, x, t); break;
                    case 1: S(Opc::Or, e, x, t); break;
                    case 2: S(Opc::Not, n, t), S(Opc::And, e, x, n); break;
                    case 3: S(Opc::Xor, e, x, t); break;
                    case 4: S(Opc::Not, n, t), S(Opc::Or, e, x, n); break;
                    case 5: S(Opc::And, q, x, t), S(Opc::Not, e, q); break;
                    case 6: S(Opc::Or, q, x, t), S(Opc::Not, e, q); break;
                    case 7: S(Opc::Xor, q, x, t), S(Opc::Not, e, q); break;
                    case 8: S(Opc::Not, n, x), S(Opc::And, e, n, t); break;
                    default: S(Opc::Not, n, x), S(Opc::Or, e, n, t); break;
                }
                S(Opc::Copy, def32(d, i), t);
            }
            invalidate_mask_high(d);
        }
        if (!wave && g.stage == HwStage::PS && full_restore > in_index) {
            S(Opc::BCopy, Val::scc(), Val::bimm(true));
            st.scc_known = true;
        } else exec_nonzero_to_scc();
    }

    bool compare(const char* n) {
        bool x = starts(n, "v_cmpx_");
        if (!starts(n, "v_cmp_") && !x) return false;
        const char* c = n + (x ? 7 : 6);
        const char* ty = strrchr(n, '_') + 1;
        std::string cc(c, strrchr(n, '_') - c);
        Opc op;
        if (cc == "class" && (!strcmp(ty, "f32") || !strcmp(ty, "f16"))) {
            // the ACO cooker also tests single bits with it (a constant NaN against a mask)
            if (in->vop3 && in->opsel) refuse(std::string(n) + " of a high half");
            op = ty[1] == '1' ? Opc::CmpClass16 : Opc::CmpClass32;
        } else if (!strcmp(ty, "f32")) {
            static const std::map<std::string, Opc> m = {
                {"lt", Opc::FCmpLt}, {"eq", Opc::FCmpEq}, {"le", Opc::FCmpLe}, {"gt", Opc::FCmpGt}, {"lg", Opc::FCmpLg},
                {"ge", Opc::FCmpGe}, {"o", Opc::FCmpO}, {"u", Opc::FCmpU}, {"nge", Opc::FCmpNge}, {"nlg", Opc::FCmpNlg},
                {"ngt", Opc::FCmpNgt}, {"nle", Opc::FCmpNle}, {"neq", Opc::FCmpNeq}, {"nlt", Opc::FCmpNlt}};
            auto it = m.find(cc);
            if (it == m.end() && cc != "f" && cc != "tru") refuse(n);
            op = it == m.end() ? Opc::CmpEq : it->second;
        } else if (!strcmp(ty, "u32") || !strcmp(ty, "i32") || !strcmp(ty, "u16") || !strcmp(ty, "i16") || !strcmp(ty, "u64") || !strcmp(ty, "i64")) {
            bool sgn = ty[0] == 'i';
            static const std::map<std::string, std::pair<Opc, Opc>> m = {
                {"lt", {Opc::CmpLtU, Opc::CmpLtS}}, {"eq", {Opc::CmpEq, Opc::CmpEq}}, {"le", {Opc::CmpLeU, Opc::CmpLeS}},
                {"gt", {Opc::CmpGtU, Opc::CmpGtS}}, {"ne", {Opc::CmpNe, Opc::CmpNe}}, {"ge", {Opc::CmpGeU, Opc::CmpGeS}}};
            auto it = m.find(cc);
            if (it == m.end() && cc != "f" && cc != "tru") refuse(n);
            op = it == m.end() ? Opc::CmpEq : sgn ? it->second.second : it->second.first;
        } else if (!strcmp(ty, "f16")) {
            static const std::map<std::string, Opc> m = {
                {"lt", Opc::FCmpLt}, {"eq", Opc::FCmpEq}, {"le", Opc::FCmpLe}, {"gt", Opc::FCmpGt}, {"lg", Opc::FCmpLg},
                {"ge", Opc::FCmpGe}, {"o", Opc::FCmpO}, {"u", Opc::FCmpU}, {"nge", Opc::FCmpNge}, {"nlg", Opc::FCmpNlg},
                {"ngt", Opc::FCmpNgt}, {"nle", Opc::FCmpNle}, {"neq", Opc::FCmpNeq}, {"nlt", Opc::FCmpNlt}};
            auto it = m.find(cc);
            if (it == m.end() && cc != "f" && cc != "tru") refuse(n);
            op = it == m.end() ? Opc::CmpEq : it->second;
        } else {
            refuse(n);
        }
        // forms: 0 32-bit, 1 one 16-bit half (f16 as float, i16 sign-extended), 2 64-bit integers, 3 constant (f / tru)
        int form = (cc == "f" || cc == "tru") ? 3 : cc == "class" ? 0 : ty[1] == '1' ? 1 : ty[1] == '6' ? 2 : 0;
        if (form && form != 3 && (in->has_dpp || (form == 2 && in->has_sdwa))) refuse(std::string(n) + " with SDWA/DPP");
        // A compare yields 0 for lanes outside EXEC; v_cmpx (GFX10) narrows EXEC to the lanes that pass.
        bool to_exec = x || in->dst[0].enc == reg::exec_lo;
        Val snap[2][2];
        if (wave) {
            const Operand& d = in->dst[0];
            // Every lane sees the instruction's original scalar operands. Copy overlapping dwords before clearing
            // the result mask or narrowing EXEC. Apply modifiers and sub-dword selection to the copy in the lane loop.
            if (form != 3) {
                for (int k = 0; k < in->nsrc && k < 2; k++) {
                    const Operand& src = in->src[k];
                    if (src.enc > reg::vcc_hi && src.enc != reg::exec_lo && src.enc != reg::exec_hi) continue;
                    uint32_t words = form == 2 ? 2 : 1;
                    if (src.enc + words <= d.enc || src.enc >= d.enc + W / 32u) continue;
                    for (uint32_t word = 0; word < words; word++) {
                        Val v = use32(src, word), t = tmp();
                        snap[k][word] = t;
                        snap[k][word].neg = v.neg, snap[k][word].abs = v.abs;
                        v.neg = v.abs = false;
                        S(Opc::Copy, t, v);
                    }
                }
            }
            if (!to_exec) {
                Val m = def_mask_bit(d);
                for (uint32_t k = 0; k < W / 32; k++) S(Opc::Copy, Val::s(m.n + k), Val::imm(0));
            }
        }
        // v_cmpx (or a compare into EXEC) in DPP form without fi reads the source lane's EXEC bit while the wave model's
        // lane loop writes EXEC lane by lane: lane l would see bits lanes below it had already changed (translator 62)
        if (wave && to_exec && in->has_dpp && !in->dpp_fi) refuse(std::string(n) + " into EXEC in DPP form without fi");
        prepare_dpp();
        Val r = btmp();
        if (form == 3) {
            L(cc == "tru" ? Opc::CmpEq : Opc::CmpNe, r, Val::imm(0), Val::imm(0));
        } else if (form == 2) {
            // 64-bit: the high dwords decide unless equal, then the low dwords (unsigned)
            auto word = [&](int k, int i) { return snap[k][i].none() ? use32(in->src[k], i) : snap[k][i]; };
            Val al = word(0, 0), ah = word(0, 1), bl = word(1, 0), bh = word(1, 1);
            bool sg = ty[0] == 'i';
            Val e1 = btmp(), e2 = btmp();
            L(Opc::CmpEq, e1, al, bl), L(Opc::CmpEq, e2, ah, bh);
            if (cc == "eq" || cc == "ne") {
                if (cc == "eq") L(Opc::BAnd, r, e1, e2);
                else {
                    Val q = btmp();
                    L(Opc::BAnd, q, e1, e2), L(Opc::BNot, r, q);
                }
            } else {
                bool less = cc == "lt" || cc == "ge";  // ge = not lt, le = not gt
                Val h = btmp(), l = btmp(), t = btmp(), q = btmp();
                if (less) L(sg ? Opc::CmpLtS : Opc::CmpLtU, h, ah, bh), L(Opc::CmpLtU, l, al, bl);
                else L(sg ? Opc::CmpGtS : Opc::CmpGtU, h, ah, bh), L(Opc::CmpGtU, l, al, bl);
                L(Opc::BAnd, t, e2, l);
                if (cc == "lt" || cc == "gt") L(Opc::BOr, r, h, t);
                else L(Opc::BOr, q, h, t), L(Opc::BNot, r, q);
            }
        } else if (form == 1) {
            bool fl = ty[0] == 'f', sg = ty[0] == 'i';
            Val a = half_src(0, vsrc(0, snap[0][0]), fl, sg), b = half_src(1, vsrc(1, snap[1][0]), fl, sg);
            L(op, r, a, b);
        } else {
            Val a = vsrc(0, snap[0][0]), b = vsrc(1, snap[1][0]);
            if ((op == Opc::CmpClass16 || op == Opc::CmpClass32) && (a.neg || a.abs)) {
                // the class of the modified value: abs clears and neg flips the sign bit of the raw bits
                uint32_t sign = op == Opc::CmpClass16 ? 0x8000u : 0x80000000u;
                bool ab = a.abs, ng = a.neg;
                a.abs = a.neg = false;
                if (ab) {
                    Val t2 = tmp();
                    L(Opc::And, t2, a, Val::imm(~sign));
                    a = t2;
                }
                if (ng) {
                    Val t3 = tmp();
                    L(Opc::Xor, t3, a, Val::imm(sign));
                    a = t3;
                }
            }
            L(op, r, a, b);
        }
        if (!wave) S(Opc::BAnd, to_exec ? exec() : def_mask_bit(in->dst[0]), exec(), r);
        else L(Opc::BCopy, to_exec ? exec() : Val::m(in->dst[0].enc), r);
        return true;
    }

    // ---- memory ----
    // s_load from the table of spilled user data: each dword is the user dword 16 + offset / 4, and becomes what
    // that dword would have been in a register (a root constant's value, a root descriptor's or table's address).
    void spill_load() {
        const Operand& d = in->dst[0];
        if (in->soffset.enc != reg::null) refuse("load of spilled user data with a register offset");
        uint32_t off = (uint32_t)in->imm;
        if (off % 4) refuse("load of spilled user data at an offset that is not a whole dword");
        if (g.offline_gfx && g.stage == HwStage::VS && g.vb_table_offset && off >= g.vb_table_offset) {
            // the vertex buffer descriptors after the spilled user data
            if ((off - g.vb_table_offset) % 16 || d.width != 4) refuse("vertex buffer descriptor load that is not one whole slot");
            int res = resource(0, 0, kVertexSlot, (off - g.vb_table_offset) / 16);
            for (int i = 0; i < 4; i++) set_desc(d.enc + i, res, i, 4);
            return;
        }
        for (int i = 0; i < d.width; i++) {
            uint32_t u = g.spill_base + off / 4 + (uint32_t)i;
            const RootLayout* rl = nullptr;
            for (auto& x : g.root_layout)
                if (x.root_type != 4 && u >= x.user_dword && u < x.user_dword + x.num_user_regs) rl = &x;
            if (!rl) {  // padding of a wider load: unknown, refused only where it is read
                if (d.enc + i <= 105) st.s[d.enc + i] = {View::Undef, -2};
                continue;
            }
            if (rl->root_type == 0) {
                int res = resource(2, rl->root_slot, 0, 0);
                auto& st0 = S(Opc::CbLoad, def32(d, i), Val::imm(0));
                st0.imm = 4 * (u - rl->user_dword), st0.res = res;
            } else if (d.enc + i <= 105) {
                st.s[d.enc + i] = {View::Ptr, (int16_t)rl->user_dword};
                st.s[d.enc + i].ptr_half = uint8_t(u - rl->user_dword < 2 ? u - rl->user_dword : 0xff);
            }
        }
    }
    // The user dword whose entry value register r holds while nothing describes it (offline programs: s_mov copies
    // keep it, s_mov_b32 above), or -1
    int user_dword_of(uint32_t r) const {
        uint32_t user_sgprs = g.stage == HwStage::CS ? (g.pgm_rsrc2 >> 1 & 0x1f) : g.top_user_dword;
        if (r > 105 || st.s[r].v != View::Undef) return -1;
        if (st.s[r].res == -2) return -1;
        uint32_t u = st.s[r].res >= 0 ? (uint32_t)st.s[r].res : r;
        return u < user_sgprs ? (int)u : -1;
    }
    // Keep the address calculation local to one block. Only the descriptor load can consume the address;
    // other uses of either dword still need the console GPU virtual address, which the host does not have.
    const Inst* heap_sum_high = nullptr;
    const Inst* heap_sum_load = nullptr;
    RegView heap_sum_base;
    Val heap_sum_offset;
    std::bitset<108> direct_heap_bases;  // entry user dwords corroborated by a register-offset heap load

    static bool is_zero(const Operand& o) { return o.is_const() && o.const_bits() == 0; }

    bool heap_address_add() {
        if (in == heap_sum_high) {
            st.s[in->dst[0].enc] = {View::HeapAddress};
            // 0 + the one-bit carry from the low add cannot produce a carry of its own.
            scc_set(Opc::CmpNe, Val::imm(0), Val::imm(0));
            return true;
        }
        if (in->op != Op::s_add_u32 || in->dst[0].enc > 104 || in_index + 2 >= insts.size()) return false;
        const Inst& hi = insts[in_index + 1];
        const Inst& load = insts[in_index + 2];
        unsigned lo = in->dst[0].enc;
        if (hi.dst[0].enc != lo + 1 || leaders.count(hi.offset) || leaders.count(load.offset)) return false;
        bool explicit_carry = hi.op == Op::s_add_u32 &&
                              ((is_zero(hi.src[0]) && hi.src[1].enc == reg::scc) || (hi.src[0].enc == reg::scc && is_zero(hi.src[1])));
        bool implicit_carry = hi.op == Op::s_addc_u32 && is_zero(hi.src[0]) && is_zero(hi.src[1]);
        if ((!explicit_carry && !implicit_carry) || (load.op != Op::s_load_dwordx4 && load.op != Op::s_load_dwordx8) ||
            load.rsrc.enc != lo || load.soffset.enc != reg::null || load.imm != 0) return false;

        for (int i = 0; i < 2; i++) {
            unsigned r = in->src[i].enc;
            if (r > 105) continue;
            RegView base = st.s[r];
            if (base.v == View::Ptr) {
                auto heap = std::find_if(g.root_layout.begin(), g.root_layout.end(), [&](const RootLayout& root) {
                    return root.user_dword == (uint32_t)base.res && root.num_user_regs == 1 &&
                           (root.root_type == 5 || root.root_type == 6);
                });
                if (heap == g.root_layout.end()) continue;
            } else {
                int user = user_dword_of(r);
                // A synthesized root-constant range can extend over the heap argument. Only reinterpret
                // such a dword after the existing register-offset path has used that same entry value.
                if (base.v == View::Data && base.idx == -2 && base.res >= 0 && direct_heap_bases[base.res]) user = base.res;
                if (!g.offline || user < 0) continue;
                // Offline metadata can omit the heap root argument. Require the compiler's waterfall idiom
                // before applying the same unnamed-user-dword rule as a register-offset descriptor load.
                if (in_index < 2 || in->src[1 - i].enc > 105) continue;
                const Inst& compare = insts[in_index - 1];
                const Inst& first = insts[in_index - 2];
                if (leaders.count(compare.offset) || leaders.count(in->offset) || first.op != Op::v_readfirstlane_b32 ||
                    first.dst[0].enc != in->src[1 - i].enc ||
                    (compare.op != Op::v_cmpx_eq_i32 && compare.op != Op::v_cmpx_eq_u32) ||
                    compare.dst[0].enc != reg::exec_lo || compare.src[0].enc != first.dst[0].enc ||
                    compare.src[1].enc != first.src[0].enc) continue;
                base.res = (int16_t)user;
                base.v = View::Undef;
            }
            Val offset = use32(in->src[1 - i]);
            // Snapshot the byte offset before either address dword or the load result overwrites it.
            heap_sum_offset = tmp();
            S(Opc::Copy, heap_sum_offset, offset);
            heap_sum_base = base;
            heap_sum_high = &hi;
            heap_sum_load = &load;
            set_data(lo);
            st.s[lo] = {View::HeapAddress};
            st.scc_known = false;
            return true;
        }
        return false;
    }

    static int32_t smem_displacement(const Inst& i) {
        return (i.imm ^ 0x100000) - 0x100000;
    }

    // Search only the current block. Stride and control flags can be known even
    // when the address and byte count were read from memory. Follow only moves
    // and masks whose demanded bits survive exactly.
    bool fixed_scalar_bits(unsigned r, uint32_t mask, uint32_t bits) const {
        if (st.s[r].known) return (st.s[r].value & mask) == bits;
        for (size_t k = in_index; k > 0 && !leaders.count(insts[k].offset);) {
            const Inst& i = insts[--k];
            for (unsigned j = 0; j < i.ndst; ++j) {
                const Operand& d = i.dst[j];
                if (r < d.enc || r >= d.enc + d.width) continue;
                if (d.width != 1) return false;
                const Operand* source = &i.src[0];
                if (i.op == Op::s_and_b32 || i.op == Op::s_or_b32) {
                    const bool is_and = i.op == Op::s_and_b32;
                    const Operand* constant = &i.src[1];
                    if (!constant->is_const()) std::swap(source, constant);
                    if (!constant->is_const()) return false;
                    uint32_t forced = mask & (is_and ? ~constant->const_bits() : constant->const_bits());
                    if ((bits & forced) != (is_and ? 0u : forced)) return false;
                    mask &= ~forced;
                    bits &= mask;
                    if (!mask) return true;
                } else if (i.op == Op::s_movk_i32) {
                    return (uint32_t(i.imm) & mask) == bits;
                } else if (i.op != Op::s_mov_b32) {
                    return false;
                }
                if (source->is_const()) return (source->const_bits() & mask) == bits;
                if (source->enc > 105) return false;
                r = source->enc;
                break;
            }
        }
        return false;
    }

    bool computed_buffer_data() const {
        const unsigned r = in->rsrc.enc;
        return r <= 102 && st.s[r].v == View::Data;
    }

    // A four-word numerical operand is not a host view. The supported scalar
    // shape has byte bounds (zero stride); SMEM ignores V# word three.
    void prove_computed_buffer(bool scalar) {
        const unsigned r = in->rsrc.enc;
        if (st.s[r+1].v != View::Data || st.s[r+2].v != View::Data ||
            !fixed_scalar_bits(r+1, scalar ? 0x3fff0000u : 0xbfff0000u, 0))
            refuse("computed buffer descriptor without a proven linear byte range");
        if (!scalar && (st.s[r+3].v != View::Data || !fixed_scalar_bits(r+3, ~0u, 0x31016facu) ||
                        !fixed_scalar_bits(r, 3, 0)))
            refuse("computed vector buffer descriptor without proven raw controls and base alignment");
    }

    void scalar_address_load(bool buffer = false) {
        const Operand& d = in->dst[0];
        // VCC_LO/HI can hold numeric dwords. def32 tracks their data view until a mask write.
        if (d.enc + d.width > reg::vcc_hi + 1) refuse("raw s_load destination extends beyond SGPRs and VCC");
        Val lo = use32(in->rsrc), hi = use32(in->rsrc, 1), offset = use32(in->soffset), limit;
        if (buffer) {
            if (smem_displacement(*in) < 0) refuse("computed scalar buffer read with a negative immediate offset");
            prove_computed_buffer(true);
            limit = use32(in->rsrc, 2);
        }
        auto& s = S(Opc::ScalarAddressLoad, {}, lo, hi, offset);
        s.imm = smem_displacement(*in);
        s.d = limit;
        for (unsigned k = 0; k < d.width; ++k) s.x.push_back(def32(d, k));
        f.global_window = true;
    }

    void smem() {
        const char* n = gfx10::name(in->op);
        const Operand& d = in->dst[0];
        if (starts(n, "s_load_dword")) {
            const bool heap_sum = in == heap_sum_load;
            // VCC is also an ordinary pair of scalar registers. Only a proven
            // numerical pair can take the existing raw-address path; a mask,
            // descriptor, missing definition or metadata-named descriptor
            // load must not be interpreted as a title virtual address.
            if (!heap_sum && in->rsrc.enc == reg::vcc_lo &&
                st.s[reg::vcc_lo].v == View::Data && st.s[reg::vcc_hi].v == View::Data &&
                !st.s[reg::vcc_lo].umask && !st.s[reg::vcc_hi].umask &&
                !partial_reg(st, reg::vcc_lo) && !partial_reg(st, reg::vcc_hi) &&
                std::none_of(g.loads.begin(), g.loads.end(), [&](const DescriptorLoad& load) {
                    return load.code_offset == in->offset;
                }))
                return scalar_address_load();
            // VCC is an ordinary pair of scalar dwords when the program
            // restores a spilled table argument into it. Require the
            // rootfar pointer-half marks, not merely a pointer-shaped low
            // word. Some table arguments occupy one user dword: their
            // explicitly constructed high word must be exactly zero.
            bool vcc_table = false;
            if (!heap_sum && in->rsrc.enc == reg::vcc_lo && in->rsrc.width == 2 && in->soffset.enc == reg::null &&
                !partial_reg(st,reg::vcc_lo) && !partial_reg(st,reg::vcc_hi)) {
                const auto& lo=st.s[reg::vcc_lo]; const auto& hi=st.s[reg::vcc_hi];
                if (lo.v==View::Ptr && lo.res>=0 && lo.ptr_half==0 && !lo.ptr_edited) {
                    for (const auto& rl:g.root_layout) if (rl.root_type==3 && rl.user_dword==uint32_t(lo.res)) {
                        vcc_table = (rl.num_user_regs==2 && hi.v==View::Ptr && hi.res==lo.res && hi.ptr_half==1 && !hi.ptr_edited) ||
                                    (rl.num_user_regs==1 && hi.v==View::Data && hi.known && hi.value==0 && !hi.umask);
                    }
                }
            }
            if (vcc_table) f.vcc_table_pointer = true;
            const RegView base = heap_sum ? heap_sum_base : st.s[in->rsrc.enc <= 105 || vcc_table ? in->rsrc.enc : 0];
            const Val byte_offset = heap_sum ? heap_sum_offset : Val{};
            if (heap_sum) heap_sum_high = heap_sum_load = nullptr;
            const bool register_offset = heap_sum || in->soffset.enc != reg::null;
            if (!heap_sum && base.v == View::PcLow) {
                uint32_t off = 0;
                if (in->rsrc.enc > 104 || st.s[in->rsrc.enc+1].v != View::PcHigh ||
                    st.s[in->rsrc.enc+1].idx != base.idx || (register_offset && !known_value(in->soffset, off)))
                    refuse("s_getpc_b64 scalar table load without a proven address");
                int64_t delta = int64_t(off & ~3u) + (smem_displacement(*in) & ~3);
                uint64_t at = (base.value & ~3u) + delta;
                if (delta < 0 || at > g.code.size() || d.width * 4u > g.code.size() - at || d.enc + d.width > 106)
                    refuse("s_getpc_b64 scalar table load outside program bytes or SGPRs");
                for (unsigned k = 0; k < d.width; ++k) {
                    uint32_t bits;
                    memcpy(&bits, g.code.data() + at + 4*k, 4);
                    S(Opc::Copy, def32(d, k), Val::imm(bits));
                    st.s[d.enc+k].known = true; st.s[d.enc+k].value = bits;
                }
                return;
            }
            if (in->rsrc.enc <= 105 && base.v == View::Ptr && base.res == kSpillTable) return spill_load();
            if (in->rsrc.enc <= 105 && base.v == View::Ptr && base.res == kVertexTable) {
                // the vertex buffer descriptor of input slot offset / 16 (the driver's table, 4 dwords per slot)
                if (in->soffset.enc != reg::null || in->imm % 16 || d.width != 4) refuse("vertex buffer descriptor load that is not one whole slot");
                int res = resource(0, 0, kVertexSlot, (uint32_t)in->imm / 16);
                for (int i = 0; i < 4; i++) set_desc(d.enc + i, res, i, 4);
                return;
            }
            const DescriptorLoad* named = nullptr;
            for (auto& l : g.loads)
                if (l.code_offset == in->offset) named = &l;
            // Offline programs have no root layout, and their used-resource entries do not list the descriptor heaps:
            // a user dword no entry names that the code loads a descriptor through (the stage metadata names the load)
            // is the heap's base address (README.md, 2b).
            RootLayout synth{};
            const RootLayout* heap = nullptr;
            uint32_t user_sgprs = g.stage == HwStage::CS ? (g.pgm_rsrc2 >> 1 & 0x1f) : g.top_user_dword;
            // (the synthesized root layout lets root constants run to the next argument, so the heap pointer can sit
            // in what looks like a root constant's last dwords)
            bool rc = false;
            for (auto& r : f.root_consts) rc = rc || r.sreg == in->rsrc.enc;
            rc = rc || (base.v == View::Data && base.idx == -2);  // a copy of a root-constant dword
            int ud = heap_sum ? base.res : in->rsrc.enc <= 105 ? user_dword_of(in->rsrc.enc) : -1;
            if (g.offline && in->rsrc.enc <= 105 && ((base.v == View::Undef && ud >= 0) || (base.v == View::Data && rc && !base.known && in->rsrc.enc < user_sgprs)) &&
                named && named->resource_kind != 13) {
                synth.root_type = named->resource_class == 3 ? 6 : 5, synth.user_dword = (uint8_t)(ud >= 0 ? ud : in->rsrc.enc), synth.root_slot = 0xff;
                heap = &synth;
            }
            if (!heap && g.offline && in->rsrc.enc <= 105 &&
                ((base.v == View::Undef && ud >= 0) || (base.v == View::Data && rc && !base.known)) && (d.width == 4 || d.width == 8)) {
                // no name: which heap shows in the load (8 dwords: an image; 16-byte steps: samplers) or in the use
                uint32_t off = (uint32_t)in->imm;
                const RegView& high = st.s[in->rsrc.enc + 1];
                if (!heap_sum && register_offset && base.v == View::Data && base.idx == -2 && base.res >= 0 &&
                    high.v == View::Data && high.known && high.value == 0) direct_heap_bases.set(base.res);
                uint8_t kind = d.width == 8 ? 5 : (off % 32 == 16) ? 6 : 0xfd;
                if (heap_kind.count(in->offset)) kind = heap_kind[in->offset];
                heap_reload_check(d);
                Val idx = Val::d(d.enc);
                if (heap_sum) {
                    S(Opc::Copy, idx, byte_offset);
                } else if (!register_offset) {
                    S(Opc::Copy, idx, Val::imm(off));
                } else {
                    Val o = use32(in->soffset);
                    S(Opc::Add, idx, o, Val::imm(off));
                }
                if (kind == 7) {
                    // two neighbouring samplers in one 8-dword load (desc_of): samplers i and i + 1 of the sampler heap
                    // in s[d:d+3] and s[d+4:d+7], each with the index variable of its first register (byte offsets,
                    // the second 16 bytes on), as two 4-dword loads into those registers would be (proof: tests/gfx/heapsamp2)
                    if (d.width != 8 || off % 16) refuse("two samplers in one load at an offset that is not a whole sampler");
                    Operand d2 = d;
                    d2.enc = (uint16_t)(d.enc + 4), d2.width = 4;
                    heap_reload_check(d2);
                    S(Opc::Add, Val::d(d2.enc), idx, Val::imm(16));
                    for (uint32_t h = 0; h < 2; h++) {
                        uint32_t r0 = d.enc + 4 * h;
                        int res = resource(3, 0xff, 6, r0);
                        auto& r = f.resources[res];
                        r.load_offset = in->offset, r.heap_shift = 4, r.kind = 14;
                        for (uint32_t i = 0; i < 4; i++) set_desc(r0 + i, res, i, 4, (int32_t)r0);
                    }
                    return;
                }
                if (d.width == 4 && (kind == 5 || kind == 0xfd) && !heap_sum && lower_heap_image_width(d, idx)) return;
                uint32_t key = d.enc | (uint32_t)(d.width == 8 ? heap_view_hint(d.enc) : kind != 6 ? heap_buffer_hint(d.enc) : 0) << 8;
                int res = resource(kind == 6 ? 3 : kind == 5 ? 0 : 0xff, 0xff, kind, key);
                auto& r = f.resources[res];
                r.load_offset = in->offset;
                r.heap_shift = kind == 6 ? 4 : 5;
                if (kind == 6) r.kind = 14;
                for (int i = 0; i < d.width; i++) set_desc(d.enc + i, res, i, d.width, (int32_t)d.enc);
                return;
            }
            if (!heap && !named && in->rsrc.enc <= 104 && base.v == View::Data && st.s[in->rsrc.enc + 1].v == View::Data)
                return scalar_address_load();
            if (!heap && ((in->rsrc.enc > 105 && !vcc_table) || base.v != View::Ptr || base.res < 0))
                refuse(sfmt("s_load through s%u, which holds %s (global table, spilled user data or computed address)", in->rsrc.enc,
                            in->rsrc.enc <= 105 ? view_name(base.v) : "a special register"));
            const RootLayout* table = nullptr;
            const RootLayout* rootdesc = nullptr;
            for (auto& rl : g.root_layout)
                if (!heap && rl.user_dword == (uint32_t)base.res) {
                    if (rl.root_type == 3) table = &rl;
                    if (rl.root_type == 1) rootdesc = &rl;
                    if (rl.root_type == 5 || rl.root_type == 6) heap = &rl;
                }
            uint32_t off = (uint32_t)in->imm;
            if (heap) {
                // SM 6.6 dynamic resources: the root layout passes the heap's base address; the code adds the byte
                // offset of descriptor i (resources 32 bytes apart, samplers 16). Host: ResourceDescriptorHeap[i] /
                // SamplerDescriptorHeap[i], the title's heap order kept (README.md, "Binding rule").
                bool samplers = heap->root_type == 6;
                uint32_t stride = samplers ? 16 : 32;
                if ((samplers && d.width != 4) || (!samplers && d.width != 4 && d.width != 8)) refuse("partial load of a descriptor from the heap");
                if (off % stride) refuse("heap descriptor load at an offset that is not a whole descriptor");
                // The index variable and the resource are keyed by the destination register, so that the same
                // descriptor loaded on two paths (the compiler does that) is one value where the paths join.
                heap_reload_check(d);
                Val idx = Val::d(d.enc);
                if (!register_offset) {
                    S(Opc::Copy, idx, Val::imm(off / stride));
                } else {
                    Val o = byte_offset;
                    if (!heap_sum) {
                        o = tmp();
                        S(Opc::Add, o, use32(in->soffset), Val::imm(off));
                    }
                    S(Opc::LShr, idx, o, Val::imm(samplers ? 4 : 5));
                }
                uint8_t cls = samplers ? 3 : named ? named->resource_class : 0;
                // ... and by the kind the compiler's record names for the load: the compiler reuses the registers of a
                // dead view for the next one (a 2D texture in s[72:79], later a 2D array there), which is then a
                // resource of its own; paths that join with different kinds meet as different things (refused there).
                // Proof: tests/mesh/heapreuse.
                uint8_t vk = named ? named->resource_kind : d.width == 8 ? heap_view_hint(d.enc) : samplers ? 0 : heap_buffer_hint(d.enc);
                uint32_t key = d.enc | (!samplers ? (uint32_t)vk << 8 : 0u);
                int res = resource(cls, heap->root_slot, (uint8_t)heap->root_type, key);
                if (named && !f.resources[res].kind && named->resource_kind != 14) f.resources[res].kind = named->resource_kind;
                // a structured buffer of the heap: its element size is in the view, not in the program
                if (f.resources[res].kind == 12) refuse("structured buffer taken from the resource heap (element size unknown)");
                if (samplers) f.resources[res].kind = 14;
                for (int i = 0; i < d.width; i++) set_desc(d.enc + i, res, i, d.width, (int32_t)d.enc);
                return;
            }
            bool computed_image = false;
            if (in->soffset.enc != reg::null) {
                // An SGPR can hold the byte offset of a fixed table entry. Use the
                // compiler's UAV record for that slot and the usual per-dispatch
                // format check. A directly indexed heap has no such table record.
                uint32_t fixed = 0;
                if (heap_sum || !table || named || g.stage != HwStage::CS || wave ||
                    (d.width != 4 && d.width != 8) || !known_value(in->soffset, fixed))
                    refuse("s_load with a register offset (dynamically indexed descriptor)");
                if (d.width == 4 && in->imm) refuse("s_load with a register offset (dynamically indexed descriptor)");
                const int64_t address = int64_t(fixed) + smem_displacement(*in);
                if (address < 0 || address % 32 || address / 32 >= 4096)
                    refuse("s_load with a register offset (dynamically indexed descriptor)");
                off = uint32_t(address);
                const UsedResource* u = used_at(base.res, off / 4);
                if (d.width == 8) {
                    if (!g.offline || !u || u->descriptor_dwords != 8 || cls_of_used(u->resource_type) > 1)
                        refuse("computed image descriptor without a fixed image table record");
                    computed_image = true;
                } else if (!u || u->resource_type != 3 || u->descriptor_dwords != 4) {
                    refuse("register-indexed store descriptor without a fixed buffer UAV table record");
                }
            }
            if (table && !named && d.width > 8 && off % 32 == 0) {
                // several descriptors in one load (the ACO cooker merges neighbouring ones): one per 32 bytes, each
                // as the used-resource table says (4 dwords for buffers, 8 for images); the rest of a slot unknown
                for (uint32_t j = 0; j * 8 < d.width; j++) {
                    const UsedResource* u = used_at(base.res, off / 4 + 8 * j);
                    for (uint32_t k = 0; k < 8 && 8 * j + k < d.width; k++) st.s[d.enc + 8 * j + k] = {View::Undef, -2};
                    if (!u) continue;
                    uint8_t cls = cls_of_used(u->resource_type);
                    if (cls == 3) refuse("sampler in a merged descriptor load");
                    int res = resource(cls, table->root_slot, 3, off / 32 + j);
                    auto& r = f.resources[res];
                    r.stride = u->stride;
                    if (!r.kind && cls == 2) r.kind = 13;
                    for (uint32_t k = 0; k < u->descriptor_dwords && 8 * j + k < d.width; k++) set_desc(d.enc + 8 * j + k, res, k, u->descriptor_dwords);
                }
                return;
            }
            if (table) {
                const UsedResource* u = used_at(base.res, off / 4);
                if (!u && !named) refuse("descriptor load that neither the used-resource table nor the compiler's list explains");
                uint8_t cls = named ? named->resource_class : cls_of_used(u->resource_type);
                // descriptors of a table: 32 bytes apart, samplers 16 (proven by own programs: README.md)
                uint32_t stride = cls == 3 ? 16 : 32;
                if (off % stride || (cls == 3 ? d.width != 4 : (d.width != 4 && d.width != 8))) refuse("partial load of a descriptor from a table");
                int res = resource(cls, table->root_slot, 3, off / stride);
                if (cls == 3) f.resources[res].kind = 14;
                auto& r = f.resources[res];
                if (named && !r.kind) r.kind = named->resource_kind;
                if (u) r.stride = u->stride;
                r.computed_image |= computed_image;
                if (!r.kind && cls == 2) r.kind = 13;
                for (int i = 0; i < d.width; i++) set_desc(d.enc + i, res, i, d.width);
                return;
            }
            if (rootdesc) {
                // plain scalar loads from a root descriptor's buffer
                uint8_t cls = 2;
                for (auto& u : g.used)
                    if (u.root_type == 1 && u.root_slot == rootdesc->root_slot) cls = cls_of_used(u.resource_type);
                if (cls != 2) refuse("s_load from a root SRV/UAV address");
                int res = resource(2, rootdesc->root_slot, 1, 0);
                f.resources[res].kind = 13;
                for (int i = 0; i < d.width; i++) {
                    auto& s = S(Opc::CbLoad, def32(d, i), Val::imm(0));
                    s.imm = off + 4 * i, s.res = res;
                    if (f.resources[res].cb_bytes < s.imm + 4) f.resources[res].cb_bytes = s.imm + 4;
                }
                return;
            }
            refuse("s_load through a pointer the root layout does not describe as a table or root descriptor");
        }
        if (starts(n, "s_buffer_load_dword")) {
            if (st.s[in->rsrc.enc].v == View::PcLow) return program_buffer_load(true);
            if (computed_buffer_data()) return scalar_address_load(true);
            int res = desc_of(in->rsrc);
            auto& r = f.resources[res];
            Val off = Val::imm(0);
            if (in->soffset.enc != reg::null) off = use32(in->soffset);
            std::vector<Val> t;
            for (int i = 0; i < d.width; i++) {
                t.push_back(tmp());
                if (r.cls == 2) {
                    auto& s = S(Opc::CbLoad, t.back(), off);
                    s.imm = (uint32_t)in->imm + 4 * i, s.res = res;
                    if (off.k == VK::Imm && r.cb_bytes < s.imm + 4) r.cb_bytes = s.imm + 4;
                    if (off.k != VK::Imm) r.cb_bytes = 65536;
                } else {
                    // a scalar load from a buffer SRV/UAV: element 0 plus byte offset
                    // (translator 132: a negative immediate is read as before, unsigned; the routed form does not take it)
                    if (r.root_type == 1 && smem_displacement(*in) < 0 && !r.root_far) r.root_far = RootFarAccess;
                    if (!r.kind) r.kind = r.stride > 1 ? 12 : 11;
                    if (r.kind != 11 && r.kind != 12) refuse(sfmt("s_buffer_load from a %s", resource_kind_name(r.kind)));
                    auto& s = S(Opc::BufLoad, t.back(), Val::imm(0), off);
                    s.imm = (uint32_t)in->imm + 4 * i, s.res = res;
                }
            }
            for (int i = 0; i < d.width; i++) S(Opc::Copy, def32(d, i), t[i]);
            return;
        }
        refuse(n);
    }

    // RDNA2 initial wave state. The compute TG_SIZE word has a wave number at bits 20..24;
    // the merged mesh word has one at bits 24..27. Accept reads of only those documented bits.
    bool wave_info_read() {
        const Operand& a = in->src[0];
        if (a.enc > 105) return false;
        const RegView& info = st.s[a.enc];
        const bool compute = info.v == View::TgSize;
        if (!compute && (info.v != View::Ptr || info.res != kWaveInfo)) return false;
        const char* unproven = compute ? "threadgroup information read outside the documented wave-number field"
                                       : "bits of s3 (wave information) other than the wave number";
        if (!in->src[1].is_const() || in->dst[0].enc > 105) refuse(unproven);
        uint32_t k = in->src[1].const_bits();
        // The Scarlett ACO wave64 cook of SV_GroupIndex masks TG_SIZE with
        // 0xfc0 and adds the two mbcnt halves. The masked word is the first
        // thread index in this wave. This is not the generic ordered-append ABI.
        const bool group_base = compute && g.offline && W == 64 && in->op == Op::s_and_b32 && k == 0xfc0;
        const uint32_t first = group_base ? 6 : compute ? 20 : 24;
        const uint32_t bits = group_base ? 6 : compute ? 5 : 4;
        Val w = tmp(), r = tmp();
        S(Opc::WaveId, w);
        if (in->op == Op::s_and_b32) {
            if (k & ~(((1u << bits) - 1u) << first)) refuse(unproven);
            Val sh = tmp();
            S(Opc::Shl, sh, w, Val::imm(first));
            S(Opc::And, r, sh, Val::imm(k));
        } else {
            uint32_t off = k & 31, width = k >> 16 & 0x7f;
            if (in->op != Op::s_bfe_u32 || off < first || off + width > first + bits) refuse(unproven);
            Val sh = tmp();
            S(Opc::LShr, sh, w, Val::imm(off - first));
            S(Opc::And, r, sh, Val::imm((1u << width) - 1u));
        }
        Val d = def32(in->dst[0]);
        S(Opc::Copy, d, r);
        scc_from_nonzero(r);
        f.compute_group_base |= group_base;
        f.compute_wave_number |= compute && !group_base;
        return true;
    }

    // ---- 16-bit math on one half (VOP1/VOP2/VOP3 *_u16 / _i16 / _f16 / _b16) ----
    // Operands: the low half, or with op_sel (three-operand form) the high half; the result goes into the low half
    // (op_sel bit 3: the high half) and the other half of the register keeps its bits.
    // Operand k of a one-half 16-bit instruction, v as read (vsrc): the low half, or with op_sel (VOP3) the high
    // half; f16 as an exact float (inline constants as halves), i16 sign-extended. Modifiers apply to the float.
    Val half_bits(int k, Val v, bool fl) {
        v.neg = v.abs = false;
        if (in->src[k].is_const() && in->src[k].enc != reg::literal && fl && in->src[k].enc >= reg::f_0_5 && in->src[k].enc <= reg::inv_2pi) {
            static const uint16_t f16[9] = {0x3800, 0xb800, 0x3c00, 0xbc00, 0x4000, 0xc000, 0x4400, 0xc400, 0x3118};
            v = Val::imm(f16[in->src[k].enc - reg::f_0_5]);
        }
        Val h = tmp();
        if (in->vop3 && (in->opsel >> k & 1)) L(Opc::LShr, h, v, Val::imm(16));
        else L(Opc::And, h, v, Val::imm(0xffff));
        return h;
    }
    Val half_src(int k, Val v, bool fl, bool sgn) {
        bool ng = v.neg, ab = v.abs;
        Val h = half_bits(k, v, fl);
        if (fl) {
            Val f = tmp();
            L(Opc::F16ToF32, f, h);
            f.neg = ng, f.abs = ab;
            return f;
        }
        if (sgn) {
            Val s1 = tmp(), s2 = tmp();
            L(Opc::Shl, s1, h, Val::imm(16));
            L(Opc::AShr, s2, s1, Val::imm(16));
            return s2;
        }
        return h;
    }
    void extrema3_half() {
        const char* name = gfx10::name(in->op);
        if (!in->vop3 || in->has_dpp || in->has_sdwa || !in->dst[0].is_vgpr())
            refuse(sfmt("%s outside the VOP3A half-select form", name));
        if (in->omod && !g.ieee_mode && !(g.float_mode & 0x80))
            refuse(sfmt("%s with an active FP16 output modifier", name));
        omod_done = in->omod != 0;
        Val operands[3];
        for (int k = 0; k < 3; ++k) {
            Val source = vsrc(k);
            if ((in->opsel & (1u << k)) && in->src[k].is_const())
                refuse(sfmt("%s with a high-half constant operand", name));
            Val bits = half_bits(k, source, true);
            if (source.abs) {
                Val positive = tmp();
                L(Opc::And, positive, bits, Val::imm(0x7fff));
                bits = positive;
            }
            if (source.neg) {
                Val negated = tmp();
                L(Opc::Xor, negated, bits, Val::imm(0x8000));
                bits = negated;
            }
            operands[k] = bits;
        }
        Val result = tmp();
        L(Opc::FExtrema3Half, result, operands[0], operands[1], operands[2]).aux =
            (in->op == Op::v_max3_f16 ? 2u : in->op == Op::v_med3_f16 ? 4u : 0u) | (in->clamp ? 1u : 0u);
        const bool high = (in->opsel & 8) != 0;
        const Val dest = Val::v(in->dst[0].enc - 256);
        if (high) {
            Val shifted = tmp();
            L(Opc::Shl, shifted, result, Val::imm(16));
            result = shifted;
        }
        Val preserved = tmp();
        L(Opc::And, preserved, dest, Val::imm(high ? 0xffffu : 0xffff0000u)).aux = 0x80;
        L(Opc::Or, dest, preserved, result);
    }
    bool half_op() {
        static const char* known[] = {"v_add_u16", "v_sub_u16", "v_subrev_u16", "v_mul_lo_u16", "v_max_u16", "v_min_u16", "v_max_i16", "v_min_i16",
                                      "v_lshlrev_b16", "v_lshrrev_b16", "v_ashrrev_i16", "v_add_f16", "v_sub_f16", "v_subrev_f16", "v_mul_f16",
                                      "v_max_f16", "v_min_f16", "v_fma_f16", "v_fmac_f16", "v_add_nc_u16", "v_sub_nc_u16", "v_add_nc_i16", "v_sub_nc_i16"};
        std::string nm = gfx10::name(in->op);
        bool hit = false;
        for (auto* k : known) hit = hit || nm == k;
        if (!hit) return false;
        if (in->has_dpp) {
            // V_ADD_F16 (RDNA2 ISA, VOP2 DPP16): src0's permuted low half is
            // read before the ordinary half add/round/preserve lowering.
            // Limit this to the fully enabled, fetch-inactive permutations
            // exercised by the measured title reduction and its fixtures.
            if (!wave || in->op != Op::v_add_f16 || in->has_dpp8 || in->has_sdwa || in->vop3 ||
                !in->dpp_fi || in->dpp_row_mask != 0xf || in->dpp_bank_mask != 0xf ||
                !(in->dpp_ctrl < 0x100 || in->dpp_ctrl == 0x140 || in->dpp_ctrl == 0x141))
                refuse(nm + " with DPP");
            prepare_dpp(true);
            f.uses_lane = true;
            f.dpp_f16_add = true;
        }
        if (in->ndst != 1 || !in->dst[0].is_vgpr()) refuse(nm);
        bool fl = nm.compare(nm.size() - 3, 3, "f16") == 0, sgn = nm.compare(nm.size() - 3, 3, "i16") == 0;
        // SDWA on an f16 instruction (the ACO cook writes 16-bit values into one half of a register so, e.g. the
        // constant 1.0 into the low half: v_add_f16 v2, 1.0, 0 dst_sel:WORD_0 dst_unused:UNUSED_PRESERVE): each
        // operand is the selected word (vsrc), an inline constant its f16 value (word 0 only), the result goes into
        // the selected word, the other word kept (PRESERVE) or zero (PAD). Proven by tests/sdwa16 (section 6); byte
        // selects, sign extension and the integer forms have no material and are refused.
        if (in->has_sdwa) {
            if (!fl) refuse(nm + " with SDWA");
            for (int k = 0; k < 2; k++) {
                uint8_t sel = in->sdwa_src_sel[k];
                if ((sel != 4 && sel != 5 && sel != 6) || in->sdwa_sext[k]) refuse(nm + " with an SDWA byte select or sign extension");
                if (sel == 5 && in->src[k].is_const()) refuse(nm + " with SDWA: the high word of a constant");
            }
            if ((in->sdwa_dst_sel != 4 && in->sdwa_dst_sel != 5) || (in->sdwa_dst_unused != 0 && in->sdwa_dst_unused != 2))
                refuse(nm + " with SDWA: a result select other than one word");
        }
        bool rev = nm.find("subrev") != std::string::npos || nm.find("rev_b16") != std::string::npos || nm.find("rev_i16") != std::string::npos;
        if (!fl && (in->clamp || in->omod)) refuse(nm + " with clamp");
        if (in->omod) refuse(nm + " with an output modifier");
        // v_fmac_f16: d.lo = fma(a, b, d.lo), the accumulator the destination's low half (tests/fmac16); the forms
        // with SDWA, DPP or op_sel have no material
        bool fmac = nm == "v_fmac_f16";
        if (fmac && (in->has_sdwa || in->has_dpp || (in->vop3 && in->opsel))) refuse(nm + " with SDWA/DPP/op_sel");
        int ns = nm == "v_fma_f16" || fmac ? 3 : 2;
        Val x[3];
        for (int k = 0; k < (fmac ? 2 : ns); k++) x[k] = half_src(k, vsrc(k), fl, sgn);
        if (fmac) {
            Val h = tmp(), f2 = tmp();
            L(Opc::And, h, Val::v(in->dst[0].enc - 256), Val::imm(0xffff));
            L(Opc::F16ToF32, f2, h);
            x[2] = f2;
        }
        if (rev && ns == 2) std::swap(x[0], x[1]);
        Val r = tmp();
        if (fl) {
            if (nm == "v_add_f16") L(Opc::FAdd, r, x[0], x[1]);
            else if (nm == "v_sub_f16" || nm == "v_subrev_f16") L(Opc::FSub, r, x[0], x[1]);
            else if (nm == "v_mul_f16") L(Opc::FMul, r, x[0], x[1]);
            else if (nm == "v_max_f16") L(Opc::FMax, r, x[0], x[1]);
            else if (nm == "v_min_f16") L(Opc::FMin, r, x[0], x[1]);
            else L(Opc::FMa16, r, x[0], x[1], x[2]);
            if (in->clamp) {
                Val c = tmp();
                L(Opc::FSat, c, r);
                r = c;
            }
            Val hh = tmp();
            L(f16_round(), hh, r);
            r = hh;
        } else {
            if (nm.find("add") != std::string::npos) L(Opc::Add, r, x[0], x[1]);
            else if (nm.find("sub") != std::string::npos) L(Opc::Sub, r, x[0], x[1]);
            else if (nm == "v_mul_lo_u16") L(Opc::Mul, r, x[0], x[1]);
            else if (nm == "v_max_u16") L(Opc::UMax, r, x[0], x[1]);
            else if (nm == "v_min_u16") L(Opc::UMin, r, x[0], x[1]);
            else if (nm == "v_max_i16") L(Opc::SMax, r, x[0], x[1]);
            else if (nm == "v_min_i16") L(Opc::SMin, r, x[0], x[1]);
            else {
                // shifts: the amount (after the swap: x[0] the value, x[1] the amount) in its low 4 bits
                Val sh = tmp();
                L(Opc::And, sh, x[1], Val::imm(15));
                L(nm == "v_lshlrev_b16" ? Opc::Shl : nm == "v_lshrrev_b16" ? Opc::LShr : Opc::AShr, r, x[0], sh);
            }
        }
        bool hi = in->has_sdwa ? in->sdwa_dst_sel == 5 : in->vop3 && (in->opsel >> 3 & 1);
        Val d = Val::v(in->dst[0].enc - 256), keep = tmp(), part = tmp(), m16 = tmp(), out = tmp();
        L(Opc::And, m16, r, Val::imm(0xffff));
        if (hi) L(Opc::Shl, part, m16, Val::imm(16));
        else part = m16;
        if (in->has_sdwa && in->sdwa_dst_unused == 0) {  // PAD: the other word is zero
            L(Opc::Copy, d, part);
            return true;
        }
        L(Opc::And, keep, d, Val::imm(hi ? 0xffffu : 0xffff0000u)).aux = 0x80;
        L(Opc::Or, out, keep, part);
        L(Opc::Copy, d, out);
        return true;
    }

    // ---- f16 transcendentals: v_rcp_f16, v_sqrt_f16, v_rsq_f16, v_log_f16, v_exp_f16 ----
    // THE ONE DOCUMENTED APPROXIMATION of this translator (CONTRIBUTING.md, the user's decision of 2026-12-01): the console's
    // last-bit rounding of these five functions is not documented (the ISA says "0.51 ULP"), so the CORE value is the
    // host's (emit_hlsl.cpp xl_f16_transcendental: the host's f32 function of the exact input, rounded once to half;
    // rcp, sqrt and rsq then corrected to the correctly rounded half). Everything around the core is exact and not part
    // of the exception: the ISA's special values (+-0, +-inf, negative inputs, log(0), exp(-inf), ...), NaN inputs,
    // SDWA word selects, neg / abs, and the half the result goes into (the other half keeps its bits, as every GFX10
    // 16-bit VALU result: mesa aco_ir.cpp; SDWA: PRESERVE or PAD). Modes the core does not model are refused: f16
    // denormal flushing (the ISA does not say whether the mode applies to these), f16 rounding other than to nearest
    // even, FP16_OVFL. Proof: all 65,536 inputs of each function against a correctly rounded reference on the GPU
    // (xshader_f16test, README.md 6). Counted per program: Reflection::f16_host_transcendentals.
    // XL_F16_TRANSCENDENTAL_EXACT=1 refuses them.
    bool half_transcendental() {
        uint32_t fn;
        switch (in->op) {
            case Op::v_rcp_f16: fn = 0; break;
            case Op::v_sqrt_f16: fn = 1; break;
            case Op::v_rsq_f16: fn = 2; break;
            case Op::v_log_f16: fn = 3; break;
            case Op::v_exp_f16: fn = 4; break;
            default: return false;
        }
        std::string nm = gfx10::name(in->op);
        if (f16_transcendentals_exact()) refuse(nm + " (XL_F16_TRANSCENDENTAL_EXACT=1: the host's f16 transcendentals are off)");
        if (in->has_dpp) refuse(nm + " with DPP");
        if (in->ndst != 1 || !in->dst[0].is_vgpr()) refuse(nm);
        if ((g.float_mode & 0xc0) != 0xc0) refuse(nm + sfmt(" under float mode %#x (f16 denormals flushed)", g.float_mode));
        if (g.fp16_ovfl) refuse(nm + " with FP16_OVFL (overflowing halves clamped)");
        if (st.round == 0xff) refuse("an f16 result while the rounding mode differs between paths");
        if (st.round >> 2 & 3) refuse(nm + sfmt(" under rounding mode %#x (f16 not to nearest even)", st.round));
        if (in->has_sdwa) {
            uint8_t sel = in->sdwa_src_sel[0];
            if ((sel != 4 && sel != 5 && sel != 6) || in->sdwa_sext[0]) refuse(nm + " with an SDWA byte select or sign extension");
            if (sel == 5 && in->src[0].is_const()) refuse(nm + " with SDWA: the high word of a constant");
            if ((in->sdwa_dst_sel != 4 && in->sdwa_dst_sel != 5) || (in->sdwa_dst_unused != 0 && in->sdwa_dst_unused != 2))
                refuse(nm + " with SDWA: a result select other than one word");
        }
        // Forms without material (none in the title's programs, none from either console compiler: tests\f16) are
        // refused: op_sel in the three-operand form (which both compilers use only for neg / abs on the low half), the
        // clamp bit (what it makes of sqrt(-0) = -0 and rcp(-inf) = -0 is not documented) and the output modifier.
        if (in->vop3 && in->opsel) refuse(nm + " with op_sel");
        if (in->clamp) refuse(nm + " with clamp");
        if (in->omod) refuse(nm + " with an output modifier");
        // the operand's half (SDWA: the selected word), then abs and neg on its bits
        Val source = vsrc(0);
        Val bits = half_bits(0, source, true);
        if (source.abs) {
            Val t = tmp();
            L(Opc::And, t, bits, Val::imm(0x7fff));
            bits = t;
        }
        if (source.neg) {
            Val t = tmp();
            L(Opc::Xor, t, bits, Val::imm(0x8000));
            bits = t;
        }
        Val r = tmp();
        L(Opc::F16Transc, r, bits).aux = (uint8_t)fn;
        bool hi = in->has_sdwa && in->sdwa_dst_sel == 5;
        Val d = Val::v(in->dst[0].enc - 256), part = r;
        if (hi) {
            part = tmp();
            L(Opc::Shl, part, r, Val::imm(16));
        }
        if (in->has_sdwa && in->sdwa_dst_unused == 0) {  // PAD: the other word is zero
            L(Opc::Copy, d, part);
            return true;
        }
        Val keep = tmp(), out = tmp();
        L(Opc::And, keep, d, Val::imm(hi ? 0xffffu : 0xffff0000u)).aux = 0x80;
        L(Opc::Or, out, keep, part);
        L(Opc::Copy, d, out);
        return true;
    }

    // ---- packed 16-bit math (VOP3P) ----
    // One 16-bit operand of a packed instruction for result half h: op_sel (low result) / op_sel_hi (high result)
    // picks the operand's half. An inline constant is its 16-bit value in both halves (floats as halves).
    Val pk_operand(int k, int h, bool floats) {
        uint32_t w = in->raw[0], w1 = in->raw[1];
        uint32_t opsel = w >> 11 & 7, opsel_hi = (w1 >> 27 & 3) | (w >> 14 & 1) << 2;
        const Operand& o = in->src[k];
        if (o.is_const() && o.enc != reg::literal) {
            uint32_t v = o.const_bits();
            if (floats && o.enc >= reg::f_0_5 && o.enc <= reg::inv_2pi) {
                static const uint16_t f16[9] = {0x3800, 0xb800, 0x3c00, 0xbc00, 0x4000, 0xc000, 0x4400, 0xc400, 0x3118};
                v = f16[o.enc - reg::f_0_5];
            }
            return Val::imm(v & 0xffff);
        }
        Val x = use32(o);
        x.neg = x.abs = false;
        bool hi = h == 0 ? (opsel >> k & 1) : (opsel_hi >> k & 1);
        Val t = tmp();
        if (hi) L(Opc::LShr, t, x, Val::imm(16));
        else L(Opc::And, t, x, Val::imm(0xffff));
        return t;
    }
    // v_pk_fmac_f16 (VOP2, the ACO cook's form): each half of d = fma(that half of a, of b, of d), like v_pk_fma_f16
    // with the accumulator in the destination. A VOP2 literal supplies both halfwords.
    void pk_fmac() {
        if (in->has_sdwa || in->has_dpp || in->vop3 || in->ndst != 1 || !in->dst[0].is_vgpr() ||
            (!in->src[0].is_vgpr() && in->src[0].enc != reg::literal) || !in->src[1].is_vgpr())
            refuse("v_pk_fmac_f16 with an inline constant, a scalar operand, SDWA/DPP or in three-operand form");
        f.packed_fmac_literal |= in->src[0].enc == reg::literal;
        Val half[2], src[3] = {use32(in->src[0]), Val::v(in->src[1].enc - 256), Val::v(in->dst[0].enc - 256)};
        for (int h = 0; h < 2; h++) {
            Val x[3];
            for (int k = 0; k < 3; k++) {
                Val t = tmp(), f = tmp();
                if (h) L(Opc::LShr, t, src[k], Val::imm(16));
                else L(Opc::And, t, src[k], Val::imm(0xffff));
                L(Opc::F16ToF32, f, t);
                x[k] = f;
            }
            Val r = tmp(), hh = tmp(), m16 = tmp();
            L(Opc::FMa16, r, x[0], x[1], x[2]);
            L(f16_round(), hh, r);
            L(Opc::And, m16, hh, Val::imm(0xffff));
            half[h] = m16;
        }
        Val hi = tmp(), d = tmp();
        L(Opc::Shl, hi, half[1], Val::imm(16));
        L(Opc::Or, d, half[0], hi);
        L(Opc::Copy, Val::v(in->dst[0].enc - 256), d);
    }
    void packed() {
        const char* n = gfx10::name(in->op);
        if (in->ndst != 1 || !in->dst[0].is_vgpr()) refuse(n);
        uint32_t w = in->raw[0], w1 = in->raw[1];
        uint32_t neg_lo = w1 >> 29 & 7, neg_hi = w >> 8 & 7;
        bool clamp = w >> 15 & 1;
        std::string nm = n;
        bool fl = nm.size() > 4 && nm.compare(nm.size() - 3, 3, "f16") == 0;
        bool sgn = nm.compare(nm.size() - 3, 3, "i16") == 0;
        if (!fl && (neg_lo || neg_hi || clamp)) refuse(std::string(n) + " with modifiers or clamp");
        static const char* known[] = {"v_pk_add_f16", "v_pk_mul_f16", "v_pk_fma_f16", "v_pk_min_f16", "v_pk_max_f16", "v_pk_add_u16", "v_pk_add_i16",
                                      "v_pk_sub_u16", "v_pk_sub_i16", "v_pk_mul_lo_u16", "v_pk_mad_u16", "v_pk_mad_i16", "v_pk_lshlrev_b16",
                                      "v_pk_lshrrev_b16", "v_pk_ashrrev_i16", "v_pk_max_u16", "v_pk_min_u16", "v_pk_max_i16", "v_pk_min_i16"};
        bool ok = false;
        for (auto* k : known) ok = ok || nm == k;
        if (!ok) refuse(n);
        int nsrc = (nm == "v_pk_fma_f16" || nm == "v_pk_mad_u16" || nm == "v_pk_mad_i16") ? 3 : 2;
        Val half[2];
        for (int h = 0; h < 2; h++) {
            Val x[3];
            for (int k = 0; k < nsrc; k++) {
                Val v = pk_operand(k, h, fl);
                if (fl) {
                    Val f = tmp();
                    L(Opc::F16ToF32, f, v);
                    f.neg = ((h ? neg_hi : neg_lo) >> k & 1) != 0;
                    v = f;
                } else if (sgn) {
                    Val s = tmp(), e = tmp();
                    L(Opc::Shl, s, v, Val::imm(16));
                    L(Opc::AShr, e, s, Val::imm(16));
                    v = e;
                }
                x[k] = v;
            }
            Val r = tmp();
            if (fl) {
                // computed at 32 bits and rounded to half (exact for add and mul; fma rounded to odd first: xl_fma16)
                if (nm == "v_pk_add_f16") L(Opc::FAdd, r, x[0], x[1]);
                else if (nm == "v_pk_mul_f16") L(Opc::FMul, r, x[0], x[1]);
                else if (nm == "v_pk_fma_f16" || nm == "v_pk_fmac_f16") L(Opc::FMa16, r, x[0], x[1], x[2]);
                else if (nm == "v_pk_min_f16") L(Opc::FMin, r, x[0], x[1]);
                else L(Opc::FMax, r, x[0], x[1]);
                if (clamp) {
                    Val c = tmp();
                    L(Opc::FSat, c, r);
                    r = c;
                }
                Val hh = tmp();
                L(f16_round(), hh, r);
                r = hh;
            } else {
                if (nm == "v_pk_add_u16" || nm == "v_pk_add_i16") L(Opc::Add, r, x[0], x[1]);
                else if (nm == "v_pk_sub_u16" || nm == "v_pk_sub_i16") L(Opc::Sub, r, x[0], x[1]);
                else if (nm == "v_pk_mul_lo_u16") L(Opc::Mul, r, x[0], x[1]);
                else if (nm == "v_pk_mad_u16" || nm == "v_pk_mad_i16") {
                    Val m = tmp();
                    L(Opc::Mul, m, x[0], x[1]);
                    L(Opc::Add, r, m, x[2]);
                } else if (nm == "v_pk_lshlrev_b16" || nm == "v_pk_lshrrev_b16" || nm == "v_pk_ashrrev_i16") {
                    Val sh = tmp();
                    L(Opc::And, sh, x[0], Val::imm(15));
                    L(nm == "v_pk_lshlrev_b16" ? Opc::Shl : nm == "v_pk_lshrrev_b16" ? Opc::LShr : Opc::AShr, r, x[1], sh);
                } else if (nm == "v_pk_max_u16") L(Opc::UMax, r, x[0], x[1]);
                else if (nm == "v_pk_min_u16") L(Opc::UMin, r, x[0], x[1]);
                else if (nm == "v_pk_max_i16") L(Opc::SMax, r, x[0], x[1]);
                else L(Opc::SMin, r, x[0], x[1]);
            }
            Val m16 = tmp();
            L(Opc::And, m16, r, Val::imm(0xffff));
            half[h] = m16;
        }
        Val hi = tmp(), d = tmp();
        L(Opc::Shl, hi, half[1], Val::imm(16));
        L(Opc::Or, d, half[0], hi);
        L(Opc::Copy, Val::v(in->dst[0].enc - 256), d);
    }

    // ---- offline vertex stage: the vertex fetch (README.md, 2b) ----
    // DXGI format and channel type (1 uint, 2 sint, 3 float) of a GFX10 unified buffer format; 0 if none fits
    // (the scaled formats and the 10:10:10:2 / 11:11:10 orders have no host format).
    static uint32_t dxgi_of_buffer_format(uint32_t bf, uint8_t& ct) {
        static const uint16_t map[78][2] = {
            {0, 0},  {61, 3}, {63, 3}, {0, 0},  {0, 0},  {62, 1}, {64, 2}, {56, 3}, {58, 3}, {0, 0},  {0, 0},  {57, 1}, {59, 2}, {54, 3},
            {49, 3}, {51, 3}, {0, 0},  {0, 0},  {50, 1}, {52, 2}, {42, 1}, {43, 2}, {41, 3}, {35, 3}, {37, 3}, {0, 0},  {0, 0},  {36, 1},
            {38, 2}, {34, 3}, {0, 0},  {0, 0},  {0, 0},  {0, 0},  {0, 0},  {0, 0},  {26, 3}, {0, 0},  {0, 0},  {0, 0},  {0, 0},  {0, 0},
            {0, 0},  {0, 0},  {0, 0},  {0, 0},  {0, 0},  {0, 0},  {0, 0},  {0, 0},  {24, 3}, {0, 0},  {0, 0},  {0, 0},  {25, 1}, {0, 0},
            {28, 3}, {31, 3}, {0, 0},  {0, 0},  {30, 1}, {32, 2}, {17, 1}, {18, 2}, {16, 3}, {11, 3}, {13, 3}, {0, 0},  {0, 0},  {12, 1},
            {14, 2}, {10, 3}, {7, 1},  {8, 2},  {6, 3},  {3, 1},  {4, 2},  {2, 3}};
        if (bf >= 78) return 0;
        ct = (uint8_t)map[bf][1];
        return map[bf][0];
    }
    static uint8_t dxgi_class(uint32_t f) {
        uint8_t ct = 3;
        for (uint32_t bf = 0; bf < 78; bf++)
            if (dxgi_of_buffer_format(bf, ct) == f && f) return ct;
        if (f == 87 || f == 88) return 3;  // B8G8R8A8 / B8G8R8X8 UNORM: the 8_8_8_8 format with the descriptor's swizzle
        return 0;
    }
    // A load from a vertex buffer: the elements it reads become one input-assembler element of the host program.
    void vertex_fetch(uint32_t slot) {
        const char* n = gfx10::name(in->op);
        bool typed = in->fmt == gfx10::Fmt::MTBUF, fmt_load = starts(n, "buffer_load_format_");
        bool raw = starts(n, "buffer_load_dword") || starts(n, "buffer_load_ubyte") || starts(n, "buffer_load_sbyte") ||
                   starts(n, "buffer_load_ushort") || starts(n, "buffer_load_sshort");
        if ((!typed && !fmt_load && !raw) || (typed && !starts(n, "tbuffer_load_format_"))) refuse(std::string(n) + " on a vertex buffer");
        if (!in->idxen || in->offen || in->tfe || in->lds || in->d16 || has(n, "d16")) refuse(std::string(n) + " on a vertex buffer with an offset register, tfe, lds or d16");
        auto it = vtag.find(in->src[0].enc - 256u);
        if (it == vtag.end() || (it->second.t != VTag::VertexIndex && it->second.t != VTag::InstanceIndex))
            refuse("vertex buffer load whose index is not the vertex or the instance index");
        bool per_instance = it->second.t == VTag::InstanceIndex;
        uint32_t step = per_instance ? it->second.k : 0;
        uint32_t off = (uint32_t)in->imm;
        if (!in->soffset.is_const()) refuse("vertex buffer load with a register offset");
        off += in->soffset.const_bits();
        const Program::LayoutElement* el = nullptr;
        for (auto& e : g.layout)
            if (e.slot == slot && e.offset == off) el = &e;
        if (el && (el->per_instance != 0) != per_instance) refuse("vertex buffer load indexed otherwise than the input layout's element says");
        if (el && per_instance && el->step_rate != step) refuse("instance step rate of the code differs from the input layout's");
        uint32_t format = 0;
        uint8_t ct = 3;
        const Operand& data = in->dst[0];
        if (raw) {
            // the bytes as they are: 32-bit integers (or one 8/16-bit value), whatever the element's format
            bool sgn = has(n, "sbyte") || has(n, "sshort");
            format = has(n, "byte") ? (sgn ? 64 : 62) : has(n, "short") ? (sgn ? 59 : 57) : data.width == 1 ? 42 : data.width == 2 ? 17 : data.width == 3 ? 7 : 3;
            ct = sgn ? 2 : 1;
        } else if (typed) {
            format = dxgi_of_buffer_format(in->dim, ct);
            if (!format) refuse(sfmt("vertex fetch with buffer format %s (no host format)", gfx10::buffer_format_name(in->dim) ? gfx10::buffer_format_name(in->dim) : "?"));
            // the element's own format when it is the same layout (B8G8R8A8 gets its swizzle from the descriptor)
            if (el && (el->format == format || ((el->format == 87 || el->format == 88) && format == 28))) format = el->format;
        } else {
            if (!el) refuse("buffer_load_format on a vertex buffer the input layout does not describe");
            format = el->format;
            ct = dxgi_class(format);
            if (!ct) refuse(sfmt("vertex input format %u not handled", format));
        }
        // the host element: the title's own semantic when the formats agree, else one of ours
        std::string sem = "XLIN";
        uint32_t sidx = 0;
        bool own = el && el->format == format;
        int k = -1;
        for (size_t i = 0; i < f.vertex_inputs.size(); i++) {
            auto& v = f.vertex_inputs[i];
            if (v.slot == slot && v.offset == off && v.format == format && v.per_instance == per_instance) k = (int)i;
        }
        if (k < 0) {
            ir::VertexInput v;
            if (own) {
                bool taken = false;
                for (auto& w : f.vertex_inputs) taken = taken || (w.semantic == el->semantic && w.index == el->index);
                own = !taken;
            }
            if (own) sem = el->semantic, sidx = el->index;
            else {
                for (auto& w : f.vertex_inputs) if (w.semantic == "XLIN") sidx = std::max(sidx, w.index + 1);
            }
            v.semantic = sem, v.index = sidx, v.format = format, v.slot = slot, v.offset = off, v.per_instance = per_instance;
            v.step_rate = step, v.comp_type = ct;
            f.vertex_inputs.push_back(v);
            k = (int)f.vertex_inputs.size() - 1;
        }
        if (data.width > 4) refuse("vertex fetch of more than four channels");
        for (uint32_t ch = 0; ch < data.width; ch++) {
            auto& s = L(Opc::StageIn, Val::v(data.enc - 256 + ch));
            s.imm = (uint32_t)k | ch << 8, s.aux = (uint8_t)ir::StageInKind::Plain;
            vtag.erase(data.enc - 256 + ch);  // the index register may be among the results
        }
    }
    // The index arithmetic of the vertex fetch: base vertex + vertex id, start instance + instance id / step (the
    // compiler divides by a constant through a float reciprocal: exact for instance ids below 2^22). These have
    // no host statements; any other use of the values is refused.
    bool vertex_index_inst() {
        auto tag = [&](const Operand& o) -> VT {
            if (!o.is_vgpr()) return {};
            auto it = vtag.find(o.enc - 256u);
            return it == vtag.end() ? VT{} : it->second;
        };
        auto sview = [&](const Operand& o) -> int {
            return o.enc <= 105 && st.s[o.enc].v == View::Ptr ? st.s[o.enc].res : 0;
        };
        bool plain = !in->has_sdwa && !in->has_dpp && !in->clamp && !in->omod && !in->src[0].neg && !in->src[0].abs &&
                     !(in->nsrc > 1 && (in->src[1].neg || in->src[1].abs));
        VT result;
        bool hit = false;
        if (plain && in->op == Op::v_add_nc_u32 && in->ndst == 1 && in->dst[0].is_vgpr()) {
            for (int q = 0; q < 2 && !hit; q++) {
                int s = sview(in->src[q]);
                VT t = tag(in->src[1 - q]);
                if (s == kBaseVertex && t.t == VTag::VertexId) result = {VTag::VertexIndex, 0}, hit = true;
                if (s == kStartInstance && t.t == VTag::InstanceId) result = {VTag::InstanceIndex, 1}, hit = true;
                if (s == kStartInstance && t.t == VTag::InstDiv) result = {VTag::InstanceIndex, t.k}, hit = true;
                // A live entry v3 plus ordinary scalar data is shader arithmetic.
                // The IA's StartInstanceLocation belongs only to the fetch above.
                const auto& scalar = in->src[q];
                if (iid_input < 0 && t.t == VTag::InstanceId && !in->has_dpp8 && !in->opsel &&
                    scalar.is_sgpr() && st.s[scalar.enc].v == View::Data) {
                    ir::VertexInput id;
                    id.semantic = "SV_InstanceID";
                    id.comp_type = 1;
                    iid_input = (int)f.vertex_inputs.size();
                    f.vertex_inputs.push_back(id);
                    auto& input = L(Opc::StageIn, Val::v(3));
                    input.imm = (uint32_t)iid_input;
                    input.aux = (uint8_t)ir::StageInKind::Plain;
                }
            }
        } else if (plain && in->op == Op::v_cvt_f32_u32 && tag(in->src[0]).t == VTag::InstanceId) {
            result = {VTag::InstF, 0}, hit = true;
        } else if (plain && in->op == Op::v_mul_f32) {
            for (int q = 0; q < 2 && !hit; q++)
                if (in->src[q].is_const() && tag(in->src[1 - q]).t == VTag::InstF) result = {VTag::InstScaled, in->src[q].const_bits()}, hit = true;
        } else if (plain && in->op == Op::v_cvt_u32_f32 && tag(in->src[0]).t == VTag::InstScaled) {
            float k;
            uint32_t bits = tag(in->src[0]).k;
            memcpy(&k, &bits, 4);
            uint32_t step = k > 0 ? (uint32_t)(1.0f / k + 0.5f) : 0;
            float back = step ? 1.0f / (float)step : 0;
            uint32_t bb;
            memcpy(&bb, &back, 4);
            if (!step || bb != bits) refuse("instance index scaled by a factor that is not the reciprocal of a step rate");
            result = {VTag::InstDiv, step}, hit = true;
        }
        if (hit) {
            vtag[in->dst[0].enc - 256u] = result;
            return true;
        }
        // any other reader of these values
        bool fetch = (in->fmt == gfx10::Fmt::MUBUF || in->fmt == gfx10::Fmt::MTBUF) && vertex_slot_of(in->rsrc) >= 0;
        for (int q = 0; q < in->nsrc && !fetch; q++) {
            VTag t = tag(in->src[q]).t;
            if ((t == VTag::VertexId && vid_input >= 0) || (t == VTag::InstanceId && iid_input >= 0)) continue;  // the host's value is there
            if (t != VTag::None) refuse("the vertex or instance index read as a value (SV_VertexID / SV_InstanceID in an offline vertex program)");
        }
        // results overwrite tags (a vertex fetch reads its index first: vertex_fetch drops the tags after it)
        if (!fetch)
            for (int q = 0; q < in->ndst; q++)
                if (in->dst[q].is_vgpr())
                    for (uint32_t w = 0; w < in->dst[q].width; w++) vtag.erase(in->dst[q].enc - 256u + w);
        return false;
    }
    // s_swappc_b64 into the fetch stage of the pipeline: its instructions run here (straight-line code that ends
    // with s_setpc_b64 back).
    void inline_fetch() {
        if (in_fetch) refuse("the fetch stage calls itself");
        gfx10::Listing l = gfx10::decode_all(g.fetch_code, g.wave32);
        const Inst* call = in;
        in_fetch = true;
        bool returned = false;
        for (auto& fi : l.insts) {
            if (fi.op == Op::s_setpc_b64) {
                returned = true;
                break;
            }
            if (fi.is_branch() || fi.op == Op::s_endpgm) refuse("a fetch stage with branches");
            in = &fi;
            lower_inst();
        }
        in = call;
        in_fetch = false;
        if (!returned) refuse("a fetch stage that does not return");
    }

    // The input slot of a vertex buffer descriptor operand (offline vertex stage), or -1.
    int vertex_slot_of(const Operand& o) const {
        if (o.enc > 105 || st.s[o.enc].v != View::Desc || st.s[o.enc].res < 0) return -1;
        const auto& r = f.resources[st.s[o.enc].res];
        return r.root_type == kVertexSlot ? (int)r.table_index : -1;
    }

    // tbuffer_load_format_* on a raw or structured buffer: the instruction's format says how the element's bytes
    // become channel values. Channels of 32 bits are loaded as they are; 8- and 16-bit channels from the dword that
    // holds them (components are aligned to their size, as the hardware requires). Channels the format lacks read
    // 0, and w 1 (1.0 for float and normalized formats).
    // proven_aligned (translator 74): the element starts at a multiple of 4 bytes in every active lane (the caller
    // proved the register offset's alignment) and is one dword
    void tbuffer_raw_load(int res, Val index, Val off, const Operand& data, bool proven_aligned = false) {
        auto& r = f.resources[res];
        if (!r.kind) r.kind = r.stride > 1 ? 12 : 11;
        if (r.kind == 12 && (r.stride < 4 || r.stride % 4)) refuse("structured buffer whose stride is not a multiple of 4");
        const char* fname = gfx10::buffer_format_name(in->dim);
        std::string fn = fname ? fname + 8 : "?";  // after "BUF_FMT_"
        // channels from the lowest bits: widths; 2_10_10_10 is x, y, z 10 bits and w 2 (DXGI R10G10B10A2)
        uint32_t nch = 0, wd[4] = {0, 0, 0, 0};
        std::string sz = fn.substr(0, fn.rfind('_'));
        if (sz == "2_10_10_10") {
            nch = 4, wd[0] = wd[1] = wd[2] = 10, wd[3] = 2;
        } else {
            uint32_t b = 0, k = 0;
            for (size_t i = 0; i <= sz.size(); i++) {
                if (i == sz.size() || sz[i] == '_') {
                    if (k < 4) wd[k] = b;
                    k++, b = 0;
                } else {
                    b = b * 10 + (uint32_t)(sz[i] - '0');
                }
            }
            nch = k;
            for (uint32_t c = 0; c < nch && c < 4; c++)
                if (wd[c] != wd[0] || (wd[c] != 8 && wd[c] != 16 && wd[c] != 32)) nch = 0;
        }
        std::string nf = fn.substr(fn.rfind('_') + 1);
        // 0 UNORM, 1 SNORM, 2 USCALED, 3 SSCALED, 4 UINT, 5 SINT, 6 FLOAT
        static const char* kinds[] = {"UNORM", "SNORM", "USCALED", "SSCALED", "UINT", "SINT", "FLOAT"};
        int nk = -1;
        for (int i = 0; i < 7; i++)
            if (nf == kinds[i]) nk = i;
        if (!nch || nch > 4 || nk < 0 || (nk == 6 && wd[0] == 8) || (nk <= 1 && wd[0] == 32))
            refuse(sfmt("%s with format %s on a %s", gfx10::name(in->op), fn.c_str(), resource_kind_name(r.kind)));
        if (in->d16 || has(gfx10::name(in->op), "d16")) refuse(std::string(gfx10::name(in->op)) + " on a raw buffer");
        bool sgn = nk == 1 || nk == 3 || nk == 5, fresult = nk != 4 && nk != 5;
        uint32_t base_imm = (uint32_t)in->imm, elem_bits = 0;
        for (uint32_t c = 0; c < nch; c++) elem_bits += wd[c];
        // whole dwords shared by the channels where the element's start is a multiple of 4 bytes: provably (no
        // register offset, offsets and stride multiples of 4), or by the hardware's rule (components aligned to
        // their size: 32-bit channels, and the packed 2_10_10_10 dword)
        bool packed = sz == "2_10_10_10";
        bool aligned = wd[0] == 32 || packed ||
                       (elem_bits % 32 == 0 && !in->offen && base_imm % 4 == 0 && (!in->idxen || r.stride % 4 == 0) &&
                        in->soffset.is_const() && in->soffset.const_bits() % 4 == 0) ||
                       (proven_aligned && elem_bits == 32);
        Val dw[4];
        std::vector<Val> t;
        uint32_t bit = 0;
        for (uint32_t c = 0; c < data.width; c++) {
            Val v = tmp();
            if (c >= nch) {
                L(Opc::Copy, v, Val::imm(c == 3 ? (fresult ? 0x3f800000u : 1u) : 0u));
                t.push_back(v);
                continue;
            }
            uint32_t w = wd[c], byte = bit / 8;
            Val word, sh;
            if (aligned) {
                if (dw[bit / 32].none()) {
                    dw[bit / 32] = tmp();
                    auto& s = L(Opc::BufLoad, dw[bit / 32], index, off);
                    s.imm = base_imm + bit / 32 * 4, s.res = res;
                }
                word = dw[bit / 32], sh = Val::imm(bit % 32);
            } else {
                Val b = tmp(), al = tmp(), lo = tmp(), s8 = tmp();
                word = tmp();
                L(Opc::Add, b, off, Val::imm(base_imm + byte));
                L(Opc::And, al, b, Val::imm(~3u));
                L(Opc::And, lo, b, Val::imm(3));
                L(Opc::Shl, s8, lo, Val::imm(3));
                auto& s = L(Opc::BufLoad, word, index, al);
                s.res = res;
                sh = s8;
            }
            bit += w;
            Val x = word;
            if (w < 32) {
                Val y = tmp();
                if (sgn) {
                    // sign-extended field: its top bit shifted to bit 31, then arithmetic right
                    Val t1 = tmp();
                    if (sh.k == VK::Imm) {
                        L(Opc::Shl, t1, word, Val::imm(32 - w - sh.n));
                    } else {
                        Val up = tmp();
                        L(Opc::Sub, up, Val::imm(32 - w), sh);
                        L(Opc::Shl, t1, word, up);
                    }
                    L(Opc::AShr, y, t1, Val::imm(32 - w));
                } else {
                    Val t1 = tmp();
                    L(Opc::LShr, t1, word, sh);
                    L(Opc::And, y, t1, Val::imm((1u << w) - 1));
                }
                x = y;
            }
            switch (nk) {
                case 0: case 1: {  // c / (2^w - 1) (SNORM: c / (2^(w-1) - 1), at least -1), correctly rounded
                    auto& s = L(Opc::NormToF, v, x);
                    s.aux = (uint8_t)w, s.imm = (uint32_t)nk;
                    break;
                }
                case 2: L(Opc::UToF, v, x); break;
                case 3: L(Opc::SToF, v, x); break;
                case 6:
                    if (w == 16) L(Opc::F16ToF32, v, x);
                    else L(Opc::Copy, v, x);
                    break;
                default: L(Opc::Copy, v, x);
            }
            t.push_back(v);
        }
        for (uint32_t c = 0; c < data.width; c++) L(Opc::Copy, Val::v(data.enc - 256 + c), t[c]);
    }

    void global_memory() {
        if (in->soffset.enc == reg::null && in->nsrc >= 1 && in->src[0].is_vgpr() && vpc.count(in->src[0].enc - 256)) {
            const auto lo = vpc.at(in->src[0].enc - 256);
            auto hi = vpc.find(in->src[0].enc - 255);
            const bool load = in->op >= Op::global_load_ubyte && in->op <= Op::global_load_dwordx3;
            if (!load || in->src[0].width != 2 || lo.second || hi == vpc.end() || !hi->second.second || hi->second.first != lo.first)
                refuse(std::string(gfx10::name(in->op)) + " through an s_getpc_b64 address that is not a table load");
            return program_global_load(vpc_pairs[lo.first]);
        }
        const bool store = in->op >= Op::global_store_dword && in->op <= Op::global_store_dwordx3;
        const bool load = in->op >= Op::global_load_ubyte && in->op <= Op::global_load_dwordx3;
        const bool atomic = in->op == Op::global_atomic_add || in->op == Op::global_atomic_sub || (in->op == Op::global_atomic_fmax || in->op == Op::global_atomic_fmin);
        if (!load && !store && !atomic) refuse(std::string(gfx10::name(in->op)) + " (raw window operation not implemented)");
        if (in->lds || (in->raw[1] & (1u << 23)))
            refuse(std::string(gfx10::name(in->op)) + " with LDS or a nonzero reserved field");
        const bool scalar = in->soffset.enc != reg::null;
        if (scalar && (in->soffset.enc > 104 || (in->soffset.enc & 1)))
            refuse("GLOBAL scalar address requires a consecutive SGPR pair");
        const Operand& addr = in->src[0];
        const Operand& data = store || atomic ? in->src[1] : in->dst[0];
        if (addr.enc - 256 + addr.width > 256 || data.enc - 256 + data.width > 256)
            refuse("GLOBAL address or data exceeds the vector register file");
        Val lo = scalar ? use32(in->soffset) : use32(addr);
        Val hi = scalar ? use32(in->soffset, 1) : use32(addr, 1);
        Val offset = scalar ? use32(addr) : Val::imm(0);
        unsigned bytes = 4 * data.width;
        if (in->op == Op::global_load_ubyte || in->op == Op::global_load_sbyte) bytes = 1;
        if (in->op == Op::global_load_ushort || in->op == Op::global_load_sshort) bytes = 2;
        const bool sign = in->op == Op::global_load_sbyte || in->op == Op::global_load_sshort;
        f.global_window = true;
        Val result = store ? Val{} : Val::q(f.ntemps++);
        Opc op = store ? Opc::GlobalStore : Opc::GlobalLoad;
        if (atomic) op = in->op == Op::global_atomic_sub ? Opc::GlobalAtomicSub :
                         in->op == Op::global_atomic_fmax ? Opc::GlobalAtomicFmax :
                         in->op == Op::global_atomic_fmin ? Opc::GlobalAtomicFmin : Opc::GlobalAtomicAdd;
        auto& s = L(op, result, lo, hi, offset);
        // The result temporary must outlive the EXEC test. Keep memory effects inside it.
        if (!store) s.d = guard;
        s.imm = (uint32_t)in->imm;
        s.aux = (uint8_t)(bytes | (sign ? 128 : 0));
        if (atomic) {
            s.x.push_back(Val::v(data.enc - 256));
            if (in->glc) L(Opc::Extract, def32(in->dst[0]), result).imm = 0;
        } else if (store) {
            for (unsigned i = 0; i < data.width; ++i) s.x.push_back(Val::v(data.enc - 256 + i));
        } else {
            // Capture all components before overwriting overlapping address registers.
            for (unsigned i = 0; i < data.width; ++i) L(Opc::Extract, def32(data, i), result).imm = i;
        }
    }

    // Only accept a dynamic raw table offset when the defining instruction in the
    // same basic block aligns every consumer lane. A changed EXEC invalidates it.
    bool aligned_table_offset(const Operand& addr) const {
        for (size_t k = in_index; k > 0 && !leaders.count(insts[k].offset);) {
            const Inst& i = insts[--k];
            if (i.op == Op::unknown || strchr(gfx10::info(i.op).defs, 'e') || strchr(gfx10::info(i.op).defs, 'E')) break;
            for (unsigned j = 0; j < i.ndst; ++j) {
                const auto& d = i.dst[j];
                if (d.enc <= reg::exec_hi && d.enc + d.width > reg::exec_lo) return false;
                if (d.enc > addr.enc || d.enc + d.width <= addr.enc) continue;
                if (d.enc != addr.enc || i.has_dpp || i.opsel || i.omod || i.clamp || !i.src[0].is_const()) return false;
                // Selecting a byte or half of the shifted value still leaves the low result bits zero.
                if (i.op == Op::v_lshlrev_b32 && (!i.has_sdwa ||
                    (i.sdwa_dst_sel == 6 && i.sdwa_src_sel[0] == 6 && !i.sdwa_sext[0])) &&
                    (i.src[0].const_bits() & 31) >= 2) return true;
                return i.op == Op::v_mov_b32 && !i.has_sdwa && !(i.src[0].const_bits() & 3);
            }
        }
        return false;
    }

    // ---- program tables addressed through vector registers (translator 52) ----
    // The title's compute programs read 3x3 matrices from a table behind their code: s_getpc_b64 + displacement
    // (s_add_u32 / s_addc_u32), then per lane v_add_co_u32 lo, c, X, pc_lo and v_add_co_ci_u32 hi, c', 0, pc_hi, c and
    // global_load_dword[xN] v[lo:hi] (inst_offset). The 64-bit sum is the program's address + displacement + X, so the
    // load reads program bytes at displacement + X + offset, exactly what ProgramLoad reads from the table, provided
    // every lane's X is proven to keep the whole access inside the program bytes (vbound: X's defining arithmetic). The
    // pair has no host value: the two registers are tagged until overwritten under the same EXEC in the same block,
    // and any other reader, a partial writer, an EXEC change or the end of the block while one is tagged is refused.
    struct VPcPair {
        uint32_t base = 0, lo = 0, carry = 0, carry_w = 0;
        int32_t idx = 0;
        Val off;  // the offset X, captured at the add (lane model only)
        size_t at = 0;
        uint64_t max = 0;
        unsigned tz = 0;
        bool hi = false, scalar = false;
    };
    std::map<size_t, Val> pc_scalar_offsets; // exact uniform index captured before its SGPR is clobbered
    std::map<size_t, size_t> pc_scalar_consumers; // consecutive readfirstlane pair and load
    std::vector<VPcPair> vpc_pairs;
    std::map<uint32_t, std::pair<size_t, bool>> vpc;  // tagged VGPR -> (pair, high half)
    bool vpc_now = false;                             // this instruction tagged its result
    std::set<uint32_t> branch_targets;
    bool branch_targets_known = false;
    struct VBound {
        uint64_t max = 0xffffffffull;
        unsigned tz = 0;
    };
    static bool writes_exec(const Inst& i) {
        const auto& info = gfx10::info(i.op);
        if (strchr(info.defs, 'e') || strchr(info.defs, 'E') || strchr(info.defs, 'X')) return true;
        for (unsigned j = 0; j < i.ndst; ++j)
            if (i.dst[j].enc <= reg::exec_hi && i.dst[j].enc + i.dst[j].width > reg::exec_lo) return true;
        return false;
    }
    // EXEC after it is a subset of EXEC before (a compare into EXEC writes 0 for inactive lanes; s_and_saveexec)
    static bool narrows_exec(const Inst& i) {
        return starts(gfx10::name(i.op), "v_cmpx_") || i.op == Op::s_and_saveexec_b32 || i.op == Op::s_and_saveexec_b64;
    }
    // Instruction k + 1 is reached only from instruction k (no branch targets it, k falls through).
    bool falls_only(size_t k) {
        if (!branch_targets_known) {
            for (const Inst& i : insts)
                if (i.is_branch()) branch_targets.insert(i.target);
            branch_targets_known = true;
        }
        const Inst& i = insts[k];
        return !branch_targets.count(insts[k + 1].offset) && i.op != Op::s_branch && !ends_program(i) && !opaque_sgpr_use(i);
    }
    // (translator 52) a byte offset whose defining arithmetic leaves its two low bits zero in every active lane (the
    // ACO cook's index * 36)
    bool aligned_by_bound(const Operand& o) {
        VBound b;
        return o.is_vgpr() && vbound(o, in_index, 10, b) && b.tz >= 2;
    }
    // (translator 74) narrows_exec, and s_and exec, X, exec / s_andn2 exec, exec, X (the compiler's if on a mask)
    static bool narrows_exec_any(const Inst& i) {
        if (narrows_exec(i)) return true;
        const bool a = i.op == Op::s_and_b32 || i.op == Op::s_and_b64, n = i.op == Op::s_andn2_b32 || i.op == Op::s_andn2_b64;
        if ((!a && !n) || i.ndst != 1 || i.dst[0].enc != reg::exec_lo || i.nsrc < 2) return false;
        return n ? i.src[0].enc == reg::exec_lo : (i.src[0].enc == reg::exec_lo || i.src[1].enc == reg::exec_lo);
    }
    // A region that restores EXEC: instruction r is s_mov exec, sX and the last writer of sX before it is a = s_mov sX,
    // exec or s_*_saveexec sX (the compiler's if-region). If nothing in (a, r) writes sX or vector register v, every branch that targets
    // (a, r] lies inside (a, r) and none leaves it, then every path into r runs from a through the region, and after
    // r both EXEC and v are what they were after a: a walk back from r may continue before a.
    //
    // (translator 74, `segment`, for vtz only) v may also be written in the region when every path through it runs one
    // straight segment (q, e) in which EXEC is sX and v is not written in [e, r): q is the save itself (s_mov) or an
    // s_mov exec, sX inside the region, e the first leader, branch or EXEC write after q. No branch before q may target
    // past q, and none from e on may target before e, so every path into r runs the segment, and in each lane of sX
    // v at r is what it was at the end of the segment: the walk continues at e.
    bool exec_region(size_t r, uint32_t v, size_t& a, bool segment = false) {
        const Inst& i = insts[r];
        const bool w64 = i.op == Op::s_mov_b64;
        // (review N2) the restore must cover the whole EXEC: an s_mov_b32 in a 64-lane program writes exec_lo only
        if ((i.op != Op::s_mov_b32 && !w64) || w64 != (W == 64) || i.ndst != 1 || i.dst[0].enc != reg::exec_lo ||
            i.src[0].enc > 105 || i.src[0].neg || i.src[0].abs)
            return false;
        const uint32_t sx = i.src[0].enc, sw = w64 ? 2 : 1;
        auto writes = [&](const Inst& j, uint32_t r0, uint32_t w) {
            for (unsigned q = 0; q < j.ndst; ++q)
                if (j.dst[q].enc < r0 + w && r0 < j.dst[q].enc + j.dst[q].width) return true;
            return false;
        };
        size_t k = r;
        bool vwritten = false;
        for (;;) {
            if (k == 0) return false;
            const Inst& j = insts[--k];
            if (j.op == Op::unknown || opaque_sgpr_use(j)) return false;
            if (writes(j, sx, sw)) break;
            if (writes(j, v, 1)) {
                if (!segment) return false;
                vwritten = true;
            }
        }
        // the save: s_mov sX, exec, or any s_*_saveexec sX (it writes EXEC as it was before it into sX)
        const Inst& save = insts[k];
        const bool saveexec = has(gfx10::name(save.op), "_saveexec_b") && (has(gfx10::name(save.op), "_b64") == w64);
        if (save.ndst != 1 || save.dst[0].enc != sx || save.dst[0].width != sw ||
            !((save.op == i.op && save.src[0].enc == reg::exec_lo) || saveexec))
            return false;
        a = k;
        const uint32_t from = insts[a].offset, to = i.offset;  // the region is (from, to]
        for (size_t j = 0; j < insts.size(); ++j) {
            const Inst& b = insts[j];
            if (!b.is_branch()) continue;
            const bool inside = j > a && j < r, into = b.target > from && b.target <= to;
            if (inside != into) return false;
        }
        if (!vwritten) return true;
        for (size_t q = r; q-- > a;) {
            const Inst& c = insts[q];
            const bool restore = c.op == i.op && c.ndst == 1 && c.dst[0].enc == reg::exec_lo && c.nsrc >= 1 &&
                                 c.src[0].enc == sx && !c.src[0].neg && !c.src[0].abs;
            if (!(q == a ? save.op == i.op : restore)) continue;
            size_t e = q + 1;
            while (e < r && !leaders.count(insts[e].offset) && !insts[e].is_branch() && !writes_exec(insts[e])) ++e;
            bool ok = true;
            for (size_t j = e; j < r && ok; ++j) ok = !writes(insts[j], v, 1);
            for (size_t j = a + 1; j < r && ok; ++j) {
                const Inst& b = insts[j];
                if (!b.is_branch()) continue;
                ok = j < q ? b.target <= c.offset : b.target >= insts[e].offset;
            }
            if (!ok) return false;  // an earlier q would leave a write of v after its segment
            a = e;
            return true;
        }
        return false;
    }
    // (translator 109) An if-region that restores EXEC at instruction r (s_mov exec, sX over the whole mask) whose save
    // is a (s_mov sX, exec or s_*_saveexec sX, the last writer of sX before r), with every branch that targets (a, r]
    // inside (a, r) and none leaving it (exec_region's shape, without its condition on a vector register): after r EXEC
    // is what it was after a, and every path into r ran (a, r) from a.
    bool exec_restore_region(size_t r, size_t& a) {
        const Inst& i = insts[r];
        const bool w64 = i.op == Op::s_mov_b64;
        if ((i.op != Op::s_mov_b32 && !w64) || w64 != (W == 64) || i.ndst != 1 || i.dst[0].enc != reg::exec_lo ||
            i.src[0].enc > 105 || i.src[0].neg || i.src[0].abs)
            return false;
        const uint32_t sx = i.src[0].enc, sw = w64 ? 2 : 1;
        size_t k = r;
        for (;;) {
            if (k == 0) return false;
            const Inst& j = insts[--k];
            if (j.op == Op::unknown || opaque_sgpr_use(j)) return false;
            bool w = false;
            for (unsigned q = 0; q < j.ndst; ++q)
                if (j.dst[q].enc < sx + sw && sx < j.dst[q].enc + std::max<uint32_t>(j.dst[q].width, 1)) w = true;
            if (w) break;
        }
        const Inst& save = insts[k];
        const bool saveexec = has(gfx10::name(save.op), "_saveexec_b") && (has(gfx10::name(save.op), "_b64") == w64);
        if (save.ndst != 1 || save.dst[0].enc != sx || save.dst[0].width != sw ||
            !((save.op == i.op && save.src[0].enc == reg::exec_lo) || saveexec))
            return false;
        const uint32_t from = save.offset, to = i.offset;
        for (size_t j = 0; j < insts.size(); ++j) {
            const Inst& b = insts[j];
            if (!b.is_branch() && !ends_program(b)) continue;
            const bool inside = j > k && j < r;
            if (ends_program(b)) {
                if (inside) return false;
                continue;
            }
            const bool into = b.target > from && b.target <= to;
            if (inside != into) return false;
        }
        a = k;
        return true;
    }
    // (translator 109) The instructions whose result a lane active at instruction `at` can read in vector register
    // `reg`, on every forward path into `at`. Walking back: a write ends a path's walk when EXEC has at most narrowed
    // since it (v_cmpx, s_and_saveexec: every lane active at `at` on that path ran it); a block start reached by
    // branches continues on each predecessor (a branch leaves EXEC as it is; a back edge: not decided); an if-region
    // that saves and restores EXEC (exec_restore_region) is crossed with each of its writes of the register taken as a
    // candidate (it may have written some of the lanes), on any path through it, and the walk continues before its
    // save. Any other EXEC write, a write of more or other registers than `reg`, an unknown or opaque instruction, the
    // program's entry: not decided (false). Writes of a lane regardless of EXEC (v_writelane) are ordinary candidates.
    bool vgpr_reaching_defs(uint32_t reg, size_t at, std::vector<size_t>& defs) {
        std::set<size_t> seen;
        int budget = 8192;
        return reaching_walk(reg, at, true, defs, seen, budget);
    }
    bool reaching_walk(uint32_t reg, size_t k, bool check_leader, std::vector<size_t>& defs, std::set<size_t>& seen, int& budget) {
        auto writes_reg = [&](const Inst& i, bool& whole) {
            bool hit = false;
            whole = false;
            for (unsigned j = 0; j < i.ndst; ++j) {
                const Operand& d = i.dst[j];
                if (d.enc <= reg && reg < d.enc + std::max<uint32_t>(d.width, 1)) {
                    hit = true;
                    whole = i.ndst == 1 && d.enc == reg && d.width == 1;
                }
            }
            return hit;
        };
        for (;;) {
            if (--budget < 0 || k == 0) return false;
            if (check_leader && leaders.count(insts[k].offset) && !falls_only(k - 1)) {
                if (!seen.insert(k).second) return true;  // (its paths are walked already)
                for (size_t j = 0; j < insts.size(); ++j) {
                    const Inst& b = insts[j];
                    if (!b.is_branch() || b.target != insts[k].offset) continue;
                    if (j >= k) return false;
                    if (!reaching_walk(reg, j + 1, false, defs, seen, budget)) return false;
                }
                const Inst& p = insts[k - 1];
                if (p.op == Op::s_branch || ends_program(p) || opaque_sgpr_use(p)) return true;  // no fall-through path
            }
            check_leader = true;
            const Inst& i = insts[--k];
            if (i.op == Op::unknown || opaque_sgpr_use(i)) return false;
            bool whole = false;
            if (writes_reg(i, whole)) {
                if (!whole) return false;
                defs.push_back(k);
                if (i.op != Op::v_writelane_b32) return true;  // (one lane, whatever EXEC is: the walk goes on)
                continue;
            }
            if (writes_exec(i) && !narrows_exec(i)) {
                size_t a = 0;
                if (!exec_restore_region(k, a)) return false;
                // a write on the straight start of the region (no block start, no EXEC write after the save) ran
                // under EXEC as the save left it, which every lane active after the restore was in: it ends the walk
                // (an s_*_saveexec save changes EXEC itself: only an s_mov save leaves it)
                // (and a later such write replaces an earlier one in every lane: only the last is a candidate)
                bool straight = insts[a].op == Op::s_mov_b32 || insts[a].op == Op::s_mov_b64, complete = false;
                const size_t before = defs.size();
                for (size_t j = a + 1; j < k; ++j) {
                    if (insts[j].op == Op::unknown || opaque_sgpr_use(insts[j])) return false;
                    if (leaders.count(insts[j].offset)) straight = false;
                    if (writes_reg(insts[j], whole)) {
                        if (!whole) return false;
                        const bool all_lanes = straight && insts[j].op != Op::v_writelane_b32;
                        if (all_lanes) defs.resize(before);
                        defs.push_back(j);
                        complete |= all_lanes;
                    }
                    if (writes_exec(insts[j]) || insts[j].is_branch()) straight = false;
                }
                if (complete) return true;
                k = a;  // (the save writes neither the register nor more than the saved mask)
                check_leader = true;
            }
        }
    }
    // (translator 109) What is proven about a binary32 value a lane reads: integral (a whole number or an infinity when
    // it is not NaN), nonnan, finite (when not NaN), quiet (not a signalling NaN: every arithmetic result is quiet).
    struct FloatFacts {
        bool integral = false, nonnan = false, finite = false, quiet = false;
    };
    static FloatFacts float_facts_of_bits(uint32_t b) {
        float v;
        memcpy(&v, &b, 4);
        FloatFacts r;
        r.nonnan = v == v;
        r.finite = std::isfinite(v);
        r.integral = !r.finite || std::floor(v) == v;
        r.quiet = r.nonnan || (b & 0x00400000u) != 0;
        return r;
    }
    // The facts of operand o as instruction `at` reads it in every lane active there (source modifiers abs and neg keep
    // all four). Vector registers through vgpr_reaching_defs and the rules of float_facts_def; scalar registers are not
    // followed (false).
    // One step budget for a whole proof (AUDIT S5: the walk's own 8,192 steps are per walk, and a proof follows up to
    // three operands per definition and several definitions per operand, 24 deep: exponential without a bound): every
    // float_facts call costs a step and every walk the steps it took; the proof's caller sets it and refuses by name
    // when `facts_spent` says the budget, not the program, ended the proof.
    static constexpr int kFactsBudget = 1 << 16;
    int facts_budget = kFactsBudget;
    bool facts_spent = false;
    bool float_facts(const Operand& o, size_t at, int depth, FloatFacts& r) {
        if (facts_budget-- <= 0) {
            facts_spent = true;
            return false;
        }
        if (o.is_const()) {
            r = float_facts_of_bits(o.const_bits());
            return true;
        }
        if (!o.is_vgpr() || o.width != 1 || depth <= 0) return false;
        std::vector<size_t> defs;
        static const bool dbg = getenv("XS_FACTS") != nullptr;
        const int cap = std::min(8192, facts_budget);
        int walk = cap;
        std::set<size_t> seen;
        const bool found = reaching_walk(o.enc, at, true, defs, seen, walk);
        facts_budget -= cap - std::max(walk, 0);
        if (!found && walk < 0 && cap < 8192) facts_spent = true;
        if (!found || defs.empty()) {
            if (dbg) fprintf(stderr, "float facts: v%u at +%#x: no reaching definitions\n", o.enc - 256, insts[at].offset);
            return false;
        }
        FloatFacts all{true, true, true, true};
        for (size_t k : defs) {
            FloatFacts d;
            if (!float_facts_def(k, depth - 1, d)) {
                if (dbg) fprintf(stderr, "float facts: v%u at +%#x: definition at +%#x not followed\n", o.enc - 256, insts[at].offset, insts[k].offset);
                return false;
            }
            if (dbg) fprintf(stderr, "float facts: v%u at +%#x: +%#x gives %d%d%d%d\n", o.enc - 256, insts[at].offset, insts[k].offset, d.integral, d.nonnan, d.finite, d.quiet);
            all.integral &= d.integral, all.nonnan &= d.nonnan, all.finite &= d.finite, all.quiet &= d.quiet;
        }
        r = all;
        return true;
    }
    // The facts of the result of instruction k (RDNA2 ISA 12.7-12.12): conversions from integers are finite whole
    // numbers; v_ceil/floor/trunc/rndne give whole numbers (NaN stays NaN); sums, differences, products and fused
    // multiply-adds of whole numbers are whole numbers (the exact result is an integer, and binary32 rounds an integer to
    // an integer); NaN only from a NaN operand, inf - inf or 0 * inf. V_MAX/MIN_F32 return the other operand when one is
    // NaN, a quieted signalling NaN in IEEE mode: nonnan when one operand is nonnan and the other quiet. v_cndmask picks
    // one operand. Output modifiers, clamp, SDWA, DPP and any other instruction: not followed.
    bool float_facts_def(size_t k, int depth, FloatFacts& r) {
        const Inst& i = insts[k];
        if (i.has_dpp || i.has_dpp8 || i.has_sdwa || i.omod || i.clamp || i.opsel) return false;
        FloatFacts a, b, c;
        auto src = [&](int q, FloatFacts& f) { return q < i.nsrc && float_facts(i.src[q], k, depth, f); };
        auto old = [&](FloatFacts& f) {  // the accumulator of v_fmac / v_mac: the register before k
            Operand d = i.dst[0];
            d.neg = d.abs = false;
            return float_facts(d, k, depth, f);
        };
        auto sum = [&](const FloatFacts& x, const FloatFacts& y) {
            FloatFacts s;
            s.integral = x.integral && y.integral;
            s.nonnan = x.nonnan && y.nonnan && (x.finite || y.finite);
            s.quiet = true;
            return s;
        };
        auto product = [&](const FloatFacts& x, const FloatFacts& y) {
            FloatFacts p;
            p.integral = x.integral && y.integral;
            p.nonnan = x.nonnan && y.nonnan && x.finite && y.finite;
            p.quiet = true;
            return p;
        };
        auto extremum = [&](const FloatFacts& x, const FloatFacts& y) {
            FloatFacts m;
            m.integral = x.integral && y.integral;
            m.nonnan = (x.nonnan && y.quiet) || (y.nonnan && x.quiet);
            m.finite = x.finite && y.finite;
            m.quiet = x.quiet && y.quiet;
            return m;
        };
        switch (i.op) {
            case Op::v_mov_b32:
                return src(0, r);
            case Op::v_cvt_f32_i32: case Op::v_cvt_f32_u32:
                r = {true, true, true, true};
                return true;
            case Op::v_ceil_f32: case Op::v_floor_f32: case Op::v_trunc_f32: case Op::v_rndne_f32:
                if (!src(0, a)) a = {};
                r.integral = true, r.nonnan = a.nonnan, r.finite = a.nonnan && a.finite, r.quiet = true;
                return true;
            case Op::v_add_f32: case Op::v_sub_f32: case Op::v_subrev_f32:
                if (!src(0, a) || !src(1, b)) return false;
                r = sum(a, b);
                return true;
            case Op::v_mul_f32:
                if (!src(0, a) || !src(1, b)) return false;
                r = product(a, b);
                return true;
            case Op::v_fma_f32:
                if (!src(0, a) || !src(1, b) || !src(2, c)) return false;
                r = sum(product(a, b), c);
                r.nonnan = a.nonnan && b.nonnan && c.nonnan && a.finite && b.finite && c.finite;
                return true;
            case Op::v_fmac_f32: case Op::v_mac_f32:
                if (!src(0, a) || !src(1, b) || !old(c)) return false;
                r = sum(product(a, b), c);
                r.nonnan = a.nonnan && b.nonnan && c.nonnan && a.finite && b.finite && c.finite;
                return true;
            case Op::v_max_f32: case Op::v_min_f32:
                if (!src(0, a) || !src(1, b)) return false;
                r = extremum(a, b);
                return true;
            case Op::v_max3_f32: case Op::v_min3_f32:
                if (!src(0, a) || !src(1, b) || !src(2, c)) return false;
                r = extremum(extremum(a, b), c);
                return true;
            case Op::v_cndmask_b32:
                if (!src(0, a) || !src(1, b)) return false;
                r.integral = a.integral && b.integral, r.nonnan = a.nonnan && b.nonnan;
                r.finite = a.finite && b.finite, r.quiet = a.quiet && b.quiet;
                return true;
            default:
                return false;
        }
    }
    // Bounds of an operand as instruction `at` reads it, in every lane active there (walking back, EXEC may only have
    // narrowed since the defining instruction, so each such lane ran it). Scalar operands: the current value at `at`
    // when `at` is the instruction being lowered.
    bool vbound(const Operand& o, size_t at, int depth, VBound& b) {
        if (o.neg || o.abs) return false;
        if (o.is_const()) {
            const uint32_t c = o.const_bits();
            b.max = c, b.tz = c ? (unsigned)std::countr_zero(c) : 32;
            return true;
        }
        if (o.enc <= 105 && at == in_index && st.s[o.enc].v == View::Data && st.s[o.enc].known) {
            const uint32_t c = st.s[o.enc].value;
            b.max = c, b.tz = c ? (unsigned)std::countr_zero(c) : 32;
            return true;
        }
        if (depth <= 0 || (!o.is_vgpr() && o.enc > 105) || o.width != 1) return false;
        const bool vgpr = o.is_vgpr();
        // the instruction that last wrote the register before `at`, on the only path into `at`
        size_t k = at;
        for (;;) {
            if (k == 0) return false;
            if (leaders.count(insts[k].offset) && !falls_only(k - 1)) return false;
            const Inst& i = insts[--k];
            if (i.op == Op::unknown || opaque_sgpr_use(i)) return false;
            bool hit = false;
            for (unsigned j = 0; j < i.ndst; ++j)
                if (i.dst[j].enc <= o.enc && o.enc < i.dst[j].enc + i.dst[j].width) hit = true;
            if (hit) break;
            if (vgpr && writes_exec(i) && !narrows_exec(i)) {
                size_t a = 0;
                if (!exec_region(k, o.enc, a)) return false;
                k = a;  // (the save itself writes neither the register nor EXEC)
            }
        }
        const Inst& i = insts[k];
        if (i.has_dpp || i.has_dpp8 || i.has_sdwa || i.omod || i.clamp || i.opsel || i.ndst != 1 || i.dst[0].enc != o.enc ||
            i.dst[0].width != 1)
            return false;
        if (vgpr && i.fmt != gfx10::Fmt::VOP1 && i.fmt != gfx10::Fmt::VOP2 && i.fmt != gfx10::Fmt::VOP3) return false;
        if (!vgpr && i.fmt != gfx10::Fmt::SOP1 && i.fmt != gfx10::Fmt::SOP2) return false;
        VBound a, c;
        auto src = [&](int q, VBound& r) { return q < i.nsrc && vbound(i.src[q], k, depth - 1, r); };
        auto konst = [&](int q, uint32_t& v) {
            if (q >= i.nsrc || !i.src[q].is_const() || i.src[q].neg || i.src[q].abs) return false;
            v = i.src[q].const_bits();
            return true;
        };
        auto fits = [&](uint64_t m, unsigned tz) {
            if (m > 0xffffffffull) return false;
            b.max = m, b.tz = std::min(tz, 32u);
            return true;
        };
        uint32_t s = 0;
        switch (i.op) {
            case Op::v_mov_b32: case Op::s_mov_b32:
                return src(0, b);
            case Op::v_bfe_u32: {  // bits [off, off + width) of src0; width (src2 & 31) and offset constants
                uint32_t off = 0, w = 0;
                if (!konst(1, off) || !konst(2, w)) return false;
                return fits(((uint64_t)1 << (w & 31)) - 1, 0);
            }
            case Op::s_bfe_u32: {  // src1: offset in bits [4:0], width in bits [22:16]
                if (!konst(1, s)) return false;
                const uint32_t w = (s >> 16) & 0x7f;
                return w < 32 && fits(((uint64_t)1 << w) - 1, 0);
            }
            case Op::v_and_b32: case Op::s_and_b32:
                for (int q = 0; q < 2; ++q)
                    if (konst(q, s)) return fits(s, s ? (unsigned)std::countr_zero(s) : 32);
                return false;
            case Op::v_min_u32: case Op::s_min_u32:
                for (int q = 0; q < 2; ++q)
                    if (konst(q, s)) return fits(s, 0);
                return false;
            case Op::v_lshlrev_b32:  // src0 is the shift
                if (!konst(0, s) || !src(1, a)) return false;
                return fits(a.max << (s & 31), a.tz + (s & 31));
            case Op::s_lshl_b32:
                if (!konst(1, s) || !src(0, a)) return false;
                return fits(a.max << (s & 31), a.tz + (s & 31));
            case Op::v_lshrrev_b32:
                if (!konst(0, s) || !src(1, a)) return false;
                return fits(a.max >> (s & 31), 0);
            case Op::v_mul_u32_u24:  // low 24 bits of each operand, low 32 bits of the product
                if (!src(0, a) || !src(1, c)) return false;
                return fits(std::min<uint64_t>(a.max, 0xffffff) * std::min<uint64_t>(c.max, 0xffffff), std::min(a.tz, 24u) + std::min(c.tz, 24u));
            case Op::v_mul_lo_u32: case Op::s_mul_i32:
                if (!src(0, a) || !src(1, c)) return false;
                return fits(a.max * c.max, a.tz + c.tz);
            case Op::v_add_nc_u32: case Op::s_add_u32:
                if (!src(0, a) || !src(1, c)) return false;
                return fits(a.max + c.max, std::min(a.tz, c.tz));
            case Op::v_lshl_add_u32: {  // (src0 << src1) + src2
                VBound d;
                if (!src(0, a) || !konst(1, s) || !src(2, d)) return false;
                if ((a.max << (s & 31)) > 0xffffffffull) return false;
                return fits((a.max << (s & 31)) + d.max, std::min(a.tz + (s & 31), d.tz));
            }
            default:
                return false;
        }
    }
    // (translator 74) The compiler's waterfall loop over a vector index, headed by instruction h:
    //   s_mov sM, exec  ...  h: v_readfirstlane sX, vI;  v_cmpx_eq exec, sX, vI;  body;  s_andn2_wrexec sM, sM;
    //   s_cbranch_scc1 h
    // EXEC at the head is sM (the save, then each tail's write); the body may only narrow it; the tail removes the
    // lanes that ran the body from sM. So a lane runs the body at most once, and in the lanes active at an instruction
    // of the body (`at`, before the tail) a vector register holds what it held when the loop was entered unless the
    // body wrote it before `at` in the same pass. Conditions: the tail's branch is the only branch to h, no branch
    // enters or leaves (h, tail], the body writes neither EXEC (but for the head's compare) nor sM, writes no vector
    // register regardless of EXEC (v_writelane), and sM is saved from EXEC on the straight path into h.
    bool waterfall_head(size_t h, size_t at, bool allow_wait = false) {
        if (h == 0 || h + 3 >= insts.size()) return false;
        const size_t first = h + (allow_wait && insts[h].op == Op::s_waitcnt);
        const Inst &rf = insts[first], &cx = insts[first + 1];
        if (rf.op != Op::v_readfirstlane_b32 || rf.ndst != 1 || rf.dst[0].enc > 105 || rf.nsrc < 1 || !rf.src[0].is_vgpr())
            return false;
        if ((cx.op != Op::v_cmpx_eq_i32 && cx.op != Op::v_cmpx_eq_u32) || cx.nsrc < 2 || cx.has_sdwa || cx.has_dpp ||
            cx.has_dpp8 || cx.src[0].neg || cx.src[0].abs || cx.src[1].neg || cx.src[1].abs)
            return false;
        const uint32_t sx = rf.dst[0].enc, vi = rf.src[0].enc;
        if (!((cx.src[0].enc == sx && cx.src[1].enc == vi) || (cx.src[0].enc == vi && cx.src[1].enc == sx))) return false;
        size_t tail = 0;
        int into = 0;
        for (size_t j = 0; j < insts.size(); ++j)
            if (insts[j].is_branch() && insts[j].target == insts[h].offset) tail = j, ++into;
        if (into != 1 || tail < h + 3 || at + 1 >= tail || insts[tail].op != Op::s_cbranch_scc1) return false;
        const Inst& w = insts[tail - 1];
        const bool w64 = w.op == Op::s_andn2_wrexec_b64;
        if ((w.op != Op::s_andn2_wrexec_b32 && !w64) || w.ndst != 1 || w.nsrc < 1 || w.dst[0].enc > 104 ||
            w.src[0].enc != w.dst[0].enc || w64 != (W == 64))
            return false;
        const uint32_t sm = w.dst[0].enc, sw = w64 ? 2 : 1;
        // (review N1) the head's readfirstlane must not write sM (the body scan starts after it): the tail would
        // remove lanes from the readfirstlane's value, not from the entry mask
        if (sx < sm + sw && sm < sx + 1) return false;
        auto writes_sm = [&](const Inst& j) {
            for (unsigned q = 0; q < j.ndst; ++q)
                if (j.dst[q].enc < sm + sw && sm < j.dst[q].enc + std::max<uint32_t>(j.dst[q].width, 1)) return true;
            return false;
        };
        for (size_t j = first + 2; j + 1 < tail; ++j) {
            const Inst& b = insts[j];
            if (b.is_branch() || ends_program(b) || opaque_sgpr_use(b) || writes_exec(b) || writes_sm(b) ||
                b.op == Op::v_writelane_b32)
                return false;
        }
        for (const Inst& b : insts)
            if (b.is_branch() && b.target > insts[h].offset && b.target <= insts[tail].offset) return false;
        // the save: s_mov sM, exec on the straight path into h, EXEC unchanged since
        for (size_t k = h;;) {
            if (k == 0) return false;
            const Inst& j = insts[--k];
            if (j.is_branch() || ends_program(j) || opaque_sgpr_use(j) || writes_exec(j)) return false;
            if (writes_sm(j))
                return j.op == (w64 ? Op::s_mov_b64 : Op::s_mov_b32) && j.ndst == 1 && j.dst[0].enc == sm &&
                       j.nsrc >= 1 && j.src[0].enc == reg::exec_lo;
            if (leaders.count(j.offset)) return false;
        }
    }
    // Four dwords can be the prefix of an image descriptor. Arithmetic alone
    // cannot establish its type. A second waterfall must load a Texture1D
    // through the same base and per-lane index under the same incoming EXEC.
    size_t width_select = SIZE_MAX;
    size_t width_image = SIZE_MAX;
    Val heap_width;
    bool lower_heap_image_width(const Operand& d, Val index) {
        const size_t k = in_index;
        if (W != 32 || g.stage != HwStage::CS || k < 4 || k + 18 >= insts.size() ||
            in->op != Op::s_load_dwordx4 || in->imm || in->rsrc.enc > 104 ||
            insts[k+1].op != Op::s_waitcnt || insts[k+2].op != Op::s_bfe_u32) return false;
        const unsigned base = in->rsrc.enc, word = d.enc;
        const unsigned lane_index = insts[k-3].src[0].enc;
        const unsigned low = insts[k+2].dst[0].enc;
        if (word > 102 || low > 105 || (low >= word && low < word + 4)) return false;
        auto binary = [&](size_t at, Op op, unsigned dst, unsigned a, unsigned b, bool literal) {
            const Inst& i = insts[at];
            return i.op == op && i.ndst == 1 && i.dst[0].enc == dst && i.nsrc == 2 && i.src[0].enc == a &&
                   (literal ? i.src[1].is_const() && i.src[1].const_bits() == b : i.src[1].enc == b);
        };
        const Inst& cmp = insts[k+8];
        const Inst& sel = insts[k+9];
        const Inst& move = insts[k+10];
        if (!binary(k+2, Op::s_bfe_u32, low, word+1, 0x2001e, true) ||
            !binary(k+3, Op::s_add_u32, low, low, 1, true) ||
            !binary(k+4, Op::s_and_b32, word+2, word+2, 0x3fff, true) ||
            !binary(k+5, Op::s_lshl2_add_u32, word+2, word+2, low, false) ||
            !binary(k+6, Op::s_bfe_u32, word+3, word+3, 0x4000c, true) ||
            !binary(k+7, Op::s_lshr_b32, word+2, word+2, word+3, false) ||
            cmp.op != Op::s_cmp_eq_i32 || cmp.src[0].enc != word+1 || !is_zero(cmp.src[1]) ||
            sel.op != Op::s_cselect_b32 || sel.dst[0].enc != word+2 || !is_zero(sel.src[0]) || sel.src[1].enc != word+2 ||
            move.op != Op::v_mov_b32 || move.ndst != 1 || !move.dst[0].is_vgpr() || move.nsrc != 1 ||
            move.src[0].enc != word+2 || move.has_sdwa || move.has_dpp || move.has_dpp8 || move.src[0].neg || move.src[0].abs)
            return false;
        auto head = [&](size_t h) {
            const Inst& rf = insts[h];
            const Inst& cx = insts[h+1];
            return rf.op == Op::v_readfirstlane_b32 && rf.src[0].enc == lane_index && !rf.has_sdwa &&
                   !rf.has_dpp && !rf.has_dpp8 && !rf.src[0].neg && !rf.src[0].abs &&
                   (cx.op == Op::v_cmpx_eq_i32 || cx.op == Op::v_cmpx_eq_u32) && cx.dst[0].enc == reg::exec_lo &&
                   cx.src[0].enc == rf.dst[0].enc && cx.src[1].enc == lane_index &&
                   binary(h+2, Op::s_lshl_b32, rf.dst[0].enc, rf.dst[0].enc, 5, true) &&
                   insts[h+3].soffset.enc == rf.dst[0].enc && insts[h+3].rsrc.enc == base && !insts[h+3].imm;
        };
        const size_t h = k - 3 - (insts[k-4].op == Op::s_waitcnt && insts[k+12].target == insts[k-4].offset);
        if (!head(k-3) || insts[k+12].op != Op::s_cbranch_scc1 || insts[k+12].target != insts[h].offset ||
            !waterfall_head(h, k+9, true)) return false;
        size_t restore = k+13;
        if (insts[restore].op == Op::s_inst_prefetch) ++restore;
        const Inst& mov = insts[restore];
        if (mov.op != Op::s_mov_b32 || mov.dst[0].enc != reg::exec_lo || mov.src[0].enc > 105) return false;
        const unsigned saved = mov.src[0].enc;
        auto writes = [](const Inst& i, unsigned reg, unsigned count) {
            for (unsigned q = 0; q < i.ndst; ++q) {
                const auto& dst = i.dst[q];
                if (dst.enc < reg + count && dst.enc + dst.width > reg) return true;
            }
            return false;
        };
        // On entry the first loop received precisely the mask restored here.
        // The save must survive both loops, as must the heap base and index.
        size_t entry = h;
        while (entry && !writes_exec(insts[entry-1])) {
            const Inst& i = insts[--entry];
            if (i.is_branch() || ends_program(i) || opaque_sgpr_use(i) || writes(i, saved, 1) || leaders.count(i.offset)) return false;
        }
        if (!entry || insts[entry-1].op != Op::s_mov_b32 || insts[entry-1].dst[0].enc != reg::exec_lo ||
            insts[entry-1].src[0].enc != saved) return false;
        size_t next = restore+1;
        while (next+5 < insts.size() && insts[next].op != Op::v_readfirstlane_b32) {
            const Inst& i = insts[next++];
            if (i.is_branch() || ends_program(i) || opaque_sgpr_use(i) || writes_exec(i)) return false;
        }
        if (next+5 >= insts.size() || !head(next) || insts[next+3].op != Op::s_load_dwordx8) return false;
        size_t image = next+4;
        while (image < insts.size() && (insts[image].op == Op::s_waitcnt || insts[image].op == Op::s_clause)) ++image;
        const unsigned full = insts[next+3].dst[0].enc;
        if (image == insts.size() || insts[image].op != Op::image_load || insts[image].dim != 0 ||
            insts[image].rsrc.enc != full || !waterfall_head(next, image)) return false;
        for (size_t j = h; j <= image; ++j) {
            const Inst& i = insts[j];
            if (writes(i, lane_index, 1) || writes(i, base, 2) || writes(i, saved, 1)) return false;
        }
        // The second loop may iterate after the first image load. No iteration
        // may change the index or the base used by the remaining lanes.
        for (size_t j = image+1; j < insts.size() && !insts[j].is_branch(); ++j)
            if (writes(insts[j], lane_index, 1) || writes(insts[j], base, 2)) return false;
        const int res = resource(0, 0xff, 5, full | (1u << 8));
        auto& r = f.resources[res];
        r.kind = 1;
        r.heap_shift = 5;
        Val query_guard = guard;
        if (wave) {
            // The first lane's index is a wave scalar; the comparison in the
            // proven waterfall makes every active lane use this same entry.
            // The dimension query is uniform and must not access a heap on
            // an empty EXEC. A lane bit cannot guard a scalar wave statement.
            query_guard = btmp();
            S(Opc::CmpNe, query_guard, Val::s(reg::exec_lo), Val::imm(0));
            f.wave_heap_width = true;
        }
        const Val dims = Val::q(in->offset);
        auto& info = S(Opc::ImgInfo, dims, Val::imm(0));
        info.res = res;
        info.ri = index;
        info.guard = query_guard;
        heap_width = tmp();
        S(Opc::Extract, heap_width, dims).imm = 0;
        width_select = k+9;
        width_image = image;
        for (unsigned w = 0; w < 4; ++w) st.s[word+w] = {View::Conflict, -1};
        return true;
    }

    // (translator 74) The compiler's else: instruction e is s_andn2 exec, sS, exec, reached by falling out of the
    // then-part (c, e) and by the s_cbranch_execz at c that skips it. EXEC after e is sS & ~T, T the EXEC that falls
    // into e (none on the branch: EXEC was 0). The walk of a vector register v back from e may skip the then-part and
    // continue where EXEC was sS (instruction P before c) when:
    // - every EXEC in the then-part stays inside E_c (EXEC after c) and T = E_c: its EXEC writes only narrow, or are
    //   s_andn2_wrexec sX, sX / s_mov exec, sX of registers the part writes only as s_mov sX, exec or by that wrexec
    //   (after such a save), and the last of them restores a register saved once, before EXEC first changed there; the
    //   part has only backward branches within itself, no branch from outside enters it, and it does not write sS.
    //   Then no lane active after e ran a write of the then-part, whatever it wrote into v;
    // - between P (s_mov exec, sS; s_mov sS, exec; or s_and_saveexec sS) and c the path is straight, EXEC only
    //   narrows and sS is not written; v may be written there only before the first narrowing (the lanes after e
    //   need not be active after it). `resume`: where the walk continues (it next looks at the instruction before).
    bool else_entry(size_t e, uint32_t v, size_t& resume) {
        const Inst& x = insts[e];
        const bool w64 = W == 64;
        const Op mov = w64 ? Op::s_mov_b64 : Op::s_mov_b32, wrexec_op = w64 ? Op::s_andn2_wrexec_b64 : Op::s_andn2_wrexec_b32;
        if (x.op != (w64 ? Op::s_andn2_b64 : Op::s_andn2_b32) || x.ndst != 1 || x.dst[0].enc != reg::exec_lo ||
            x.nsrc < 2 || x.src[1].enc != reg::exec_lo || x.src[0].enc > 104 || x.src[0].neg || x.src[0].abs)
            return false;
        const uint32_t ss = x.src[0].enc, sw = w64 ? 2 : 1;
        auto writes_reg = [](const Inst& j, uint32_t r, uint32_t w) {
            for (unsigned q = 0; q < j.ndst; ++q)
                if (j.dst[q].enc < r + w && r < j.dst[q].enc + std::max<uint32_t>(j.dst[q].width, 1)) return true;
            return false;
        };
        auto is_save = [&](const Inst& j) {
            return j.op == mov && j.ndst == 1 && j.dst[0].enc <= 104 && j.nsrc >= 1 && j.src[0].enc == reg::exec_lo;
        };
        auto is_wrexec = [&](const Inst& j) {
            return j.op == wrexec_op && j.ndst == 1 && j.nsrc >= 1 && j.dst[0].enc <= 104 && j.src[0].enc == j.dst[0].enc;
        };
        size_t c = 0;
        int into = 0;
        for (size_t j = 0; j < insts.size(); ++j)
            if (insts[j].is_branch() && insts[j].target == x.offset) c = j, ++into;
        if (into != 1 || c >= e || insts[c].op != Op::s_cbranch_execz) return false;
        const uint32_t lo = insts[c].offset + 1, hi = x.offset;  // the then-part's code: (c, e)
        for (size_t j = 0; j < insts.size(); ++j) {
            const Inst& b = insts[j];
            if (!b.is_branch()) continue;
            const bool inside = j > c && j < e, to_inside = b.target >= lo && b.target < hi;
            if (inside && (!to_inside || b.target > b.offset)) return false;
            if (!inside && j != c && to_inside) return false;
        }
        std::map<uint32_t, int> kind;  // per SGPR the part writes: 1 only saves of EXEC and own wrexecs, 2 anything else
        for (size_t j = c + 1; j < e; ++j) {
            const Inst& i = insts[j];
            for (unsigned q = 0; q < i.ndst; ++q)
                for (uint32_t w = 0; w < std::max<uint32_t>(i.dst[q].width, 1); ++w)
                    if (i.dst[q].enc + w <= 105) {
                        int& m = kind[i.dst[q].enc + w];
                        m = std::max(m, is_save(i) || is_wrexec(i) ? 1 : 2);
                    }
        }
        std::set<uint32_t> saved_first, saved;  // saved while EXEC was still E_c; saved so far (program order)
        bool changed = false;
        size_t last = 0;
        for (size_t j = c + 1; j < e; ++j) {
            const Inst& i = insts[j];
            if (ends_program(i) || opaque_sgpr_use(i) || writes_reg(i, ss, sw)) return false;
            if (i.op == Op::v_writelane_b32 && writes_reg(i, v, 1)) return false;  // a lane written whatever EXEC is
            if (writes_exec(i)) {
                const uint32_t src = i.nsrc >= 1 ? i.src[0].enc : ~0u;
                const bool restore = i.op == mov && i.ndst == 1 && i.dst[0].enc == reg::exec_lo && src <= 104;
                const bool own = (is_wrexec(i) || restore) && saved.count(src) && kind[src] == 1 &&
                                 (!w64 || kind[src + 1] == 1);
                if (!narrows_exec_any(i) && !own) return false;
                changed = true;
                last = j;
            }
            if (is_save(i)) {
                if (!changed) saved_first.insert(i.dst[0].enc);
                saved.insert(i.dst[0].enc);
            }
        }
        if (changed) {
            const Inst& r = insts[last];
            if (r.op != mov || r.dst[0].enc != reg::exec_lo || !saved_first.count(r.src[0].enc)) return false;
            int n = 0;
            size_t at = 0;
            for (size_t j = c + 1; j < e; ++j)
                if (writes_reg(insts[j], r.src[0].enc, sw)) ++n, at = j;
            if (n != 1) return false;
            // (review B2) n counts static writes: a branch back to or before the save would run it again after EXEC
            // narrowed, and the restore would put back the narrower mask (T != E_c). The part's branches are backward
            // and stay inside it (checked above), so with none targeting [lo, save] the save runs once per entry.
            for (size_t j = c + 1; j < e; ++j)
                if (insts[j].is_branch() && insts[j].target <= insts[at].offset) return false;
        }
        // back from c to P, where EXEC was sS
        size_t first_narrow = c, last_vwrite = 0;
        bool vwrite = false;
        for (size_t j = c;;) {
            if (j == 0) return false;
            // (review B1) c included: a branch to c would arrive with another EXEC (e.g. 0 after a loop), and the
            // scan above only covers targets in (c, e)
            if (leaders.count(insts[j].offset)) return false;
            const Inst& i = insts[--j];
            if (i.is_branch() || ends_program(i) || opaque_sgpr_use(i) || i.op == Op::unknown) return false;
            const bool saveexec = i.op == (w64 ? Op::s_and_saveexec_b64 : Op::s_and_saveexec_b32) && i.ndst >= 1 &&
                                  i.dst[0].enc == ss;
            const bool p = i.op == mov && i.ndst == 1 && i.nsrc >= 1 &&
                           ((i.dst[0].enc == reg::exec_lo && i.src[0].enc == ss) || (i.dst[0].enc == ss && i.src[0].enc == reg::exec_lo));
            if (p || saveexec) {
                if (saveexec) {
                    if (vwrite) return false;  // everything after the save ran under the narrowed EXEC
                    resume = j;
                } else {
                    if (vwrite && last_vwrite > first_narrow) return false;
                    resume = first_narrow;
                }
                return true;
            }
            if (writes_reg(i, ss, sw)) return false;
            if (writes_exec(i)) {
                if (!narrows_exec_any(i)) return false;
                first_narrow = j;
            }
            if (writes_reg(i, v, 1)) {
                if (!vwrite) last_vwrite = j;
                vwrite = true;
            }
        }
    }
    // (translator 74) The number of low bits that are zero in every lane active at `at` (0 when nothing is proven),
    // modulo 2^32 like the hardware's arithmetic: the alignment of a computed byte offset. The walk is vbound's; a
    // vector register may also be followed out of a waterfall loop (waterfall_head).
    unsigned vtz(const Operand& o, size_t at, int depth) {
        if (o.neg || o.abs) return 0;
        auto ctz = [](uint32_t c) { return c ? (unsigned)std::countr_zero(c) : 32u; };
        if (o.is_const()) return ctz(o.const_bits());
        if (o.enc <= 105 && at == in_index && st.s[o.enc].v == View::Data && st.s[o.enc].known) return ctz(st.s[o.enc].value);
        if (depth <= 0 || (!o.is_vgpr() && o.enc > 105) || o.width != 1) return 0;
        const bool vgpr = o.is_vgpr();
        size_t k = at;
        for (;;) {
            if (k == 0) return 0;
            if (leaders.count(insts[k].offset) && !falls_only(k - 1) && !(vgpr && waterfall_head(k, at))) return 0;
            const Inst& i = insts[--k];
            if (i.op == Op::unknown || opaque_sgpr_use(i)) return 0;
            bool hit = false;
            for (unsigned j = 0; j < i.ndst; ++j)
                if (i.dst[j].enc <= o.enc && o.enc < i.dst[j].enc + i.dst[j].width) hit = true;
            if (hit) break;
            if (vgpr && writes_exec(i) && !narrows_exec_any(i)) {
                size_t a = 0;
                if (!exec_region(k, o.enc, a, true) && !else_entry(k, o.enc, a)) return 0;
                k = a;
            }
        }
        const Inst& i = insts[k];
        const bool carry_out = i.op == Op::v_add_co_u32 && i.ndst == 2;
        if (i.has_dpp || i.has_dpp8 || i.has_sdwa || i.omod || i.clamp || i.opsel || (i.ndst != 1 && !carry_out) ||
            i.dst[0].enc != o.enc || i.dst[0].width != 1)
            return 0;
        if (vgpr && i.fmt != gfx10::Fmt::VOP1 && i.fmt != gfx10::Fmt::VOP2 && i.fmt != gfx10::Fmt::VOP3) return 0;
        if (!vgpr && i.fmt != gfx10::Fmt::SOP1 && i.fmt != gfx10::Fmt::SOP2) return 0;
        auto t = [&](int q) { return q < i.nsrc ? vtz(i.src[q], k, depth - 1) : 0u; };
        auto konst = [&](int q, uint32_t& v) {
            if (q >= i.nsrc || !i.src[q].is_const() || i.src[q].neg || i.src[q].abs) return false;
            v = i.src[q].const_bits();
            return true;
        };
        auto cap = [](unsigned x) { return std::min(x, 32u); };
        uint32_t s = 0;
        switch (i.op) {
            case Op::v_mov_b32: case Op::s_mov_b32: return t(0);
            case Op::v_and_b32: case Op::s_and_b32: return std::max(t(0), t(1));
            case Op::v_or_b32: case Op::s_or_b32: case Op::v_xor_b32: case Op::s_xor_b32:
            case Op::v_add_nc_u32: case Op::s_add_u32: case Op::s_add_i32: case Op::v_add_co_u32:
            case Op::v_sub_nc_u32: case Op::v_subrev_nc_u32: case Op::s_sub_u32:
                return std::min(t(0), t(1));
            case Op::v_add3_u32: case Op::v_or3_b32: return std::min({t(0), t(1), t(2)});
            case Op::v_and_or_b32: return std::min(std::max(t(0), t(1)), t(2));
            case Op::v_lshlrev_b32: return konst(0, s) ? cap(t(1) + (s & 31)) : 0;
            case Op::s_lshl_b32: return konst(1, s) ? cap(t(0) + (s & 31)) : 0;
            case Op::s_lshl1_add_u32: return std::min(cap(t(0) + 1), t(1));
            case Op::s_lshl2_add_u32: return std::min(cap(t(0) + 2), t(1));
            case Op::v_lshl_add_u32: return konst(1, s) ? std::min(cap(t(0) + (s & 31)), t(2)) : 0;
            case Op::v_lshl_or_b32: return konst(1, s) ? std::min(cap(t(0) + (s & 31)), t(2)) : 0;
            case Op::v_add_lshl_u32: return konst(2, s) ? cap(std::min(t(0), t(1)) + (s & 31)) : 0;
            case Op::v_mul_lo_u32: case Op::s_mul_i32: return cap(t(0) + t(1));
            case Op::v_mul_u32_u24: return cap(std::min(t(0), 24u) + std::min(t(1), 24u));
            case Op::v_mad_u32_u24: return std::min(cap(std::min(t(0), 24u) + std::min(t(1), 24u)), t(2));
            default: return 0;
        }
    }
    // Prove native W32 EXEC is nonempty at the point of a uniform vector
    // address computation. Follow all incoming edges, tracing exact saved
    // masks backwards. A finite execution must reach an entry or a tested
    // nonempty edge; revisiting a state adds no new predecessor obligations.
    bool pc_nonempty(size_t at) {
        if (W != 32 || g.stage != HwStage::CS) return false;
        if (live_in.empty()) compute_live_in();
        std::vector<std::vector<std::pair<size_t, bool>>> pred(insts.size());
        for (size_t k = 0; k < insts.size(); ++k) {
            const Inst& i = insts[k];
            if (i.is_branch()) {
                const auto t = index_of(i.target);
                if (t >= insts.size()) return false;
                pred[t].push_back({k, true});
            }
            if (k + 1 < insts.size() && i.op != Op::s_branch && !ends_program(i))
                pred[k+1].push_back({k, false});
        }
        std::vector<std::pair<size_t, unsigned>> todo{{at, reg::exec_lo}};
        std::set<std::pair<size_t, unsigned>> seen;
        while (!todo.empty()) {
            const auto [k, r] = todo.back(); todo.pop_back();
            if (!seen.emplace(k, r).second) continue;
            if (seen.size() > 16384 || k >= insts.size()) return false;
            if (!k && r != reg::exec_lo) return false;
            for (const auto [j, taken] : pred[k]) {
                const Inst& i = insts[j];
                if (opaque_sgpr_use(i)) return false;
                if (r == reg::exec_lo &&
                    ((i.op == Op::s_cbranch_execz && !taken) || (i.op == Op::s_cbranch_execnz && taken))) continue;
                bool written = r == reg::exec_lo && writes_exec(i);
                for (unsigned a = 0; a < i.ndst; ++a)
                    written |= i.dst[a].enc <= r && r < i.dst[a].enc + i.dst[a].width;
                if (!written) { todo.emplace_back(j, r); continue; }
                if (i.op == Op::s_mov_b32 && i.ndst == 1 && i.dst[0].enc == r && i.dst[0].width == 1 && i.nsrc == 1) {
                    const auto& src = i.src[0];
                    if (src.is_const() && src.const_bits()) continue;
                    if (src.width == 1 && (src.enc <= 105 || src.enc == reg::exec_lo)) { todo.emplace_back(j, src.enc); continue; }
                }
                if (r <= 105 && i.op == Op::s_and_saveexec_b32 && i.ndst == 1 && i.dst[0].enc == r && i.dst[0].width == 1) { todo.emplace_back(j, reg::exec_lo); continue; }
                return false;
            }
        }
        return true;
    }
    static bool pc_plain(const Inst& i) {
        if (i.has_dpp || i.has_dpp8 || i.has_sdwa || i.clamp || i.omod || i.opsel) return false;
        for (unsigned a = 0; a < i.nsrc; ++a) if (i.src[a].neg || i.src[a].abs) return false;
        return true;
    }
    // The scalar table variant computes a uniform byte offset with a vector
    // multiply/shift before s_getpc clobbers its source. Capture the scalar
    // value here (including inactive host lanes) only for the whole, local
    // PC-add/readfirstlane/load sequence. The ordinary vector forms stay
    // unchanged, and each load rechecks the exact address pair and extent.
    void pc_scalar_capture() {
        if (W != 32 || g.stage != HwStage::CS || in->op != Op::v_mul_u32_u24 || !pc_plain(*in) ||
            in->ndst != 1 || !in->dst[0].is_vgpr() || in->nsrc != 2 || in_index + 9 >= insts.size()) return;
        const size_t k = in_index;
        auto op = [&](size_t n, Op o) { return k+n < insts.size() && insts[k+n].op == o && pc_plain(insts[k+n]); };
        auto load_shape = [&](size_t a) {
            if (!op(a, Op::v_add_co_u32) || !op(a+1, Op::v_addc_co_u32) || !op(a+2, Op::v_readfirstlane_b32) ||
                !op(a+3, Op::v_readfirstlane_b32) || k+a+4 >= insts.size()) return false;
            const Inst& l = insts[k+a+4];
            if (l.fmt != gfx10::Fmt::SMEM || l.soffset.enc != reg::null || !starts(gfx10::name(l.op), "s_load_dword")) return false;
            const Inst& add = insts[k+a];
            return add.src[0].enc == in->dst[0].enc || add.src[1].enc == in->dst[0].enc;
        };
        if (!op(1, Op::s_getpc_b64) || !op(2, Op::s_add_u32) || !op(3, Op::s_addc_u32) ||
            !op(4, Op::v_lshlrev_b32) || !load_shape(5)) return;
        const Inst& sh = insts[k+4];
        if (sh.ndst != 1 || sh.dst[0].enc != in->dst[0].enc || sh.nsrc != 2 || sh.src[1].enc != in->dst[0].enc ||
            !sh.src[0].is_const() || sh.src[0].const_bits() >= 32) return;
        const bool second = op(10, Op::s_getpc_b64) && op(11, Op::s_add_u32) && op(12, Op::s_addc_u32) && load_shape(13) &&
            insts[k+5].dst[0].enc != in->dst[0].enc && insts[k+6].dst[0].enc != in->dst[0].enc;
        const size_t last = second ? 17 : 9;
        for (size_t n = 0; n < last; ++n) if (!falls_only(k+n) || writes_exec(insts[k+n])) return;
        VBound a, b;
        for (const auto& src : {in->src[0], in->src[1]})
            if (!src.is_const() && (src.enc > 105 || src.width != 1 || st.s[src.enc].v != View::Data ||
                st.s[src.enc].umask || partial_reg(st, src.enc))) return;
        if (!vbound(in->src[0], k, 10, a) || !vbound(in->src[1], k, 10, b) || a.max > 0xffffff || b.max > 0xffffff ||
            a.max * b.max > (0xffffffffull >> sh.src[0].const_bits()) || !pc_nonempty(k)) return;
        Val prod = tmp(), off = tmp();
        S(Opc::Mul, prod, use32(in->src[0]), use32(in->src[1]));
        S(Opc::Shl, off, prod, Val::imm(sh.src[0].const_bits()));
        pc_scalar_offsets[k+5] = off;
        if (second) pc_scalar_offsets[k+13] = off;
    }
    bool pc_scalar_read() {
        if (in->op != Op::v_readfirstlane_b32 || !pc_plain(*in) || in->ndst != 1 || in->dst[0].enc > 105 ||
            in->nsrc != 1 || !in->src[0].is_vgpr()) return false;
        auto it = vpc.find(in->src[0].enc - 256);
        if (it == vpc.end() || !vpc_pairs[it->second.first].scalar) return false;
        const size_t k = in_index, n = it->second.first;
        if (!it->second.second) {
            if (k+2 >= insts.size() || !falls_only(k) || !falls_only(k+1)) return false;
            const Inst& h = insts[k+1], &l = insts[k+2];
            if (h.op != Op::v_readfirstlane_b32 || !pc_plain(h) || h.ndst != 1 || h.dst[0].enc != in->dst[0].enc+1 ||
                h.nsrc != 1 || !h.src[0].is_vgpr() || h.dst[0].enc > 105 || l.fmt != gfx10::Fmt::SMEM ||
                l.ndst != 1 || l.rsrc.enc != in->dst[0].enc || l.rsrc.width != 2 || l.soffset.enc != reg::null ||
                !starts(gfx10::name(l.op), "s_load_dword")) return false;
            auto other = vpc.find(h.src[0].enc - 256);
            if (other == vpc.end() || other->second != std::pair<size_t,bool>{n,true}) return false;
            if (live_in.empty()) compute_live_in();
            for (unsigned r = in->dst[0].enc; r < in->dst[0].enc + 2; ++r)
                if ((r < l.dst[0].enc || r >= l.dst[0].enc+l.dst[0].width) && live_in[k+3].test(r)) return false;
            pc_scalar_consumers[k+2] = n;
        } else {
            auto last = pc_scalar_consumers.find(k+1);
            if (last == pc_scalar_consumers.end() || last->second != n) return false;
        }
        set_data(in->dst[0].enc);
        st.s[in->dst[0].enc] = {View::Undef, -2}; // native address has no host numerical representation
        return true;
    }
    bool pc_scalar_load() {
        auto it = pc_scalar_consumers.find(in_index);
        if (it == pc_scalar_consumers.end()) return false;
        const VPcPair& p = vpc_pairs[it->second];
        const Operand& d = in->dst[0];
        if (in->glc || in->slc || in->dlc || in->tfe || d.enc+d.width > 106 || p.tz < 2 || (p.base & 3) ||
            smem_displacement(*in) < 0) refuse("s_getpc_b64 uniform scalar table load is not proven");
        const uint32_t delta = uint32_t(smem_displacement(*in)) & ~3u;
        if (uint64_t(p.base)+delta+p.max+4u*d.width > g.code.size()) refuse("s_getpc_b64 uniform scalar table load outside program bytes");
        // Nearby PC loads often address different fields of one immutable
        // table. Reuse an exact suffix rather than emit two nearly identical
        // static arrays (both contents and offset are checked).
        const size_t words = (g.code.size()-p.base)/4;
        uint32_t table = uint32_t(f.program_tables.size()), bias = 0;
        for (uint32_t t = 0; t < f.program_tables.size(); ++t) {
            const auto& a = f.program_tables[t];
            if (a.size() >= words && (a.size()-words)*4 <= UINT32_MAX &&
                !memcmp(a.data()+a.size()-words,g.code.data()+p.base,words*4)) {
                table=t; bias=uint32_t((a.size()-words)*4); break;
            }
        }
        if (table == f.program_tables.size()) {
            std::vector<uint32_t> a(words);
            if (words) memcpy(a.data(),g.code.data()+p.base,words*4);
            f.program_tables.push_back(std::move(a));
        }
        if (uint64_t(bias)+delta+4ull*d.width > UINT32_MAX) refuse("s_getpc_b64 scalar table offset exceeds 32 bits");
        for (unsigned r=0;r<d.width;++r) S(Opc::ProgramLoad,def32(d,r),p.off,Val::imm(bias+delta+4*r)).imm=table;
        return true;
    }
    // v_add_co_u32 lo, carry, X, pc_lo: the low half of a program address in a vector register
    bool vpc_add() {
        if (in->op != Op::v_add_co_u32 || in->ndst != 2 || !in->dst[0].is_vgpr() || in->has_dpp || in->has_dpp8 ||
            in->has_sdwa || in->clamp || in->omod)
            return false;
        for (int q = 0; q < 2; ++q) {
            const Operand& p = in->src[q];
            if (p.enc > 105 || st.s[p.enc].v != View::PcLow || p.neg || p.abs) continue;
            const Operand& x = in->src[1 - q];
            // (performance gate, CONTRIBUTING.md: the programs this enables in the wave model are not measured yet)
            if (wave && !pc_scalar_offsets.count(in_index)) refuse("s_getpc_b64 vector table address in the wave model (GPU time not measured)");
            VBound b;
            if (!vbound(x, in_index, 10, b))
                refuse("s_getpc_b64 address plus a vector offset whose range is not proven");
            VPcPair pair;
            pair.base = st.s[p.enc].value, pair.idx = st.s[p.enc].idx, pair.lo = in->dst[0].enc - 256;
            pair.carry = in->dst[1].enc, pair.carry_w = in->dst[1].width, pair.at = in_index;
            pair.max = b.max, pair.tz = b.tz;
            auto scalar = pc_scalar_offsets.find(in_index);
            if (scalar != pc_scalar_offsets.end()) pair.off = scalar->second, pair.scalar = true, f.pc_scalar_table = true;
            else {
                pair.off = tmp();
                L(Opc::Copy, pair.off, use32(x));
            }
            vpc_pairs.push_back(pair);
            vpc[pair.lo] = {vpc_pairs.size() - 1, false};
            vpc_now = true;
            vpc_carry_undefined();
            return true;
        }
        return false;
    }
    // the carry of an address add: unknown on the host (it depends on the program's address); only its add reads it
    void vpc_carry_undefined() {
        for (uint32_t w = 0; w < in->dst[1].width; ++w) {
            const uint32_t r = in->dst[1].enc + w;
            if (r >= 108) refuse("s_getpc_b64 address add with its carry in an unsupported register");
            set_data(r);
            st.s[r] = {View::Undef, -1};
        }
    }
    // v_add_co_ci_u32 hi, carry', 0, pc_hi, carry: the high half
    bool vpc_add_high() {
        if (in->op != Op::v_addc_co_u32 || in->ndst != 2 || !in->dst[0].is_vgpr() || in->nsrc < 3 || in->has_dpp ||
            in->has_dpp8 || in->has_sdwa || in->clamp || in->omod)
            return false;
        for (int q = 0; q < 2; ++q) {
            const Operand& p = in->src[q];
            if (p.enc > 105 || st.s[p.enc].v != View::PcHigh) continue;
            if (!is_zero(in->src[1 - q]) || p.neg || p.abs) refuse("s_getpc_b64 high half added to something other than 0");
            // the pair whose carry this is, unwritten since its add
            for (size_t n = vpc_pairs.size(); n-- > 0;) {
                VPcPair& pair = vpc_pairs[n];
                if (pair.hi || pair.idx != st.s[p.enc].idx || in->src[2].enc != pair.carry || in->src[2].width != pair.carry_w)
                    continue;
                for (size_t k = pair.at + 1; k < in_index; ++k)
                    for (unsigned j = 0; j < insts[k].ndst; ++j)
                        if (insts[k].dst[j].enc < pair.carry + pair.carry_w && pair.carry < insts[k].dst[j].enc + insts[k].dst[j].width)
                            refuse("the carry of an s_getpc_b64 address add is overwritten before its high half");
                pair.hi = true;
                vpc[in->dst[0].enc - 256] = {n, true};
                vpc_now = true;
                vpc_carry_undefined();
                return true;
            }
            refuse("s_getpc_b64 high half added with a carry that is not its low half's");
        }
        return false;
    }
    // global_load_dword[xN] through a tagged pair
    void program_global_load(const VPcPair& pair) {
        const Operand& data = in->dst[0];
        if (in->op != Op::global_load_dword && in->op != Op::global_load_dwordx2 && in->op != Op::global_load_dwordx3 &&
            in->op != Op::global_load_dwordx4)
            refuse(std::string(gfx10::name(in->op)) + " through an s_getpc_b64 address (only whole dwords are translated)");
        if (in->glc || in->slc || in->dlc || in->tfe) refuse("program table load with cache controls");
        const int64_t start = int64_t(pair.base) + in->imm;
        const uint64_t end = uint64_t(start) + pair.max + 4 * data.width;
        if (start < 0 || (start & 3) || pair.tz < 2 || end > g.code.size())
            refuse("s_getpc_b64 vector table load not proven aligned and inside the program bytes");
        // the table: the program's bytes from the pair's displacement on (one per distinct contents)
        const uint32_t from = pair.base & ~3u;
        if (from != pair.base) refuse("s_getpc_b64 vector table at an unaligned displacement");
        std::vector<uint32_t> words((g.code.size() - from) / 4);
        if (!words.empty()) memcpy(words.data(), g.code.data() + from, words.size() * 4);
        auto it = std::find(f.program_tables.begin(), f.program_tables.end(), words);
        const uint32_t table = uint32_t(it - f.program_tables.begin());
        if (it == f.program_tables.end()) f.program_tables.push_back(std::move(words));
        const Val off = pair.off;
        Val got[4];
        for (unsigned k = 0; k < data.width; ++k) {
            got[k] = tmp();
            L(Opc::ProgramLoad, got[k], off, Val::imm(uint32_t(in->imm) + 4 * k)).imm = table;
        }
        for (unsigned k = 0; k < data.width; ++k) L(Opc::Copy, def32(data, k), got[k]);
    }
    // Whether any instruction reachable from instruction `from` (itself included) may read vector register v (writes do
    // not end the search: a write under a narrower EXEC leaves other lanes' values).
    bool vgpr_read_from(size_t from, uint32_t v) {
        std::vector<char> seen(insts.size());
        std::vector<size_t> todo{from};
        auto covers = [&](const Operand& o) { return o.is_vgpr() && o.enc - 256 <= v && v < o.enc - 256 + o.width; };
        while (!todo.empty()) {
            const size_t k = todo.back();
            todo.pop_back();
            if (k >= insts.size() || seen[k]) continue;
            seen[k] = 1;
            const Inst& i = insts[k];
            if (i.op == Op::unknown || opaque_sgpr_use(i)) return true;
            for (int q = 0; q < i.nsrc; ++q)
                if (covers(i.src[q])) return true;
            for (int q = 0; q < i.naddr; ++q)
                if (covers(i.addr[q])) return true;
            const char* n = gfx10::name(i.op);
            const bool partial = has(n, "mac") || has(n, "writelane") || has(n, "d16") || has(n, "16") || i.d16 || i.opsel ||
                                 (i.has_sdwa && i.sdwa_dst_sel != 6);
            for (int q = 0; q < i.ndst; ++q)
                if (partial && covers(i.dst[q])) return true;
            if (ends_program(i)) continue;
            if (i.is_branch()) {
                todo.push_back(index_of(i.target));
                if (i.op == Op::s_branch) continue;
            }
            todo.push_back(k + 1);
        }
        return false;
    }
    // After a scalar-PC read the numeric address still has no host
    // representation. Prove that every subsequent path either ends or
    // fully overwrites it under a mask containing ALL originally tagged
    // lanes, before any reader. Ordinary saved-mask copies and AND/OR
    // have an exact containment transfer; every other write loses it.
    bool pc_scalar_dead(size_t from, uint32_t v) {
        using Covers = std::bitset<128>;
        struct Seen { bool reached = false; Covers covers; };
        std::vector<Seen> at(insts.size());
        std::vector<size_t> work;
        auto push = [&](size_t k, Covers c) {
            if (k >= insts.size()) return false;
            auto& a = at[k];
            if (!a.reached) a.reached = true, a.covers = c, work.push_back(k);
            else if ((a.covers & c) != a.covers) a.covers &= c, work.push_back(k);
            return true;
        };
        Covers start; start.set(reg::exec_lo);
        if (!push(from,start)) return false;
        size_t visits = 0;
        auto contains = [v](const Operand& o) { return o.is_vgpr() && o.enc-256 <= v && v < o.enc-256+o.width; };
        while (!work.empty()) {
            const size_t k = work.back(); work.pop_back();
            if (++visits > 32768) return false;
            const Inst& i = insts[k];
            if (opaque_sgpr_use(i)) return false;
            for (unsigned a=0;a<i.nsrc;++a) if (contains(i.src[a])) return false;
            for (unsigned a=0;a<i.naddr;++a) if (contains(i.addr[a])) return false;
            Covers c=at[k].covers;
            const char* n=gfx10::name(i.op);
            const bool partial=has(n,"mac") || has(n,"writelane") || has(n,"d16") || has(n,"16") || i.d16 || i.opsel ||
                i.has_sdwa || i.has_dpp || i.has_dpp8 || reads_dst(i);
            bool written=false;
            for (unsigned a=0;a<i.ndst;++a) if (contains(i.dst[a])) {
                if (partial) return false;
                // A plain vector ALU instruction writes every active lane.
                written = i.fmt==gfx10::Fmt::VOP1 || i.fmt==gfx10::Fmt::VOP2 || i.fmt==gfx10::Fmt::VOP3;
            }
            if (written && c.test(reg::exec_lo)) continue;
            if (ends_program(i)) continue;
            auto covered = [&](const Operand& o) {
                return !o.neg && !o.abs && o.width==1 && (o.is_const() ? o.const_bits()==0xffffffffu : (o.enc<=105 || o.enc==reg::exec_lo) && c.test(o.enc));
            };
            Covers next=c;
            for (unsigned a=0;a<i.ndst;++a) for (unsigned q=0;q<i.dst[a].width && i.dst[a].enc+q<128;++q) next.reset(i.dst[a].enc+q);
            if (writes_exec(i)) next.reset(reg::exec_lo);
            if (i.ndst==1 && (i.dst[0].enc<=105 || i.dst[0].enc==reg::exec_lo) && i.dst[0].width==1 && pc_plain(i)) {
                const auto d=i.dst[0].enc;
                if (i.op==Op::s_mov_b32 && i.nsrc==1) next.set(d,covered(i.src[0]));
                if ((i.op==Op::s_and_b32 || i.op==Op::s_or_b32) && i.nsrc==2)
                    next.set(d,i.op==Op::s_and_b32 ? covered(i.src[0])&&covered(i.src[1]) : covered(i.src[0])||covered(i.src[1]));
                if (d<=105 && (i.op==Op::s_and_saveexec_b32 || i.op==Op::s_or_saveexec_b32) && i.nsrc==1) {
                    next.set(d,c.test(reg::exec_lo));
                    next.set(reg::exec_lo,i.op==Op::s_and_saveexec_b32 ? c.test(reg::exec_lo)&&covered(i.src[0]) : c.test(reg::exec_lo)||covered(i.src[0]));
                }
            }
            if (i.is_branch() && !push(index_of(i.target),next)) return false;
            if (i.op!=Op::s_branch && !push(k+1,next)) return false;
        }
        return true;
    }
    // Every instruction while registers are tagged: readers other than the table load, partial writers and EXEC
    // changes are refused (the tagged registers hold no host value).
    void vpc_check() {
        if (in->op == Op::s_endpgm || in->op == Op::s_endpgm_saved) {
            vpc.clear();
            return;
        }
        auto tagged = [&](const Operand& o) {
            if (!o.is_vgpr()) return false;
            for (uint32_t w = 0; w < o.width; ++w)
                if (vpc.count(o.enc - 256 + w)) return true;
            return false;
        };
        const bool table_load = in->fmt == gfx10::Fmt::GLOBAL && in->soffset.enc == reg::null && in->nsrc >= 1 &&
                                in->src[0].is_vgpr() && in->src[0].width == 2 && vpc.count(in->src[0].enc - 256) &&
                                !vpc.at(in->src[0].enc - 256).second && vpc.count(in->src[0].enc - 255) &&
                                vpc.at(in->src[0].enc - 255).second &&
                                vpc.at(in->src[0].enc - 256).first == vpc.at(in->src[0].enc - 255).first;
        for (int q = 0; q < in->nsrc; ++q)
            if (!(table_load && q == 0) && tagged(in->src[q]))
                refuse("a vector register holding an s_getpc_b64 address read as data");
        for (int q = 0; q < in->naddr; ++q)
            if (tagged(in->addr[q])) refuse("a vector register holding an s_getpc_b64 address read as data");
        const char* n = gfx10::name(in->op);
        const bool partial = has(n, "mac") || has(n, "writelane") || has(n, "d16") || has(n, "16") || in->d16 || in->opsel ||
                             (in->has_sdwa && in->sdwa_dst_sel != 6) || reads_dst(*in);
        for (int q = 0; q < in->ndst; ++q)
            if (tagged(in->dst[q]) && partial) refuse("a vector register holding an s_getpc_b64 address partly overwritten");
        // an EXEC change: a later write might no longer cover every lane that holds the address, so the registers must
        // not be read anywhere from here on
        if (writes_exec(*in)) {
            for (const auto& [v, tag] : vpc)
                if (vgpr_read_from(in_index, v) && !(vpc_pairs[tag.first].scalar && pc_scalar_dead(in_index,v))) refuse("EXEC changes while a vector register that is read later holds an s_getpc_b64 address");
            vpc.clear();
        }
    }

    void program_buffer_load(bool scalar = false) {
        const unsigned r = in->rsrc.enc;
        if (r > 104 || st.s[r+1].v != View::PcHigh || st.s[r].idx != st.s[r+1].idx ||
            st.s[r+2].v != View::Data || !st.s[r+2].known ||
            (!scalar && (st.s[r+3].v != View::Data || !st.s[r+3].known || st.s[r+3].value != 0x31016fac)))
            refuse("s_getpc_b64 table without a proven raw buffer descriptor");
        const Operand& dest = in->dst[0];
        if (scalar && (smem_displacement(*in) < 0 || dest.enc + dest.width > reg::vcc_hi + 1))
            refuse("s_getpc_b64 scalar buffer table has an unsupported offset or destination");
        if (!scalar && (in->op != Op::buffer_load_dword || in->idxen || in->lds || in->tfe ||
            !in->soffset.is_const() || in->soffset.const_bits() || (in->imm & 3) ||
            (in->offen && !aligned_table_offset(in->src[0]) && !aligned_by_bound(in->src[0]))))
            refuse("s_getpc_b64 table needs an aligned raw dword load");
        uint32_t base = st.s[r].value, size = st.s[r+2].value;
        if ((base | size) & 3 || base > g.code.size() || size > g.code.size() - base)
            refuse("s_getpc_b64 buffer table extends outside program bytes");
        std::vector<uint32_t> words(size / 4);
        if (size) memcpy(words.data(), g.code.data() + base, size);
        auto it = std::find(f.program_tables.begin(), f.program_tables.end(), words);
        uint32_t table = uint32_t(it - f.program_tables.begin());
        if (size && it == f.program_tables.end()) f.program_tables.push_back(std::move(words));
        if (!scalar) {
            Val offset = in->offen ? use32(in->src[0]) : Val::imm(0);
            if (size) L(Opc::ProgramLoad, def32(dest), offset, Val::imm(in->imm)).imm = table;
            else L(Opc::Copy, def32(dest), Val::imm(0));
            return;
        }
        // SMEM aligns the sum of the immediate and SGPR offsets. Since the
        // immediate is nonnegative, split it around the alignment without wrap.
        Val offset = in->soffset.enc == reg::null ? Val::imm(0) : use32(in->soffset);
        Val loads[16];
        for (unsigned k = 0; k < dest.width; ++k) {
            loads[k] = Val::imm(0);
            const uint32_t displacement = (uint32_t(in->imm) & ~3u) + 4*k;
            if (displacement >= size) continue;
            loads[k] = tmp();
            auto& s = S(Opc::ProgramLoad, loads[k], offset, Val::imm(displacement));
            s.imm = table;
            s.aux = uint8_t(in->imm & 3);
        }
        for (unsigned k = 0; k < dest.width; ++k) S(Opc::Copy, def32(dest, k), loads[k]);
    }

    void mubuf() {
        const char* n = gfx10::name(in->op);
        if (in->rsrc.enc <= 105 && st.s[in->rsrc.enc].v == View::PcLow) return program_buffer_load();
        if (computed_buffer_data()) return computed_vector_buffer_load();
        if (vertex_slot_of(in->rsrc) >= 0) return vertex_fetch((uint32_t)vertex_slot_of(in->rsrc));
        if (starts(n, "buffer_atomic_")) return buffer_atomic();
        bool load = starts(n, "buffer_load_dword"), store = starts(n, "buffer_store_dword");
        // 8- and 16-bit accesses of raw and structured buffers: the dword that holds them (README.md, section 6)
        bool sub_load = starts(n, "buffer_load_ubyte") || starts(n, "buffer_load_sbyte") || starts(n, "buffer_load_ushort") || starts(n, "buffer_load_sshort") ||
                        starts(n, "buffer_load_short_d16");
        bool sub_store = starts(n, "buffer_store_byte") || starts(n, "buffer_store_short");
        if (sub_load || sub_store) return buffer_sub_dword(sub_store);
        // tbuffer_*: the format is in the instruction; the host's typed view converts by its own format (assumed the
        // same: the descriptor the title binds was made for this access)
        bool fload = starts(n, "buffer_load_format_") || starts(n, "tbuffer_load_format_"), fstore = starts(n, "buffer_store_format_") || starts(n, "tbuffer_store_format_");
        const bool d16_store = in->op == Op::buffer_store_format_d16_x || in->op == Op::buffer_store_format_d16_xyzw;
        if ((fload || fstore) && has(n, "d16") && !d16_store) refuse(std::string(n) + " (16-bit typed buffer access)");
        if (!load && !store && !fload && !fstore) refuse(n);
        if (in->lds || in->tfe) refuse(std::string(n) + " with lds/tfe");
        int res = desc_of(in->rsrc);
        auto& r = f.resources[res];
        bool wr = store || fstore;
        if (fstore && r.cls != 1 && r.root_type == 5 && r.heap_shift == 5)
            refuse(sfmt("%s through a heap entry without a proven typed UAV and channel format", n));
        if (wr && r.cls != 1) refuse("store to a resource that is not a UAV");
        if (r.cls == 2) return cb_vector_load(res);
        if (wr) r.written = true;
        // address = element index (idxen) * stride + register offset (offen) + scalar offset + immediate
        const Operand& addr = in->src[wr ? 1 : 0];
        const Operand& data = wr ? in->src[0] : in->dst[0];
        Val index = Val::imm(0), off = Val::imm(0);
        if (in->idxen) index = Val::v(addr.enc - 256);
        if (in->offen) off = Val::v(addr.enc - 256 + (in->idxen ? 1 : 0));
        if (!(in->soffset.is_const() && in->soffset.const_bits() == 0)) {
            if (in->offen) {
                Val t = tmp();
                L(Opc::Add, t, off, use32(in->soffset));
                off = t;
            } else {
                off = use32(in->soffset);
            }
        }
        // a typed load (format in the instruction) from a raw or structured buffer: the bytes, converted here
        if (fload && in->fmt == gfx10::Fmt::MTBUF && (r.kind == 11 || r.kind == 12 || (!r.kind && r.stride > 1)))
            return tbuffer_raw_load(res, index, off, data);
        if (fload && in->fmt == gfx10::Fmt::MTBUF && !r.kind && (in->offen || !off.is_imm(0) || in->imm))
            return tbuffer_heap_raw_load(res, index, off, data);
        if (fload || fstore) {
            if (!r.kind) r.kind = 10;
            if (r.kind != 10) refuse(sfmt("%s on a %s", n, resource_kind_name(r.kind)));
            if (in->offen || !off.is_imm(0) || in->imm) refuse(sfmt("%s at a byte offset on a typed buffer view", n));
            // tbuffer_*: the instruction names the format, not the view (RDNA2 ISA, MTBUF), so the bound view cannot pick
            // a channel-class twin (AUDIT-fable of gtwins, F3): such a view keeps its evidence declaration and the check
            r.instruction_format |= in->fmt == gfx10::Fmt::MTBUF;
            if (!d16_store) {
                r.other_fmt_access = true;
                if (r.d16_uint_view) refuse("ambiguous d16 store shares a view with another formatted access");
            }
            if (fload) {
                note_channel_type(res, loaded_value_type(data.enc - 256, data.width));
                std::vector<Val> t;
                for (int i = 0; i < data.width; i++) {
                    t.push_back(tmp());
                    auto& s = L(Opc::FmtLoad, t.back(), index);
                    s.imm = i, s.res = res;
                }
                for (int i = 0; i < data.width; i++) L(Opc::Copy, Val::v(data.enc - 256 + i), t[i]);
            } else {
                Val channels[4] = {Val::imm(0), Val::imm(0), Val::imm(0), Val::imm(0)};
                if (d16_store) {
                    const uint32_t base = data.enc - 256;
                    const uint8_t count = in->op == Op::buffer_store_format_d16_x ? 1 : 4;
                    // Stores of both widths through one view (translator 115): each FmtStore below carries its own
                    // four channels, the omitted ones zero (the d16_x form) as the GFX10 store fills them, so no
                    // store depends on the other's width. The title's indirect-argument resets (83fd257ba394ced7:
                    // d16_x and the SDK's replicated d16_xyzw into one R32_UINT view) were refused for this alone,
                    // while the append passes that count into those arguments ran (src\shader\README.md "Translator 115").
                    // The binding reports the widest form (4), so nothing takes it for a scalar-only view.
                    r.d16_store_components = std::max(r.d16_store_components, count);
                    if (r.d16_fits_uint8) r.d16_fits_uint8 = d16_store_fits_uint8(base);
                    note_channel_type(res, d16_store_type(base));
                    if (r.mixed) refuse("d16 typed buffer store with conflicting channel types");
                    if (r.is_float < 0) {
                        // A formatted GFX10 store fills omitted components with zero. Keep the packed
                        // halves in register order. The authenticated UAV decides how many reach memory.
                        if ((g.stage != HwStage::CS && (g.stage != HwStage::PS || !g.offline)) || r.root_type != 3 || r.root_param >= 64 ||
                            r.table_index >= 4096)
                            refuse(std::string(n) + " without a known channel type or a fixed compute UAV table entry");
                        if (r.other_fmt_access)
                            refuse("ambiguous d16 store shares a view with another formatted access");
                        r.d16_uint_view = true;
                        if(g.stage==HwStage::PS&&getenv("XS_FACTS"))fprintf(stderr,"PS d16 fixed UAV root %u slot %u +%x\n",r.root_param,r.table_index,in->offset);
                    }
                    if (r.d16_uint_view && r.is_float == 1)
                        refuse("ambiguous d16 store conflicts with floating-point use of its view");
                    for (uint8_t i = 0; i < count; i++) {
                        Val input = Val::v(base + i / 2), half = tmp();
                        if (i & 1) L(Opc::LShr, half, input, Val::imm(16));
                        else L(Opc::And, half, input, Val::imm(0xffff));
                        if (r.is_float == 1) {
                            channels[i] = tmp();
                            L(Opc::F16ToF32, channels[i], half);
                        } else {
                            channels[i] = half;
                        }
                    }
                } else {
                    note_store_type(res, data.enc - 256);
                    for (int i = 0; i < std::min<int>(4, data.width); i++) channels[i] = Val::v(data.enc - 256 + i);
                }
                auto& s = L(Opc::FmtStore, Val{}, index);
                s.guard = guard;
                s.c = channels[0], s.d = channels[1], s.e = channels[2], s.f = channels[3];
                s.res = res;
            }
            return;
        }
        if (!r.kind) r.kind = r.stride > 1 ? 12 : 11;
        if (r.kind != 12 && r.kind != 11) refuse(sfmt("%s on a %s", n, resource_kind_name(r.kind)));
        if (r.kind == 12 && (r.stride < 4 || r.stride % 4)) refuse("structured buffer whose stride is not a multiple of 4");
        std::vector<Val> t;
        for (int i = 0; i < data.width; i++) {
            if (store) {
                auto& s = L(Opc::BufStore, Val{}, index, off, Val::v(data.enc - 256 + i));
                s.guard = guard;
                s.imm = (uint32_t)in->imm + 4 * i, s.res = res;
            } else {
                t.push_back(tmp());
                auto& s = L(Opc::BufLoad, t.back(), index, off);
                s.imm = (uint32_t)in->imm + 4 * i, s.res = res;
            }
        }
        for (size_t i = 0; i < t.size(); i++) L(Opc::Copy, Val::v(data.enc - 256 + (uint32_t)i), t[i]);
    }

    // A raw dword load (MUBUF buffer_load_dword[x2..x4]) through four descriptor words the code read as data
    // (translator 48; translator 74 for words read from memory, e.g. the ACO cook's raw edit of a bindless table's
    // V#). The descriptor must be proven linear in its stride (word 1 [29:16] = 0) and select the raw bounds check
    // (word 3 [29:28] = 3, OOB_SELECT); everything else is a runtime value and the emitted code follows RDNA2 ISA
    // 8.1.5, 8.1.7 and 8.1.8 for each (emit_hlsl buffer_address_load, src\shader\README.md "Computed vector buffer
    // loads"): base word 0 + word 1 [15:0], NUM_RECORDS word 2 in bytes, each dword range-checked on its own
    // (offset + 4 > NUM_RECORDS reads 0), SWIZZLE_ENABLE / INDEX_STRIDE / ADD_TID_ENABLE, FORMAT INVALID reads 0.
    // The byte offset (VGPR + instruction offset) must be proven dword-aligned; no index, scalar offset, LDS or TFE.
    void computed_vector_buffer_load() {
        const Operand& data = in->dst[0];
        const char* n = gfx10::name(in->op);
        if (!starts(n, "buffer_load_dword")) refuse(sfmt("computed vector buffer descriptor used by %s (only raw dword loads)", n));
        if (in->lds) refuse("computed vector buffer load into LDS");
        if (in->tfe) refuse("computed vector buffer load with TFE");
        if (in->idxen) refuse("computed vector buffer load with an index (idxen)");
        if (!in->soffset.is_const() || in->soffset.const_bits()) refuse("computed vector buffer load with a scalar offset");
        if (in->imm & 3) refuse("computed vector buffer load with an instruction offset that is not a multiple of 4");
        if (in->offen && !aligned_table_offset(in->src[0]) && vtz(in->src[0], in_index, 12) < 2)
            refuse("computed vector buffer load whose register offset is not proven a multiple of 4");
        const unsigned r = in->rsrc.enc;
        if (st.s[r+1].v != View::Data || st.s[r+2].v != View::Data || st.s[r+3].v != View::Data)
            refuse("computed vector buffer descriptor whose words are not all data");
        if (!fixed_scalar_bits(r+1, 0x3fff0000u, 0))
            refuse("computed vector buffer descriptor without a proven zero stride");
        if (!fixed_scalar_bits(r+3, 0x30000000u, 0x30000000u))
            refuse("computed vector buffer descriptor without the proven raw bounds check (OOB_SELECT 3)");
        Val lo = use32(in->rsrc), hi = use32(in->rsrc, 1), limit = use32(in->rsrc, 2), controls = use32(in->rsrc, 3);
        Val offset = in->offen ? use32(in->src[0]) : Val::imm(0);
        // the lane's number in its wave: the index ADD_TID_ENABLE adds (only a swizzled descriptor reads it). Known
        // in compute and mesh programs only (the thread index modulo the wave size, as const_lane_bit); a vertex or
        // pixel program's lane number is not (review S1: the quad model's xl_lane is the pixel's index in its quad),
        // so there the descriptor must provably not read it (ADD_TID_ENABLE word 3 bit 23 or SWIZZLE_ENABLE word 1
        // bit 31 proven 0).
        Val lane = Val::imm(0);
        if (g.stage == HwStage::CS || g.stage == HwStage::MS) {
            lane = tmp();
            L(Opc::And, lane, Val::lane(), Val::imm(63));
            f.uses_lane = true;
        } else if (!fixed_scalar_bits(r+3, 0x00800000u, 0) && !fixed_scalar_bits(r+1, 0x80000000u, 0)) {
            refuse("computed vector buffer descriptor whose ADD_TID_ENABLE may add the lane number outside a compute or mesh program");
        }
        Val result = Val::q(f.ntemps++);
        auto& s = L(Opc::GlobalLoad, result, lo, hi, offset);
        s.d = guard;
        s.e = limit;
        s.f = controls;
        s.x.push_back(lane);
        s.imm = uint32_t(in->imm);
        s.aux = 4 * data.width;
        for (unsigned k = 0; k < data.width; ++k) L(Opc::Extract, def32(data, k), result).imm = k;
        f.global_window = true;
        f.buffer_address_loads = true;
    }

    // (translator 74) tbuffer_load_format at a byte offset through a descriptor of the resource heap whose kind no
    // record names (the title's 16_16_SNORM records: the ACO cook loads the descriptor from the heap, rewrites it raw
    // (stride cleared, NUM_RECORDS times the stride, OOB_SELECT 3) and reads element bytes at a register offset). The
    // format is the instruction's and the address is base + offset in bytes, so the heap entry is read as a raw view
    // (kind 11, as the same cook's buffer_load_dword through such a heap descriptor is) and the bytes are converted
    // here (tbuffer_raw_load), whatever format the title's view has. Exact when: the descriptor provably carries the raw
    // edit (word 1 [29:16] = 0, word 3 [29:28] = 3), so the console checks offset + element > NUM_RECORDS bytes, which
    // is the host raw view's dword check when the element is one aligned dword (formatted accesses are checked whole,
    // 8.1.8 note 3); the element is 32 bits; the byte offset is the register alone (no scalar or instruction offset)
    // and proven a multiple of 4 (formatted accesses must be element-aligned, 8.1.7); no index (the view's stride is not known).
    void tbuffer_heap_raw_load(int res, Val index, Val off, const Operand& data) {
        auto& r = f.resources[res];
        const char* n = gfx10::name(in->op);
        if (r.root_type != 5 || r.stride > 1 || r.cls == 2)
            refuse(sfmt("%s at a byte offset on a buffer whose kind is not known", n));
        if (in->idxen) refuse(sfmt("%s at a byte offset with an index through a heap descriptor", n));
        if (in->d16 || has(n, "d16")) refuse(sfmt("%s (16-bit) at a byte offset through a heap descriptor", n));
        const char* fname = gfx10::buffer_format_name(in->dim);
        const std::string fn = fname ? fname + 8 : "?";
        // the element's size: the sum of the channel widths of the format's name (16_16_SNORM: 32 bits)
        uint32_t bits = 0, b = 0;
        const std::string sz = fn.substr(0, fn.rfind('_'));
        for (size_t i = 0; i <= sz.size(); i++) {
            if (i == sz.size() || sz[i] == '_') bits += b, b = 0;
            else if (isdigit((unsigned char)sz[i])) b = b * 10 + (uint32_t)(sz[i] - '0');
            else bits = 1000;
        }
        if (bits != 32)
            refuse(sfmt("%s with format %s at a byte offset through a heap descriptor (only one-dword elements)", n, fn.c_str()));
        const unsigned rs = in->rsrc.enc;
        if (rs > 104 || !fixed_scalar_bits(rs + 1, 0x3fff0000u, 0) || !fixed_scalar_bits(rs + 3, 0x30000000u, 0x30000000u))
            refuse(sfmt("%s at a byte offset through a heap descriptor without the proven raw edit (stride 0, OOB_SELECT 3)", n));
        // (review S4) only the register offset: the host adds offsets in 32 bits (tbuffer_raw_load), the console in
        // 64 (a sum past 2^32 is out of range there and wraps here), and the title's form has neither of the others
        if (!(in->soffset.enc == reg::null || (in->soffset.is_const() && in->soffset.const_bits() == 0)))
            refuse(sfmt("%s at a byte offset through a heap descriptor with a scalar offset", n));
        if (in->imm) refuse(sfmt("%s at a byte offset through a heap descriptor with an instruction offset", n));
        if (in->offen && vtz(in->src[0], in_index, 12) < 2)
            refuse(sfmt("%s at a byte offset through a heap descriptor not proven a multiple of 4", n));
        r.kind = 11;
        tbuffer_raw_load(res, index, off, data, true);
    }

    // The address operands of a buffer access: element index (idxen) and byte offset (offen + soffset), as in mubuf.
    void buffer_address(const Operand& addr, Val& index, Val& off) {
        index = Val::imm(0), off = Val::imm(0);
        if (in->idxen) index = Val::v(addr.enc - 256);
        if (in->offen) off = Val::v(addr.enc - 256 + (in->idxen ? 1 : 0));
        if (!(in->soffset.is_const() && in->soffset.const_bits() == 0)) {
            if (in->offen) {
                Val t = tmp();
                L(Opc::Add, t, off, use32(in->soffset));
                off = t;
            } else {
                off = use32(in->soffset);
            }
        }
    }
    int raw_or_structured(int res) {
        auto& r = f.resources[res];
        if (!r.kind) r.kind = r.stride > 1 ? 12 : 11;
        if (r.kind != 12 && r.kind != 11) refuse(sfmt("%s on a %s", gfx10::name(in->op), resource_kind_name(r.kind)));
        if (r.kind == 12 && (r.stride < 4 || r.stride % 4)) refuse("structured buffer whose stride is not a multiple of 4");
        return res;
    }
    // buffer_atomic_*: one host atomic on the dword (32-bit forms); glc returns the old value into the data register.
    void buffer_atomic() {
        std::string n = gfx10::name(in->op);
        if (in->lds || in->tfe) refuse(n + " with lds/tfe");
        if (has(n.c_str(), "_x2")) refuse(n + " (64-bit buffer atomics)");
        static const std::pair<const char*, Atomic> kinds[] = {
            {"buffer_atomic_add", Atomic::Add}, {"buffer_atomic_sub", Atomic::Sub}, {"buffer_atomic_umin", Atomic::MinU},
            {"buffer_atomic_umax", Atomic::MaxU}, {"buffer_atomic_smin", Atomic::MinS}, {"buffer_atomic_smax", Atomic::MaxS},
            {"buffer_atomic_and", Atomic::And}, {"buffer_atomic_or", Atomic::Or}, {"buffer_atomic_xor", Atomic::Xor},
            {"buffer_atomic_swap", Atomic::Xchg}, {"buffer_atomic_cmpswap", Atomic::CmpXchg}};
        int kind = -1;
        for (auto& [nm, k] : kinds)
            if (n == nm) kind = (int)k;
        if (kind < 0) refuse(n);
        int res = desc_of(in->rsrc);
        auto& r = f.resources[res];
        if (r.cls != 1) refuse("atomic on a resource that is not a UAV");
        // Translator 123 (chain2): an atomic on a typed buffer view (kind 10: already read by buffer_load_format). The
        // console's MUBUF atomic ignores the view's format: 32 bits at base + index * stride (RDNA2 ISA 8.1.5), range
        // checked all or nothing; past NUM_RECORDS it writes nothing and returns 0. On an R32_UINT view (stride 4, the
        // only view the device module serves here: Binding::d16_uint_view D16UintR32, proven per dispatch and again at
        // submission) that is the host's Interlocked* on RWBuffer<uint> element `index` inside the view's element count;
        // outside it the emitted code skips the atomic and returns 0 itself (D3D leaves an out-of-bounds atomic's
        // returned value undefined). Only the index addresses: a byte offset is refused, as for typed loads; every other
        // access of the view must read channel x only (translate.cpp typed_atomics).
        if (r.kind == 10) {
            Val index, off;
            buffer_address(in->src[1], index, off);
            if (in->offen || !off.is_imm(0) || in->imm) refuse(n + " at a byte offset on a typed buffer view");
            if ((g.stage != HwStage::CS && (g.stage != HwStage::PS || !g.offline)) || r.root_type != 3 || r.root_param >= 64 || r.table_index >= 4096)
                refuse(n + " on a typed buffer view outside a fixed compute UAV table entry");
            if (r.d16_uint_view || r.d16_store_components) refuse(n + " on a typed buffer view with d16 stores");
            // RWBuffer<uint>: the host's min/max would be unsigned (the element type decides, as for dword buffers)
            if (kind == (int)Atomic::MinS || kind == (int)Atomic::MaxS) refuse(n + " (signed) on a typed buffer view");
            r.typed_atomic = true;
        } else {
            raw_or_structured(res);
        }
        // (translator 118: no refusal of signed min/max on a structured buffer any more: every structured buffer is a dword
        // buffer, declared with int elements when it has signed min/max (translate.cpp raw_buffers, signed_dwords))
        r.written = true;
        const Operand& data = in->src[0];
        const Operand& addr = in->src[1];
        Val index, off;
        buffer_address(addr, index, off);
        Val v = Val::v(data.enc - 256), cmp;
        if (kind == (int)Atomic::CmpXchg) cmp = Val::v(data.enc - 256 + 1);  // data: the new value, then the compared one
        if (kind == (int)Atomic::Sub) {
            Val ng = tmp();
            L(Opc::Sub, ng, Val::imm(0), v);
            v = ng, kind = (int)Atomic::Add;
        }
        Val old = in->glc ? tmp() : Val{};
        auto& s = L(Opc::BufAtomic, old, index, off, v);
        s.guard = guard;
        s.d = cmp, s.imm = (uint32_t)in->imm, s.res = res, s.aux = (uint8_t)kind;
        if (in->glc) L(Opc::Copy, Val::v(data.enc - 256), old);
    }
    // buffer_load_ubyte/sbyte/ushort/sshort, buffer_store_byte/short: the dword at the address rounded down, the
    // value at the byte the address names (element starts are whole dwords: raw buffers, strides of 4 n); a store
    // changes only its bytes (two atomics, so that neighbouring bytes written by other lanes survive)
    void buffer_sub_dword(bool store) {
        std::string n = gfx10::name(in->op);
        if (in->lds || in->tfe) refuse(n + " with lds/tfe");
        int res = desc_of(in->rsrc);
        auto& r = f.resources[res];
        if (store && r.cls != 1) refuse("store to a resource that is not a UAV");
        if (r.cls == 2) refuse(n + " on a constant buffer");
        raw_or_structured(res);
        if (store) r.written = true;
        const Operand& data = store ? in->src[0] : in->dst[0];
        const Operand& addr = in->src[store ? 1 : 0];
        Val index, off;
        buffer_address(addr, index, off);
        uint32_t bits = has(n.c_str(), "byte") ? 8 : 16, mask = bits == 8 ? 0xff : 0xffff;
        // _d16: the value goes into (store: comes from) the low half of the register, _d16_hi the high half; the
        // other half of a loaded register keeps its bits
        bool d16 = has(n.c_str(), "_d16"), d16hi = has(n.c_str(), "_d16_hi");
        Val byte = tmp(), al = tmp(), lo = tmp(), sh = tmp();
        L(Opc::Add, byte, off, Val::imm((uint32_t)in->imm));
        L(Opc::And, al, byte, Val::imm(~3u));
        L(Opc::And, lo, byte, Val::imm(3));
        L(Opc::Shl, sh, lo, Val::imm(3));
        if (!store) {
            Val w = tmp(), x = tmp(), v = tmp();
            auto& s = L(Opc::BufLoad, w, index, al);
            s.res = res;
            L(Opc::LShr, x, w, sh);
            if (has(n.c_str(), "sbyte") || has(n.c_str(), "sshort")) {
                Val t1 = tmp();
                L(Opc::Shl, t1, x, Val::imm(32 - bits));
                L(Opc::AShr, v, t1, Val::imm(32 - bits));
            } else {
                L(Opc::And, v, x, Val::imm(mask));
            }
            if (d16) {
                Val d = Val::v(data.enc - 256), keep = tmp(), h = tmp(), part = tmp(), out = tmp();
                L(Opc::And, keep, d, Val::imm(d16hi ? 0xffffu : 0xffff0000u)).aux = 0x80;
                L(Opc::And, h, v, Val::imm(0xffff));
                if (d16hi) L(Opc::Shl, part, h, Val::imm(16));
                else part = h;
                L(Opc::Or, out, keep, part);
                v = out;
            }
            L(Opc::Copy, Val::v(data.enc - 256), v);
            return;
        }
        Val m = tmp(), nm = tmp(), vm = tmp(), vs = tmp();
        L(Opc::Shl, m, Val::imm(mask), sh);
        L(Opc::Not, nm, m);
        Val src = Val::v(data.enc - 256);
        if (d16hi) {
            Val t = tmp();
            L(Opc::LShr, t, src, Val::imm(16));
            src = t;
        }
        L(Opc::And, vm, src, Val::imm(mask));
        L(Opc::Shl, vs, vm, sh);
        auto& a1 = L(Opc::BufAtomic, Val{}, index, al, nm);
        a1.guard = guard, a1.res = res, a1.aux = (uint8_t)Atomic::And;
        auto& a2 = L(Opc::BufAtomic, Val{}, index, al, vs);
        a2.guard = guard, a2.res = res, a2.aux = (uint8_t)Atomic::Or;
    }

    // buffer_load_dword* through a constant-buffer descriptor (the compiler's form of a dynamically indexed constant
    // buffer): byte address = index * 16 + offset. The descriptor's stride of 16 is the driver's (read from the code,
    // which indexes by float4 with idxen; proven by an own program, README.md).
    void cb_vector_load(int res) {
        const char* n = gfx10::name(in->op);
        if (!starts(n, "buffer_load_dword")) refuse(std::string(n) + " on a constant buffer");
        auto& r = f.resources[res];
        if (!r.kind) r.kind = 13;
        r.cb_bytes = 65536;
        const Operand& addr = in->src[0];
        const Operand& data = in->dst[0];
        Val a = Val::imm(0);
        if (in->idxen) {
            a = tmp();
            L(Opc::Shl, a, Val::v(addr.enc - 256), Val::imm(4));
        }
        if (in->offen) {
            Val t = tmp();
            L(Opc::Add, t, a, Val::v(addr.enc - 256 + (in->idxen ? 1 : 0)));
            a = t;
        }
        if (!(in->soffset.is_const() && in->soffset.const_bits() == 0)) {
            Val t = tmp();
            L(Opc::Add, t, a, use32(in->soffset));
            a = t;
        }
        std::vector<Val> t;
        for (int i = 0; i < data.width; i++) {
            t.push_back(tmp());
            auto& s = L(Opc::CbLoad, t.back(), a);
            s.imm = (uint32_t)in->imm + 4 * i, s.res = res;
        }
        for (int i = 0; i < data.width; i++) L(Opc::Copy, Val::v(data.enc - 256 + i), t[i]);
    }

    // The sampler operand of an image instruction: a loaded descriptor (table or heap), or words the code built from
    // constants: a static sampler of the root signature ("immediate sampler" in the root layout).
    // translator 54's forms in the wave model: refused by name unless XS_IMAGES_WAVE=1 (images_wave_enabled)
    void images_wave_gate(const char* what, bool cube = false) {
        if (cube && wave && !images_wave_enabled() && g.offline && g.wave32 &&
            g.threads[0] * g.threads[1] * g.threads[2] == 32) {
            f.needs_paired_cube = true;
            return;
        }
        if (wave && !images_wave_enabled())
            refuse(std::string(what) + " in the wave model (GPU time per dispatch not measured; XS_IMAGES_WAVE=1 opts in)");
    }
    bool runtime_sampler_used = false;  // the last sampler_of took the runtime lookup (no words known here)
    int sampler_of(const Operand& o, bool comparison, bool explicit_level, Val& index) {
        runtime_sampler_used = false;
        if (o.enc > 105) refuse("sampler operand is not a scalar register range");
        if (st.s[o.enc].v == View::Desc) {
            int r = desc_of(o, true);
            if (f.resources[r].cls != 3) refuse("sampler operand holds a resource descriptor");
            return r;
        }
        std::vector<const UsedResource*> imm;
        for (auto& u : g.used)
            if (u.root_type == 4) imm.push_back(&u);
        // Offline programs (the title's recorded pipelines) have no record of their static samplers: the words the
        // code builds are the sampler, each distinct set one of its own (as below; proof: tests/gfx/samplers with the
        // cook's nostatic=1, tests/gfx/samplers_ns).
        if (imm.empty() && !g.offline && !allow_runtime_samplers)
            refuse("sampler built by the code, and the root layout has no immediate sampler");
        uint32_t words[4];
        bool needs_lookup = false;
        for (int i = 0; i < 4; i++) {
            if (known_value(Operand{(uint16_t)(o.enc + i)}, words[i])) continue;
            const View view = st.s[o.enc + i].v;
            if (!allow_runtime_samplers || view != View::Data)
                refuse(sfmt("immediate sampler word s%u is not a constant (it holds %s)", o.enc + i, view_name(view)));
            needs_lookup = true;
        }
        if (needs_lookup) {
            runtime_sampler_used = true;
            if (g.stage != HwStage::CS || !explicit_level)
                refuse("runtime sampler lookup requires a compute sample with an explicit level");
            // Data on every incoming path gives four actual words. Opaque sampler descriptors,
            // lane masks and conflicting path views cannot become a lookup key here.
            index = tmp();
            auto& s = S(Opc::SamplerLookup, index, Val::s(o.enc), Val::s(o.enc + 1), Val::s(o.enc + 2));
            s.d = Val::s(o.enc + 3), s.imm = comparison;
            f.runtime_samplers = true;
            return -1;
        }
        if (imm.empty() && !g.offline) refuse("sampler built by the code, and the root layout has no immediate sampler");
        // One static sampler in the root layout and one set of words: it is that sampler (register n, space 99).
        // Otherwise which static sampler the words are is not in the program: each distinct set of words becomes a
        // sampler of its own (register k, space 98, Binding::sampler_words), which the device module makes from the
        // words as it makes heap samplers from the console's descriptors (README.md, section 0).
        // (offline programs always: the title's root signature need not have the static sampler a record names, and
        // the words are the sampler; the device module makes it from Binding::sampler_words)
        bool by_words = imm.size() != 1 || g.offline;
        for (auto& r : f.resources)
            if (r.root_type == 4 && r.root_param != 0xfd &&
                (r.compare != comparison || memcmp(r.words, words, sizeof words))) by_words = true;
        if (by_words) {
            for (auto& r : f.resources)
                if (r.root_type == 4 && r.root_param != 0xfd) r.root_param = 0xfd, r.table_index = 0xffff;  // rekeyed below
            uint32_t k = 0;
            for (auto& r : f.resources)
                if (r.root_type == 4) {
                    if (r.compare == comparison && !memcmp(r.words, words, sizeof words) && r.table_index != 0xffff)
                        return (int)(&r - f.resources.data());
                    if (r.table_index != 0xffff) k = std::max(k, r.table_index + 1);
                }
            for (auto& r : f.resources)  // the one rekeyed above (it had other words)
                if (r.root_type == 4 && r.table_index == 0xffff) r.table_index = k++;
            int r = resource(3, 0xfd, 4, k);
            f.resources[r].kind = 14;
            f.resources[r].compare = comparison;
            memcpy(f.resources[r].words, words, sizeof words);
            return r;
        }
        int r = resource(3, imm[0]->root_slot, 4, imm[0]->root_slot);
        f.resources[r].kind = 14;
        f.resources[r].compare = comparison;
        memcpy(f.resources[r].words, words, sizeof words);
        return r;
    }

    static uint8_t kind_of_dim(uint32_t dim) {
        static const uint8_t k[8] = {1, 2, 4, 5, 6, 7, 3, 8};  // DXIL kinds of 1D 2D 3D CUBE 1D_ARRAY 2D_ARRAY 2D_MSAA 2D_MSAA_ARRAY
        return k[dim & 7];
    }
    // The view kind of an image descriptor just loaded from a heap into s[reg:reg+7], as the next image instruction
    // in code order that names exactly these registers says (its dim), before anything overwrites them; 0 if none.
    // Only a key: heap resources are keyed by register AND this kind, because the compiler reuses the registers of a
    // dead view for a view of another kind (a 2D texture in s[56:63], later a 2D array there). A wrong hint cannot
    // make wrong code: every use still checks its dim against the resource's kind, and two resources meeting in one
    // register at a join are refused there; the index variable stays the register's (proof: tests/mesh/heapreuse).
    uint8_t heap_view_hint(uint32_t reg) const {
        for (size_t j = in_index + 1; j < insts.size(); j++) {
            const Inst& u = insts[j];
            if (u.op == Op::s_endpgm) return 0;
            if (u.fmt == gfx10::Fmt::MIMG && u.rsrc.enc == reg) return kind_of_dim(u.dim);
            for (int k = 0; k < u.ndst; k++)
                if (u.dst[k].enc <= 105 && u.dst[k].enc < reg + 8 && u.dst[k].enc + std::max<uint32_t>(u.dst[k].width, 1) > reg) return 0;
        }
        return 0;
    }
    // The same for a buffer descriptor just loaded from a heap into s[reg:reg+3]: 10 (typed buffer) when the next
    // buffer instruction in code order that names these registers converts by the descriptor's format
    // (buffer_load/store_format_*), else 0. The title's vertex programs read one heap index either raw (16-bit
    // indices, a ByteAddressBuffer) or typed (Buffer<uint>), chosen by a flag, with the view loaded into the same
    // registers on both paths; keyed so, each path has its own resource (proof: tests/heapbuf).
    uint8_t heap_buffer_hint(uint32_t reg) const {
        for (size_t j = in_index + 1; j < insts.size(); j++) {
            const Inst& u = insts[j];
            if (u.op == Op::s_endpgm) return 0;
            if (u.fmt == gfx10::Fmt::MUBUF && u.rsrc.enc == reg) {
                const char* n = gfx10::name(u.op);
                return starts(n, "buffer_load_format_") || starts(n, "buffer_store_format_") ? 10 : 0;
            }
            for (int k = 0; k < u.ndst; k++)
                if (u.dst[k].enc <= 105 && u.dst[k].enc < reg + 4 && u.dst[k].enc + std::max<uint32_t>(u.dst[k].width, 1) > reg) return 0;
        }
        return 0;
    }
    // The image instruction's address registers, in order.
    // `extra`: the leading arguments that stay a dword each with a16 (bias: a half in the low bits).
    std::vector<Val> image_address(uint32_t count, uint32_t extra = 0) {
        std::vector<Val> a;
        if (in->a16) {
            // 16-bit addresses (tests/gfx/a16): the extra arguments a dword each (a bias as a half in the low bits),
            // then the coordinates and the level / clamp as halves, two to a register, low half first
            auto reg = [&](uint32_t i) {
                if (in->nsa && i >= in->naddr) refuse("image address with fewer registers than its kind needs");
                return in->nsa ? Val::v(in->addr[i].enc - 256) : Val::v(in->addr[0].enc - 256 + i);
            };
            for (uint32_t i = 0; i < count; i++) {
                bool ex = i < extra;
                uint32_t k = i - extra;
                Val w = reg(ex ? i : extra + k / 2), h = w, f = tmp();
                if (!ex && (k & 1)) {
                    h = tmp();
                    L(Opc::LShr, h, w, Val::imm(16));
                }
                L(Opc::F16ToF32, f, h);
                a.push_back(f);
            }
            return a;
        }
        for (uint32_t i = 0; i < count; i++) {
            if (in->nsa) {
                if (i >= in->naddr) refuse("image address with fewer registers than its kind needs");
                a.push_back(Val::v(in->addr[i].enc - 256));
            } else {
                a.push_back(Val::v(in->addr[0].enc - 256 + i));
            }
        }
        return a;
    }

    // Cube maps (translator 54; README 10.6 and 10.8). The console compiler projects the direction itself (v_cubeid,
    // v_cubesc, v_cubetc, v_cubema, v_rcp of |ma|, then sc * rcp + 1.5) and hands the texture unit (u, v, face) with u, v
    // in [1, 2]; the translation rebuilds the host's direction on that face with the major component +-1 (xl_cubedir),
    // so that the host's cube unit receives exactly the console's face coordinates (u - 1, v - 1: 2u - 3 is exact, the
    // host's division by 1 is exact). What is proven before that is allowed:
    // - the form: an explicit level or level 0 (image_sample_l / _lz, also with d16 results); gradients, implicit
    //   levels, bias, comparison, gathers, image_get_lod and 16-bit addresses on cubes are refused by name (the host's
    //   cube LOD is a different function of the face derivatives than its 2D one: README 10.6, measured);
    // - the face: the face register holds v_cubeid's value (0.0 .. 5.0) or a constant face, written in this block. A
    //   cube ARRAY's code adds 8 * slice to it (ISA 8.2.4: face_id = slice * 8 + face), and a face that is not an
    //   integer has no defined texel: both are refused, so a cube-array program never takes this path;
    // - the sampler: cube wrap enabled (checked in sample()).
    void cube_checks(const char* n, const gfx10::SampleSuffix& x) {
        if (!(x.lod || x.lz) || x.bias || x.deriv || x.compare || x.clamp || x.offset || x.g16 || starts(n, "image_gather4") ||
            in->op == Op::image_get_lod)
            refuse(std::string(n) + " on a cube map (only level and level 0 sampling are exact)");
        if (in->a16) refuse(std::string(n) + " on a cube map with 16-bit addresses (no test material)");
        images_wave_gate((std::string(n) + " on a cube map").c_str(), true);
        // the face is the third coordinate (no extra arguments before it for these forms)
        uint32_t face = in->nsa ? (in->naddr > 2 ? in->addr[2].enc : 0) : in->addr[0].enc + 2;
        if (face < 256) refuse(std::string(n) + " on a cube map: the face is not in a vector register");
        if (!cube_face_proven(face)) refuse(std::string(n) + " on a cube map whose face is not v_cubeid's (or a constant face) in its block");
        // Constant face coordinates (the title has some, e.g. a fixed texel of face 5 at (1.995, 1.995)): a point exactly
        // on an edge of a face that loses the host's tie order (z before y before x, D3D's and the ISA's), or outside
        // the face, is not handed to the host's cube unit on THAT face: refused (computed coordinates: README 10.8).
        uint32_t ub, vb, fb;
        uint32_t ureg = in->nsa ? in->addr[0].enc : in->addr[0].enc, vreg = in->nsa ? in->addr[1].enc : in->addr[0].enc + 1;
        if (vgpr_constant_in_block(ureg, ub) && vgpr_constant_in_block(vreg, vb) && vgpr_constant_in_block(face, fb)) {
            float u, v, fc;
            memcpy(&u, &ub, 4), memcpy(&v, &vb, 4), memcpy(&fc, &fb, 4);
            if (!(u > 1.0f && u < 2.0f && v > 1.0f && v < 2.0f)) {
                bool inside = u >= 1.0f && u <= 2.0f && v >= 1.0f && v <= 2.0f;
                bool u_edge = u == 1.0f || u == 2.0f, v_edge = v == 1.0f || v == 2.0f;
                // X faces: sc = -+z (loses to z), tc = -y (loses to y); Y faces: sc = x (wins), tc = +-z (loses to z)
                bool loses = fc < 2.0f ? (u_edge || v_edge) : fc < 4.0f ? v_edge : false;
                if (!inside || loses)
                    refuse(sfmt("%s on a cube map at constant face coordinates (%g, %g) on face %g: on an edge the face loses, or outside it",
                                n, u, v, fc));
            }
        }
    }
    // The last instruction before this one in its block that writes VGPR `reg`, or nullptr.
    const Inst* vgpr_writer_in_block(uint32_t reg) const {
        for (size_t k = in_index; k > 0 && !leaders.count(insts[k].offset);) {
            const Inst& i = insts[--k];
            for (unsigned j = 0; j < i.ndst; ++j) {
                const Operand& d = i.dst[j];
                if (d.enc >= 256 && reg >= d.enc && reg < d.enc + std::max<uint32_t>(d.width, 1)) return &i;
            }
        }
        return nullptr;
    }
    // A VGPR whose value is a constant written in this block (a plain v_mov_b32 of a constant).
    bool vgpr_constant_in_block(uint32_t reg, uint32_t& bits) const {
        const Inst* i = vgpr_writer_in_block(reg);
        if (!i || i->op != Op::v_mov_b32 || !i->src[0].is_const() || i->has_sdwa || i->has_dpp || i->has_dpp8) return false;
        bits = i->src[0].const_bits();
        return true;
    }
    // An R8_UINT store is independent of narrowing rules if the 16-bit first component is in range.
    // Stay in this block and stop if a lane could become active after the candidate definition.
    bool d16_store_fits_uint8(uint32_t vreg) const {
        const uint32_t reg = 256 + vreg;
        for (size_t k = in_index; k-- > 0;) {
            const Inst& i = insts[k];
            if (i.offset < cur->offset || i.op == Op::unknown || opaque_sgpr_use(i) ||
                (writes_exec(i) && !narrows_exec(i))) break;
            for (unsigned d = 0; d < i.ndst; ++d) {
                const Operand& dst = i.dst[d];
                if (!dst.is_vgpr() || reg < dst.enc || reg >= dst.enc + dst.width) continue;
                if (reg != dst.enc || i.has_sdwa || i.has_dpp || i.has_dpp8 ||
                    i.opsel || i.omod || i.clamp) return false;
                if (i.op == Op::v_mov_b32 && i.src[0].is_const())
                    return !i.src[0].abs && !i.src[0].neg && (i.src[0].const_bits() & 0xffffu) <= 0xffu;
                return i.op == Op::v_lshrrev_b64 && i.src[1].is_const() && i.src[1].const_bits() == 0;
            }
        }
        return false;
    }
    // The face: v_cubeid_f32 without output modifiers, or a constant whose float value is 0, 1, 2, 3, 4 or 5.
    bool cube_face_proven(uint32_t reg) const {
        const Inst* i = vgpr_writer_in_block(reg);
        if (i && i->op == Op::v_cubeid_f32) return !i->omod && !i->clamp && !i->has_sdwa && !i->has_dpp && !i->has_dpp8;
        uint32_t b;
        if (!vgpr_constant_in_block(reg, b)) return false;
        for (uint32_t face = 0; face < 6; face++) {
            float v = (float)face;
            uint32_t fb;
            memcpy(&fb, &v, 4);
            if (b == fb) return true;
        }
        return false;
    }

    // (translator 109) image_gather4_l and image_gather4_l_o on a 2D image (README.md "Gathers at a level"). The host
    // has no gather at a level (D3D11.3 22.4.2: gather4 uses "the top level of any mip pyramid"), so the emitter
    // fetches the footprint's four texels with Load at the level the console selects (emit_hlsl.cpp gather_level).
    // What makes that the console's result, checked here:
    // - the level: the code's LOD is a whole number or an infinity and never NaN in every lane (float_facts, proven
    //   from its defining arithmetic), and the sampler's LOD bias and MIN_LOD are whole numbers, MAX_LOD too unless it
    //   is 15 or more (past every level a view can have): then clamp(lod + bias, MIN_LOD, MAX_LOD) is a whole number, which
    //   every mip selection rule (point: nearest, linear: weight 0 on the next level) takes as it is, and the view's
    //   levels clamp it; MIP_FILTER none (base level only) is refused;
    // - the footprint: the rule the host's texture unit applies to its own Gather, measured on the RTX 5080 / 621.14
    //   (emit_hlsl.cpp xl_gather_left: NaN to 0, the coordinate cut to 21 fractional bits, times the size, rounded to 8
    //   fractional bits half up, minus half a texel; D3D11.3's reference arithmetic misses some probed coordinates:
    //   README.md "Gathers at a level"), coordinates clamped at +-16; texel offsets must be constants in [-8, 7] in
    //   every lane (every reaching definition), the range for which that clamp never moves a footprint into the image;
    // - the edges: CLAMP_LAST_TEXEL (D3D CLAMP) and CLAMP_BORDER (BORDER) on X and Y, applied to the integer texel
    //   addresses as D3D11.3 7.18.9; a border texel takes the value the host's own Gather returns for the border with the
    //   same sampler and view (format defaults and component mapping are the host texture unit's, as at level 0);
    // - the sampler words are constants (an immediate sampler) without FORCE_UNNORMALIZED, MC_COORD_TRUNC, TRUNC_COORD,
    //   FORCE_DEGAMMA, SKIP_DEGAMMA, a filter mode, a secondary bias or a border colour table.
    // `count` is the instruction's address count; the level is its last address.
    void gather_level_checks(const char* n, const gfx10::SampleSuffix& x, int samp, uint32_t count) {
        const std::string what = std::string(n) + " (gather at a level)";
        if (in->dim != 1) refuse(what + " on an image that is not 2D");
        if (in->a16 || in->d16) refuse(what + " with 16-bit addresses or data");
        if (samp < 0 || f.resources[samp].root_type != 4)
            refuse(what + " through a sampler whose words are not constants");
        const uint32_t* w = f.resources[samp].words;
        const uint32_t cx = w[0] & 7, cy = (w[0] >> 3) & 7;
        if ((cx != 2 && cx != 6) || (cy != 2 && cy != 6))
            refuse(sfmt("%s with address modes %u / %u (only clamp and border are proven)", what.c_str(), cx, cy));
        if ((w[0] >> 15 & 1) || (w[0] >> 19 & 1) || (w[0] >> 20 & 1) || (w[0] >> 27 & 1) || (w[0] >> 29 & 3) || (w[0] >> 31 & 1))
            refuse(sfmt("%s through sampler word 0 %#x (unnormalized, truncated or degamma coordinates or a filter mode)", what.c_str(), w[0]));
        const uint32_t min_lod = w[1] & 0xfff, max_lod = (w[1] >> 12) & 0xfff, bias = w[2] & 0x3fff, mip = (w[2] >> 26) & 3;
        if ((min_lod & 0xff) || ((max_lod & 0xff) && max_lod < 15u * 256u) || (bias & 0xff) || ((w[2] >> 14) & 0x3f) || mip == 0)
            refuse(sfmt("%s through sampler words %#x %#x (a level clamp or bias that is not a whole number, or no mip filter)", what.c_str(), w[1], w[2]));
        // the console unit's order when the two cross is not measured (D3D: MinLOD wins; AUDIT S6)
        if (min_lod > max_lod) refuse(sfmt("%s through sampler word 1 %#x (MIN_LOD above MAX_LOD)", what.c_str(), w[1]));
        if ((w[3] >> 30) == 3) refuse(what + " with a border colour table");
        // the level: the last address register
        const uint32_t k = count - 1;
        if (!in->nsa && in->addr[0].enc < 256) refuse(what + ": the address is not in vector registers");
        if (in->nsa && k >= in->naddr) refuse("image address with fewer registers than its kind needs");
        Operand lod{(uint16_t)(in->nsa ? in->addr[k].enc : in->addr[0].enc + k)};
        FloatFacts ff;
        facts_budget = kFactsBudget, facts_spent = false;
        const bool proven = float_facts(lod, in_index, 24, ff);
        if (getenv("XS_FACTS"))
            fprintf(stderr, "float facts: level proof at +%#x took %d of %d steps\n", in->offset, kFactsBudget - std::max(facts_budget, 0), kFactsBudget);
        if (facts_spent) refuse(sfmt("%s whose level proof exceeded its budget of %d steps", what.c_str(), kFactsBudget));
        if (!proven || !ff.integral || !ff.nonnan)
            refuse(what + " whose level is not proven a whole number (or an infinity) that is never NaN");
        if (x.offset) {
            // every definition a lane active here can read (vgpr_reaching_defs: EXEC and joins respected; AUDIT S4: the
            // block's last writer alone missed lanes that an in-block EXEC restore re-enabled) is a plain v_mov_b32 of a
            // constant whose X and Y are in [-8, 7]: xl_gather_left's clamp at +-16 is argued for that range
            const uint32_t oreg = in->addr[0].enc;
            std::vector<size_t> defs;
            if (oreg < 256 || !vgpr_reaching_defs(oreg, in_index, defs) || defs.empty())
                refuse(what + " with texel offsets that are not constants");
            for (size_t d : defs) {
                const Inst& m = insts[d];
                if (m.op != Op::v_mov_b32 || !m.src[0].is_const() || m.src[0].neg || m.src[0].abs || m.has_sdwa || m.has_dpp ||
                    m.has_dpp8)
                    refuse(what + " with texel offsets that are not constants");
                const uint32_t ob = m.src[0].const_bits();
                const int ox = (int32_t)(ob << 26) >> 26, oy = (int32_t)(ob << 18) >> 26;
                if (ox < -8 || ox > 7 || oy < -8 || oy > 7)
                    refuse(sfmt("%s with texel offsets (%d, %d) outside [-8, 7]", what.c_str(), ox, oy));
            }
        }
    }

    // image_sample* and image_gather4*: one ImgSample statement (unguarded, so that every lane of the quad takes
    // part in the implicit derivatives as on the GPU), then the enabled channels into the data registers.
    void sample() {
        const char* n = gfx10::name(in->op);
        gfx10::SampleSuffix x = gfx10::sample_suffix(n);
        if (in->dim == 3) cube_checks(n, x);
        bool gather = starts(n, "image_gather4");
        // image_get_lod: the LOD an implicit sample at these coordinates would take, clamped to the view and sampler
        // (channel 0) and unclamped (channel 1): CalculateLevelOfDetail / ...Unclamped (proof: tests/gfx/getlod)
        bool getlod = in->op == Op::image_get_lod;
        if (getlod && (in->dmask & ~3u)) refuse("image_get_lod with channels other than the two levels");
        if (getlod && (in->dim == 4 || in->dim == 5)) refuse("image_get_lod on an array (no test material: the SDK's compiler fills the slice from an entry register)");
        // Texel offsets (translator 54): only on gathers (no comparison) of 2D images with 32-bit addresses (the title's
        // forms; arrays, comparison and a16 have no test material). The offset dword comes first in the address (ISA 8.2.5: { offset } { bias } { z-compare } { derivative } { body }), three
        // six-bit signed integers X = [5:0], Y = [13:8], Z = [21:16]; the texture unit adds them to the integer texel
        // address of the footprint, before the sampler's address mode (D3D's gather4_po, the same six-bit range). The
        // host's Gather with a programmable offset is that operation, so the footprint, the wrap, mirror, clamp and
        // border handling at the image's edges are the host unit's own (tests/gatheroff). A coordinate shifted by
        // offset / size instead (another project's lowering) equals it only while offset / size is exact and the sum
        // does not round (a power-of-two size, a coordinate whose last place is at most 1 / size); otherwise the
        // footprint moves by a fraction of a texel and can pick other texels near a texel boundary.
        if (has(n, "gather4h") || ((has(n, "_o") || x.offset) && !(gather && !x.compare && in->dim == 1 && !in->a16)))
            refuse(std::string(n) + " (texel offsets)");
        // (translator 109) A gather with texel offsets or a level in the wave model runs only in a per-lane form (paired
        // or hybrid: each lane's image operation in a host thread of its own, as in the lane model); translate.cpp
        // refuses it in the software wave model (GPU time per dispatch not measured) unless XS_IMAGES_WAVE=1.
        if (gather && (x.offset || x.lod) && wave && !images_wave_enabled()) f.needs_per_lane_form = true;
        else if (x.offset) images_wave_gate((std::string(n) + " with texel offsets").c_str());
        if (x.g16) refuse(std::string(n) + " (16-bit derivatives)");
        if (in->tfe || in->lwe || in->unorm) refuse(std::string(n) + " with tfe/lwe/unorm");
        uint32_t dim = in->dim;
        // the host's comparison sampling takes no level, bias or gradients before SM 6.8, and Gather no level, bias or
        // clamp: the emitter would drop them, so these forms are refused by name
        if (x.compare && (x.lod || x.bias || x.deriv)) refuse(std::string(n) + " (comparison with a level, bias or gradients)");
        // (translator 109) image_gather4_l / _l_o on 2D images: gather_level_checks; bias, gradients and clamp stay refused
        const bool gather_level = gather && x.lod && !x.bias && !x.deriv && !x.clamp && !x.compare;
        if (gather && !gather_level && (x.lod || x.bias || x.deriv || x.clamp)) refuse(std::string(n) + " (gather with a level, bias, gradients or clamp)");
        if (dim >= 6) refuse(std::string(n) + " on a multisampled image");
        static const uint8_t coords[8] = {1, 2, 3, 3, 2, 3, 3, 4};
        static const uint8_t grads[8] = {1, 2, 3, 2, 1, 2, 2, 2};
        uint32_t count = x.offset + coords[dim] + x.bias + x.compare + (x.deriv ? 2 * grads[dim] : 0) + x.lod + x.clamp;
        int res = desc_of(in->rsrc);
        auto& r = f.resources[res];
        if (r.cls != 0) refuse(std::string(n) + " on a resource that is not a shader resource view");
        uint8_t want = kind_of_dim(dim);
        if (!r.kind) r.kind = want;
        if (r.kind != want) refuse(sfmt("%s with dim %u on a %s", n, dim, resource_kind_name(r.kind)));
        r.sampled = true;
        if (!getlod) note_channel_type(res, 1);  // the levels do not read texels
        Val sampler_index;
        int samp = sampler_of(in->samp, x.compare, x.lod || x.lz, sampler_index);
        if (gather_level) gather_level_checks(n, x, samp, count);
        if (samp >= 0) {
            f.resources[samp].compare |= x.compare;
            f.resources[samp].sampler_3d |= dim == 2;
        }
        if (dim == 3) {
            // the console's seamless cube filtering is S# word 0 bit 28 clear (DISABLE_CUBE_WRAP: "disables seamless DX10
            // cubemaps, allows cubemaps to clamp according to clamp_x and clamp_y"); the host's cube unit is always
            // seamless. Words known here are checked; heap and table samplers are counted by the device module.
            if (samp >= 0 && (f.resources[samp].words[0] >> 28 & 1))
                refuse(std::string(n) + " on a cube map through a constant sampler with cube wrap disabled");
            if (runtime_sampler_used) refuse(std::string(n) + " on a cube map through a runtime sampler lookup");
        }
        if (in->a16 && (x.deriv || x.compare)) refuse(std::string(n) + " with 16-bit addresses (gradients / compare: no test material)");
        std::vector<Val> addr = image_address(count, x.offset + x.bias);  // (a16: conversions before the sample)
        Val q = Val::q(in->offset);
        auto& s = L(Opc::ImgSample, q);
        s.res = res, s.samp = samp, s.aux = (uint8_t)dim;
        s.ri = desc_index(in->rsrc), s.si = samp >= 0 ? desc_index(in->samp) : sampler_index;
        s.x = std::move(addr);
        uint32_t fl = 0;
        if (x.lod) fl |= ir::kImgLod;
        if (x.offset) fl |= ir::kImgOffset;
        if (x.bias) fl |= ir::kImgBias;
        if (x.lz) fl |= ir::kImgLz;
        if (x.deriv) fl |= ir::kImgDeriv;
        if (x.coarse) fl |= ir::kImgCoarse;
        if (x.compare) fl |= ir::kImgCompare;
        if (x.clamp) fl |= ir::kImgClamp;
        if (getlod) fl |= ir::kImgGetLod;
        if (gather) {
            int c = -1;
            for (int k = 0; k < 4; k++)
                if (in->dmask >> k & 1) c = c < 0 ? k : 9;
            if (c < 0 || c > 3) refuse("gather4 whose dmask selects not exactly one channel");
            fl |= ir::kImgGather | (uint32_t)c << 8;
        }
        s.imm = fl;
        const Operand& data = in->dst[0];
        std::vector<Val> t;
        for (int ch = 0; ch < 4; ch++) {
            if (!gather && !(in->dmask >> ch & 1)) continue;
            t.push_back(tmp());
            L(Opc::Extract, t.back(), q).imm = (uint32_t)ch;
        }
        image_results(t, data, true);
    }

    // The channels of an image result into the data registers: one each, or with d16 two 16-bit values a register
    // (low half first): floats rounded to half (to nearest even), integers cut to 16 bits.
    void image_results(std::vector<Val> t, const Operand& data, bool floats) {
        if (in->d16) {
            std::vector<Val> h;
            for (auto& x : t) {
                Val y = tmp();
                if (floats) L(Opc::F32ToF16, y, x);
                else L(Opc::And, y, x, Val::imm(0xffff));
                h.push_back(y);
            }
            t.clear();
            for (size_t i = 0; i < h.size(); i += 2) {
                if (i + 1 == h.size()) {
                    t.push_back(h[i]);
                    continue;
                }
                Val hi = tmp(), w = tmp();
                L(Opc::Shl, hi, h[i + 1], Val::imm(16));
                L(Opc::Or, w, h[i], hi);
                t.push_back(w);
            }
        }
        uint32_t width = in->d16 ? (uint32_t)t.size() : data.width;
        if (t.size() != width || (!in->d16 && t.size() != data.width)) refuse("image result registers do not match the channels it returns");
        for (size_t i = 0; i < t.size(); i++) L(Opc::Copy, Val::v(data.enc - 256 + (uint32_t)i), t[i]);
    }

    // The channels an image store writes (dmask; the texture unit fills 0 for the missing ones, ISA 8.2.5 "Writes"):
    // one register each, or with d16 two 16-bit values a register, low half first: halves widened for a float view
    // (exact: every half is a float), integers zero-extended (translator 54 for 3D images and 2D arrays, tests/imgd16)
    // Translator 104: a d16 store's values are the halves zero-extended (what an integer view takes); the store carries
    // kStoreHalves and the emitter widens them for a float declaration (bit for bit since translator 114:
    // xl_half_to_float, every half is a float), so that channel-class twins can give each arm its own form (emit_hlsl.cpp store_twin).
    void store_values(int res, const Operand& data, Val vals[4]) {
        if (in->d16) {
            if (f.resources[res].is_float < 0) f.resources[res].is_float = 1;
            for (int ch = 0, k = 0; ch < 4; ch++) {
                if (!(in->dmask >> ch & 1)) {
                    vals[ch] = Val::imm(0);
                    continue;
                }
                Val h = tmp();
                if (k & 1) L(Opc::LShr, h, Val::v(data.enc - 256 + k / 2), Val::imm(16));
                else L(Opc::And, h, Val::v(data.enc - 256 + k / 2), Val::imm(0xffff));
                vals[ch] = h;
                k++;
            }
        } else {
            note_store_type(res, data.enc - 256);
            for (int ch = 0, k = 0; ch < 4; ch++) vals[ch] = (in->dmask >> ch & 1) ? Val::v(data.enc - 256 + k++) : Val::imm(0);
        }
    }

    void mimg() {
        const char* n = gfx10::name(in->op);
        if (starts(n, "image_sample") || starts(n, "image_gather4") || in->op == Op::image_get_lod) return sample();
        if (in->op == Op::image_get_resinfo) return resinfo();
        if (starts(n, "image_atomic_")) return image_atomic();
        bool load = in->op == Op::image_load || in->op == Op::image_load_mip, store = in->op == Op::image_store;
        if (!load && !store) refuse(n);
        if (in->dim != 0 && in->dim != 1 && in->dim != 2 && in->dim != 5) refuse(sfmt("%s on an image that is not 1D, 2D, 3D or a 2D array", n));
        if (in->dim == 0 && (in->a16 || (store && in->d16)))
            refuse(sfmt("%s of a 1D image with 16-bit coordinates or 16-bit data", n));
        if (in->tfe || in->lwe) refuse(std::string(n) + " with tfe/lwe");
        if (in->d16 && in->a16 && in->dim != 1 && in->dim != 0) refuse(std::string(n) + " with d16 and 16-bit coordinates on a 3D or array image");
        if (in->d16 && in->dim != 1 && in->dim != 0) images_wave_gate((std::string(n) + " with d16 on a 3D or array image").c_str());
        int res = desc_of(in->rsrc);
        auto& r = f.resources[res];
        r.narrow_image |= in->d16;
        uint8_t want = kind_of_dim(in->dim);
        if (!r.kind) r.kind = want;
        if (r.kind != want) refuse(sfmt("%s on a %s", n, resource_kind_name(r.kind)));
        if (in->dim == 0 && store) {
            // translator 52: a 1D store (the title's offline compute programs, image_store dmask 0xf), as the 2D one
            // with one coordinate (tests/imgstore1d)
            if (r.cls != 1) refuse("image store to a resource that is not a UAV");
            r.written = true;
            const Operand& data = in->src[0];
            note_store_type(res, data.enc - 256);
            Val vals[4];
            for (int ch = 0, k = 0; ch < 4; ch++) vals[ch] = (in->dmask >> ch & 1) ? Val::v(data.enc - 256 + k++) : Val::imm(0);
            auto& s = L(Opc::ImgStore, Val{}, Val::v(in->addr[0].enc - 256), Val::imm(0));
            s.guard = guard;
            s.c = vals[0], s.d = vals[1], s.e = vals[2], s.f = vals[3];
            s.res = res, s.aux = 1;
            return;
        }
        if (in->dim == 0) {
            // 1D: the coordinate, then the mip level (image_load_mip)
            Val x = Val::v(in->addr[0].enc - 256), mip = Val::imm(0);
            if (in->op == Op::image_load_mip) mip = in->nsa ? Val::v(in->addr[1].enc - 256) : Val::v(in->addr[0].enc - 256 + 1);
            const Operand& data = in->dst[0];
            note_channel_type(res, loaded_value_type(data.enc - 256, data.width));
            std::vector<Val> t;
            for (int ch = 0; ch < 4; ch++) {
                if (!(in->dmask >> ch & 1)) continue;
                t.push_back(tmp());
                auto& s1 = L(Opc::ImgLoad, t.back(), x, Val::imm(0), mip);
                s1.imm = ch, s1.res = res, s1.aux = 1;
                if (in_index == width_image) s1.guard = guard;
            }
            if (in_index == width_image) width_image = SIZE_MAX;
            // d16 (the title's vertex programs): halves, as for 2D (tests/gfx/load1d16)
            if (in->d16 && f.resources[res].is_float < 0) f.resources[res].is_float = 1;
            image_results(t, data, f.resources[res].is_float == 1);
            return;
        }
        if (in->dim != 1) return image_access_3(res, load);
        if (store && r.cls != 1) refuse("image store to a resource that is not a UAV");
        if (store) r.written = true;
        // coordinates: one register each, or both packed as 16-bit halves of one (a16)
        Val x, y, mip = Val::imm(0);
        if (in->nsa) {
            x = Val::v(in->addr[0].enc - 256), y = Val::v(in->addr[1].enc - 256);
            if (in->a16) refuse("image access with NSA and 16-bit coordinates");
            if (in->op == Op::image_load_mip) mip = Val::v(in->addr[2].enc - 256);
        } else if (in->a16) {
            Val a = Val::v(in->addr[0].enc - 256);
            x = tmp(), y = tmp();
            L(Opc::And, x, a, Val::imm(0xffff));
            L(Opc::LShr, y, a, Val::imm(16));
            if (in->op == Op::image_load_mip) refuse("image_load_mip with 16-bit coordinates");
        } else {
            x = Val::v(in->addr[0].enc - 256), y = Val::v(in->addr[0].enc - 256 + 1);
            if (in->op == Op::image_load_mip) mip = Val::v(in->addr[0].enc - 256 + 2);
        }
        if (load) {
            const Operand& data = in->dst[0];
            note_channel_type(res, loaded_value_type(data.enc - 256, data.width, g.stage == HwStage::CS && !r.cls && !in->d16));
            // An optional scalar image load may join a float sentinel before any arithmetic.
            // This selects a candidate variant only. The command list verifies the actual view.
            if (g.offline && g.stage == HwStage::CS && !r.cls && r.root_type == 3 && r.root_param < 64 &&
                r.table_index < 64 && !in->d16 && data.width == 1 && in_index + 3 < insts.size()) {
                // A scalar depth load may stage its bits through LDS. Pair this evidence
                // with a replicated volume store in the same table after lowering.
                if (in_index + 4 < insts.size()) {
                    const auto& write = insts[in_index + 4];
                    r.lds_texture_input |= insts[in_index + 1].op == Op::v_lshl_add_u32 &&
                        insts[in_index + 2].op == Op::v_lshlrev_b32 && insts[in_index + 3].op == Op::s_waitcnt &&
                        write.op == Op::ds_write_b32 && write.src[1].enc == data.enc;
                }
                const auto& jump = insts[in_index + 1];
                const auto& fallback = insts[in_index + 2];
                if (jump.op == Op::s_branch && jump.target == insts[in_index + 3].offset &&
                    fallback.op == Op::v_mov_b32 && !fallback.has_sdwa && !fallback.has_dpp &&
                    fallback.dst[0].enc == data.enc && fallback.src[0].is_const() &&
                    fallback.src[0].const_bits() == 0xbf800000u)
                    r.float_fallback = true;
            }
            std::vector<Val> t;
            for (int ch = 0, k = 0; ch < 4; ch++) {
                if (!(in->dmask >> ch & 1)) continue;
                t.push_back(tmp());
                auto& s = L(Opc::ImgLoad, t.back(), x, y, mip);
                s.imm = ch, s.res = res;
                k++;
            }
            if (in->d16 && f.resources[res].is_float < 0) f.resources[res].is_float = 1;  // halves: float channels
            image_results(t, data, f.resources[res].is_float == 1);
        } else {
            const Operand& data = in->src[0];
            Val vals[4];
            store_values(res, data, vals);
            auto& s = L(Opc::ImgStore, Val{}, x, y);
            s.guard = guard;
            s.c = vals[0], s.d = vals[1], s.e = vals[2], s.f = vals[3];
            s.res = res;
            if (in->d16) s.imm = ir::kStoreHalves;
        }
    }

    // image_atomic_*: one host atomic on the texel of a 2D, 3D or 2D-array UAV declared with one integer channel (HLSL
    // atomics need a scalar integer texel). glc returns the old value into the data register(s).
    // - 32-bit forms (dmask 0x1, cmpswap 0x3): RWTexture2D<uint>; the view must be R32_UINT or R32_SINT, as the console's
    //   atomic unit needs a 32-bit integer format too.
    // - 64-bit forms (dmask 0x3, cmpswap 0xf; RDNA2 ISA 8.2.x "Atomics": the element is one 64-bit component on a
    //   64-bit-per-texel surface, data in consecutive registers, low dword first; cmpswap: the new value in d[0:1], the
    //   compared one in d[2:3]): RWTexture2D<uint64_t> (Binding::atomic 2), shader model 6.6; the view must be R32G32_UINT
    //   (the only format HLSL's 64-bit typed atomics accept) and the device needs AtomicInt64OnTypedResourceSupported
    //   (+ ...OnDescriptorHeapResourceSupported for a heap view). The title's visibility-buffer write is umax of this form.
    // - a16 (2D only, no NSA): both coordinates in one register, x in bits 15:0 and y in 31:16, unsigned (instructions
    //   without a sampler take their addresses as uint; ISA 8.2.3 and "A16 instructions").
    // Signed min/max would need an int declaration: refused by name, as are inc/dec, float forms, 64-bit sub, tfe/lwe/d16
    // and a16 on 3D images and arrays (no program of ours makes them).
    // Proof: tests/imgatomic (32-bit, every form, with and without the old value; contended texels for the title's umin),
    // tests/imgatomic64 (64-bit, every form; the ACO cook makes the a16 form from uint16_t2 coordinates).
    void image_atomic() {
        std::string n = gfx10::name(in->op);
        static const std::pair<const char*, Atomic> kinds[] = {
            {"image_atomic_add", Atomic::Add}, {"image_atomic_sub", Atomic::Sub}, {"image_atomic_umin", Atomic::MinU},
            {"image_atomic_umax", Atomic::MaxU}, {"image_atomic_and", Atomic::And}, {"image_atomic_or", Atomic::Or},
            {"image_atomic_xor", Atomic::Xor}, {"image_atomic_swap", Atomic::Xchg}, {"image_atomic_cmpswap", Atomic::CmpXchg}};
        int kind = -1;
        for (auto& [nm, k] : kinds)
            if (n == nm) kind = (int)k;
        if (kind < 0) refuse(n);
        if (in->tfe || in->lwe || in->d16) refuse(n + " with tfe/lwe/d16");
        if (in->dim != 1 && in->dim != 2 && in->dim != 5) refuse(n + " on an image that is not 2D, 3D or a 2D array");
        if (in->a16 && (in->dim != 1 || in->nsa)) refuse(n + " with 16-bit coordinates on a 3D image, an array or in NSA form");
        bool cmp_kind = kind == (int)Atomic::CmpXchg;
        bool wide = in->dmask == (cmp_kind ? 0xfu : 3u);
        if (!wide && in->dmask != (cmp_kind ? 3u : 1u)) refuse(n + sfmt(" with dmask %#x", in->dmask));
        if (wide && kind == (int)Atomic::Sub) refuse(n + " (64-bit sub)");
        int res = desc_of(in->rsrc);
        auto& r = f.resources[res];
        uint8_t want = kind_of_dim(in->dim);
        if (!r.kind) r.kind = want;
        if (r.kind != want) refuse(n + " on a " + resource_kind_name(r.kind));
        if (r.cls != 1) refuse("image atomic on a resource that is not a UAV");
        uint8_t width = wide ? 2 : 1;
        if (r.atomic && r.atomic != width) refuse("image atomics of 32 and of 64 bits on one view");
        note_channel_type(res, 0);
        r.written = true, r.atomic = width;
        Val x, y;
        std::vector<Val> a;
        if (in->dim == 1) {
            if (in->a16) {
                Val w = Val::v(in->addr[0].enc - 256);
                x = tmp(), y = tmp();
                L(Opc::And, x, w, Val::imm(0xffff));
                L(Opc::LShr, y, w, Val::imm(16));
            } else if (in->nsa) {
                x = Val::v(in->addr[0].enc - 256), y = Val::v(in->addr[1].enc - 256);
            } else {
                x = Val::v(in->addr[0].enc - 256), y = Val::v(in->addr[0].enc - 256 + 1);
            }
        } else {
            a = image_address(3);
        }
        const Operand& data = in->src[0];
        uint32_t d0 = data.enc - 256;
        if (wide) {
            // 64-bit: value (lo, hi) in d0, d0 + 1; cmpswap's compared value in d0 + 2, d0 + 3; the old value (glc) into
            // d0, d0 + 1 through a 4-dword temporary (channels x, y)
            Val old = in->glc ? Val::q(in->offset) : Val{};
            auto& s = L(Opc::ImgAtomic64, old, x, y, Val::v(d0));
            s.e = Val::v(d0 + 1);
            if (cmp_kind) s.d = Val::v(d0 + 2), s.f = Val::v(d0 + 3);
            s.guard = guard;
            s.x = a, s.res = res, s.aux = (uint8_t)kind;
            if (in->glc) {
                for (uint32_t ch = 0; ch < 2; ch++) {
                    Val t = tmp();
                    L(Opc::Extract, t, old).imm = ch;
                    L(Opc::Copy, Val::v(d0 + ch), t);
                }
            }
            return;
        }
        Val v = Val::v(d0), cmp;
        if (cmp_kind) cmp = Val::v(d0 + 1);  // data: the new value, then the compared one
        if (kind == (int)Atomic::Sub) {  // (the ACO cook makes image_atomic_sub of an add of 0 - a)
            Val ng = tmp();
            L(Opc::Sub, ng, Val::imm(0), v);
            v = ng, kind = (int)Atomic::Add;
        }
        Val old = in->glc ? tmp() : Val{};
        auto& s = L(Opc::ImgAtomic, old, x, y, v);
        s.guard = guard;
        s.d = cmp, s.x = a, s.res = res, s.aux = (uint8_t)kind;
        if (in->glc) L(Opc::Copy, Val::v(d0), old);
    }

    // image_get_resinfo: the size of the view at the mip level in the address register (HLSL GetDimensions)
    void resinfo() {
        const char* n = gfx10::name(in->op);
        if (in->dim >= 6 || in->dim == 3) refuse(std::string(n) + " of a multisampled or cube image");
        if (in->tfe || in->lwe || in->d16 || in->a16) refuse(std::string(n) + " with tfe/lwe/d16/a16");
        int res = desc_of(in->rsrc);
        auto& r = f.resources[res];
        uint8_t want = kind_of_dim(in->dim);
        if (!r.kind) r.kind = want;
        if (r.kind != want) refuse(sfmt("%s with dim %u on a %s", n, in->dim, resource_kind_name(r.kind)));
        Val q = Val::q(in->offset);
        auto& s = L(Opc::ImgInfo, q, in->nsa ? Val::v(in->addr[0].enc - 256) : Val::v(in->addr[0].enc - 256));
        s.res = res, s.aux = in->dim, s.ri = desc_index(in->rsrc);
        const Operand& data = in->dst[0];
        std::vector<Val> t;
        for (int ch = 0; ch < 4; ch++) {
            if (!(in->dmask >> ch & 1)) continue;
            t.push_back(tmp());
            L(Opc::Extract, t.back(), q).imm = (uint32_t)ch;
        }
        if (t.size() != data.width) refuse("image result registers do not match the channels it returns");
        for (size_t i = 0; i < t.size(); i++) L(Opc::Copy, Val::v(data.enc - 256 + (uint32_t)i), t[i]);
    }

    // image_load / image_store on a 3D image or a 2D array: three coordinates (x, y, z or slice), plus the mip
    // level for image_load_mip. One ImgLoad per channel / one ImgStore, coordinates in x[].
    void image_access_3(int res, bool load) {
        auto& r = f.resources[res];
        const char* n = gfx10::name(in->op);
        if (!load && r.cls != 1) refuse("image store to a resource that is not a UAV");
        if (!load) r.written = true;
        const bool mip = in->op == Op::image_load_mip;
        std::vector<Val> a;
        if (in->a16) {
            if (!load) refuse(std::string(n) + " with 16-bit coordinates");
            if (mip && r.cls != 0) refuse("a16 image_load_mip through a UAV (host UAV bindings expose one mip)");
            if (in->nsa && in->naddr < 2) refuse("a16 image load with fewer than two address registers");
            // Unsampled a16 coordinates are packed unsigned integers: (x,y), then (z/slice,mip).
            const uint32_t address = in->addr[0].enc - 256;
            for (uint32_t component = 0; component < (mip ? 4u : 3u); ++component) {
                const uint32_t word = component / 2;
                Val packed = Val::v(in->nsa ? in->addr[word].enc - 256 : address + word);
                Val coord = tmp();
                if (component & 1) L(Opc::LShr, coord, packed, Val::imm(16));
                else L(Opc::And, coord, packed, Val::imm(0xffff));
                a.push_back(coord);
            }
        } else {
            a = image_address(mip ? 4 : 3);
        }
        if (!mip) a.push_back(Val::imm(0));
        if (load) {
            const Operand& data = in->dst[0];
            note_channel_type(res, in->d16 ? d16_loaded_type(data.enc - 256, data.width) : loaded_value_type(data.enc - 256, data.width));
            std::vector<Val> t;
            for (int ch = 0; ch < 4; ch++) {
                if (!(in->dmask >> ch & 1)) continue;
                t.push_back(tmp());
                auto& s = L(Opc::ImgLoad, t.back());
                s.x = a, s.imm = (uint32_t)ch, s.res = res, s.aux = in->dim;
            }
            if (in->d16) {
                // halves, as for 2D (translator 54, tests/imgd16)
                if (f.resources[res].is_float < 0) f.resources[res].is_float = 1;
                image_results(t, data, f.resources[res].is_float == 1);
            } else {
                for (size_t i = 0; i < t.size(); i++) L(Opc::Copy, Val::v(data.enc - 256 + (uint32_t)i), t[i]);
            }
        } else {
            const Operand& data = in->src[0];
            Val vals[4];
            store_values(res, data, vals);
            if (!in->d16 && g.offline && g.stage == HwStage::CS && in->dim == 2 && in->dmask == 15 &&
                r.root_type == 3 && r.root_param < 64 && r.table_index < 64 && in_index >= 3) {
                bool splat = true;
                for (unsigned component = 1; component <= 3; ++component) {
                    const auto& copy = insts[in_index - 3 + (component - 1)];
                    splat &= copy.op == Op::v_mov_b32 && !copy.has_dpp && !copy.has_sdwa &&
                        copy.src[0].enc == data.enc && copy.dst[0].enc == data.enc + component;
                }
                r.float_fallback |= splat;
            }
            auto& s = L(Opc::ImgStore, Val{});
            s.guard = guard;
            s.x = a, s.aux = in->dim;
            s.c = vals[0], s.d = vals[1], s.e = vals[2], s.f = vals[3];
            s.res = res;
            if (in->d16) s.imm = ir::kStoreHalves;
        }
    }

    // ds_swizzle_b32 / ds_bpermute_b32: lanes exchange values through the LDS crossbar without touching LDS. A
    // source lane outside EXEC reads as 0 (AMD's instruction-set reference for ds_bpermute; assumed the same for
    // ds_swizzle). Quad mode of ds_swizzle (offset bit 15): lane i of a quad reads lane sel[i] of it, which is how
    // the compiler forms derivatives (ddx/ddy).
    void lane_exchange() {
        const char* n = gfx10::name(in->op);
        Val l = Val::lane(), src = tmp();
        Val data = Val::v(in->src[in->op == Op::ds_swizzle_b32 ? 0 : 1].enc - 256);
        bool quad_only = false;
        if (in->op == Op::ds_swizzle_b32) {
            uint32_t off = (uint32_t)in->imm & 0xffff;
            if (off & 0x8000) {
                quad_only = true;
                Val t1 = tmp(), t2 = tmp(), t3 = tmp(), t4 = tmp(), t5 = tmp();
                L(Opc::And, t1, l, Val::imm(3));
                L(Opc::Shl, t2, t1, Val::imm(1));
                L(Opc::LShr, t3, Val::imm(off & 0xff), t2);
                L(Opc::And, t4, t3, Val::imm(3));
                L(Opc::And, t5, l, Val::imm(~3u));
                L(Opc::Or, src, t5, t4);
            } else {
                // bit mode, within groups of 32 lanes: ((lane & and) | or) ^ xor
                uint32_t am = off & 0x1f, om = off >> 5 & 0x1f, xm = off >> 10 & 0x1f;
                Val t1 = tmp(), t2 = tmp(), t3 = tmp(), t4 = tmp();
                L(Opc::And, t1, l, Val::imm(am));
                L(Opc::Or, t2, t1, Val::imm(om));
                L(Opc::Xor, t3, t2, Val::imm(xm));
                L(Opc::And, t4, l, Val::imm(~31u));
                L(Opc::Or, src, t4, t3);
            }
        } else if (in->op == Op::ds_bpermute_b32) {
            Val t1 = tmp();
            L(Opc::LShr, t1, Val::v(in->src[0].enc - 256), Val::imm(2));
            L(Opc::And, src, t1, Val::imm(W - 1));
        } else {
            refuse(n);
        }
        if (in->imm && in->op == Op::ds_bpermute_b32) refuse("ds_bpermute with an offset");
        Val val = tmp(), act = btmp(), r = tmp();
        if (f.quad) {
            if (!quad_only) refuse(std::string(n) + " across pixel quads (needs the wave model, which the pixel stage does not have)");
            L(Opc::QuadRead, val, data, src);
            L(Opc::QuadBit, act, exec(), src);
        } else {
            if (!wave) cross_lane(std::string(n) + " reads another lane");
            L(Opc::LaneRead, val, data, src);
            L(Opc::LaneBit, act, Val::s(reg::exec_lo), src);
        }
        L(Opc::Select, r, val, Val::imm(0), act);
        L(Opc::Copy, Val::v(in->dst[0].enc - 256), r);
        f.uses_lane = true;
    }

    // The bytes of LDS the console's LDS unit lets this program reach. Every DS access is checked against the
    // group's allocation (RDNA2 ISA 3.6.1, 3.6.6): a read past it returns 0, a write or atomic past it has no effect
    // and an atomic with return gives 0. The allocation is LDS_SIZE (COMPUTE_PGM_RSRC2 bits 23:15, 512-byte granules;
    // for an offline mesh stage the reader already took SPI_SHADER_PGM_RSRC2_GS) rounded up to the 1 KiB blocks the
    // GFX10.3 SPI allocates in (ISA 3.6.6 "contiguous blocks of 256 Dwords"; Mesa ac_shader_get_lds_alloc_granularity).
    // Between the declared size and the end of the allocation the console reaches real LDS, so the host array has
    // the allocation's size and the emitter checks each access against it (emit_hlsl.cpp, LdsLoad).
    uint32_t lds_allocation() {
        uint32_t bytes = g.lds_bytes;
        if (g.stage == HwStage::CS) bytes = std::max(bytes, (g.pgm_rsrc2 >> 15 & 0x1ff) * 512);
        else if (!g.offline_gfx)
            refuse("LDS in a graphics program from a container (the driver sets its allocation; the container does not say it)");
        bytes = (bytes + 1023) & ~1023u;
        if (bytes > 32768) refuse("LDS allocation above the host's 32 KiB of group shared memory");
        return bytes;
    }

    bool ds_subword() {
        uint8_t bytes = 1;
        bool write = false, sign_extend = false, packed = false, high = false;
        switch (in->op) {
            case Op::ds_write_b16_d16_hi: high = true; [[fallthrough]];
            case Op::ds_write_b16: bytes = 2; write = true; break;
            case Op::ds_write_b8_d16_hi: high = true; [[fallthrough]];
            case Op::ds_write_b8: write = true; break;
            case Op::ds_read_u16_d16_hi: high = true; [[fallthrough]];
            case Op::ds_read_u16_d16: packed = true; [[fallthrough]];
            case Op::ds_read_u16: bytes = 2; break;
            case Op::ds_read_i16: sign_extend = true; bytes = 2; break;
            case Op::ds_read_i8_d16_hi: high = true; [[fallthrough]];
            case Op::ds_read_i8_d16: packed = true; [[fallthrough]];
            case Op::ds_read_i8: sign_extend = true; break;
            case Op::ds_read_u8_d16_hi: high = true; [[fallthrough]];
            case Op::ds_read_u8_d16: packed = true; [[fallthrough]];
            case Op::ds_read_u8: break;
            default: return false;
        }
        const char* name = gfx10::name(in->op);
        if (!wave) cross_lane(std::string(name) + " needs the software wave LDS ordering");
        if (!g.lds_bytes) refuse(std::string(name) + " without declared LDS");
        f.lds_sub_bytes = lds_allocation();
        f.lds_dwords = f.lds_sub_bytes / 4;
        Val addr = Val::v(in->src[0].enc - 256);
        if (write) {
            Val data = Val::v(in->src[1].enc - 256);
            if (high) {
                Val upper = tmp();
                L(Opc::LShr, upper, data, Val::imm(16));
                data = upper;
            }
            auto& store = L(Opc::LdsSubStore, {}, addr, {}, data);
            store.imm = (uint32_t)in->imm & 0xffff;
            store.aux = bytes;
            return true;
        }
        Val d = Val::v(in->dst[0].enc - 256);
        Val value = tmp();
        auto& load = L(Opc::LdsSubLoad, value, addr, guard);
        load.imm = (uint32_t)in->imm & 0xffff;
        load.aux = bytes;
        if (sign_extend) {
            Val extended = tmp();
            L(Opc::BfeS, extended, value, Val::imm(0), Val::imm(bytes * 8));
            value = extended;
        }
        if (packed) {
            Val kept = tmp(), half = tmp();
            L(Opc::And, kept, d, Val::imm(high ? 0xffff : 0xffff0000));
            L(high ? Opc::Shl : Opc::And, half, value, Val::imm(high ? 16 : 0xffff));
            L(Opc::Or, d, kept, half);
        } else {
            L(Opc::Copy, d, value);
        }
        return true;
    }

    void ds() {
        const char* n = gfx10::name(in->op);
        if (in->op == Op::ds_swizzle_b32 || in->op == Op::ds_bpermute_b32 || in->op == Op::ds_permute_b32) return lane_exchange();
        if (in->gds) refuse(std::string(n) + " on GDS");
        if (in->op == Op::ds_append) {
            if (g.stage != HwStage::CS || !g.lds_bytes || (in->imm & 3) || in->ndst != 1 || in->nsrc != 0)
                refuse("ds_append: requires aligned compute LDS counter");
            if (g.threads[0] * g.threads[1] * g.threads[2] % W)
                refuse("ds_append: partial native wave");
            if ((uint32_t)in->imm >= lds_allocation())
                refuse("ds_append: counter outside the declared LDS allocation");
            if (!wave) cross_lane("ds_append: one atomic for the native EXEC mask");
            // RDNA2 ISA DS_APPEND: one addition of the EXEC population, old
            // value broadcast to valid lanes. No address VGPR, GDS excluded.
            f.lds_dwords = lds_allocation() / 4;
            f.lds_append = true;
            Val old = tmp();
            S(Opc::LdsAppend, old, Val::s(reg::exec_lo), W == 64 ? Val::s(reg::exec_hi) : Val::imm(0)).imm = in->imm;
            L(Opc::Copy, Val::v(in->dst[0].enc - 256), old);
            return;
        }
        if (ds_subword()) return;
        uint32_t dw = 1;  // dwords per access
        if (starts(n, "ds_read_b") || starts(n, "ds_write_b") || starts(n, "ds_read2_b") || starts(n, "ds_write2_b") || starts(n, "ds_read2st64_b") || starts(n, "ds_write2st64_b")) {
            const char* b = strstr(n, "_b") + 2;
            dw = (uint32_t)atoi(b) / 32;
            if (!dw) refuse(n);
        } else if (has(n, "64") && !has(n, "st64")) {
            refuse(n);
        }
        if (has(n, "b8") || has(n, "b16") || has(n, "_f32") || has(n, "u8") || has(n, "i8") || has(n, "i16") || has(n, "u16")) refuse(n);
        bool two = has(n, "read2") || has(n, "write2");
        // read2/write2 offsets count elements (of 4 or 8 bytes, times 64 for st64)
        uint32_t scale = (has(n, "st64") ? 64 : 1) * 4 * dw;
        uint32_t o0 = two ? (in->imm & 0xff) * scale : (uint32_t)in->imm & 0xffff;
        uint32_t o1 = (in->imm >> 8 & 0xff) * scale;
        if (!g.lds_bytes) refuse("LDS access in a program that declares no LDS");
        f.lds_dwords = lds_allocation() / 4;
        Val addr = Val::v(in->src[0].enc - 256);
        if (starts(n, "ds_read")) {
            const Operand& d = in->dst[0];
            std::vector<Val> t;
            for (uint32_t e = 0; e < (two ? 2u : 1u); e++)
                for (uint32_t k = 0; k < dw; k++) {
                    t.push_back(tmp());
                    L(Opc::LdsLoad, t.back(), addr).imm = (e ? o1 : o0) + 4 * k;
                }
            for (size_t k = 0; k < t.size(); k++) L(Opc::Copy, Val::v(d.enc - 256 + (uint32_t)k), t[k]);
            return;
        }
        if (starts(n, "ds_write")) {
            for (uint32_t e = 0; e < (two ? 2u : 1u); e++)
                for (uint32_t k = 0; k < dw; k++) {
                    auto& s = L(Opc::LdsStore, Val{}, addr, Val{}, Val::v(in->src[1 + e].enc - 256 + k));
                    s.guard = guard, s.imm = (e ? o1 : o0) + 4 * k;
                }
            return;
        }
        static const struct {
            const char* name;
            Atomic a;
        } ops[] = {{"ds_add_", Atomic::Add}, {"ds_sub_", Atomic::Sub}, {"ds_rsub_", Atomic::RSub}, {"ds_min_u", Atomic::MinU},
                   {"ds_max_u", Atomic::MaxU}, {"ds_min_i", Atomic::MinS}, {"ds_max_i", Atomic::MaxS}, {"ds_and_", Atomic::And},
                   {"ds_or_", Atomic::Or}, {"ds_xor_", Atomic::Xor}, {"ds_wrxchg_rtn", Atomic::Xchg}, {"ds_cmpst_", Atomic::CmpXchg},
                   {"ds_min_rtn_u", Atomic::MinU}, {"ds_max_rtn_u", Atomic::MaxU}, {"ds_min_rtn_i", Atomic::MinS}, {"ds_max_rtn_i", Atomic::MaxS}};
        for (auto& o : ops) {
            if (!starts(n, o.name)) continue;
            if (o.a == Atomic::Sub || o.a == Atomic::RSub) refuse(n);
            bool rtn = has(n, "_rtn");
            Val old = rtn ? tmp() : Val{};
            auto& s = L(Opc::LdsAtomic, old, addr, Val{}, Val::v(in->src[1].enc - 256));
            s.guard = guard, s.imm = o0, s.aux = (uint8_t)o.a;
            if (o.a == Atomic::CmpXchg) {
                // ds_cmpst: data0 is the value compared with, data1 the value stored (LLVM AMDGPU: DS_CMPST)
                s.d = Val::v(in->src[1].enc - 256);
                s.c = Val::v(in->src[2].enc - 256);
            }
            if (rtn) L(Opc::Copy, Val::v(in->dst[0].enc - 256), old);
            return;
        }
        refuse(n);
    }

    // ---- graphics stages ----
    void stage_inputs_after_fetch() {
        // The driver's fetch routine has put each vertex input where the stage data says.
        for (auto& vi : g.vs_in)
            for (uint32_t ch = 0; ch <= vi.last_channel; ch++) {
                auto& s = L(Opc::StageIn, Val::v(vi.vgpr + ch));
                s.imm = vi.row | ch << 8, s.aux = (uint8_t)ir::StageInKind::Plain;
            }
    }
    // Offline pixel stage: what SPI_PS_INPUT_CNTL says about an attribute beyond the parameter it reads.
    // f16: read by the 16-bit interpolation (high: its high half), which FP16_INTERP_MODE (bit 19) is for: the
    // parameter's 32-bit words hold two halves; USE_DEFAULT_ATTR1 (bit 20) would put a constant in the high one.
    void offline_attr_check(const PsInput& input, uint32_t channel, bool f16 = false, bool high = false) {
        if (!g.offline_gfx) return;
        const uint32_t attr = input.attr;
        uint32_t c = attr < 32 ? g.ps_cntl[attr] : 0;
        if (c & 0x20) refuse("pixel input with a constant instead of a parameter (SPI_PS_INPUT_CNTL default value)");
        if (!(input.mask >> channel & 1)) refuse("pixel input reads a component absent from the mesh export");
        if (f16 && high && (c & (1u << 20))) refuse("16-bit interpolation of a high half the pipeline replaces by a constant (USE_DEFAULT_ATTR1)");
        if (!f16 && (c & (1u << 19))) refuse("32-bit interpolation of packed parameters (SPI_PS_INPUT_CNTL FP16_INTERP_MODE)");
        if (c & (0xfu << 13 | 1u << 17)) refuse("cylindrical wrap or point sprite coordinates (SPI_PS_INPUT_CNTL)");
    }
    // The entry register a barycentric copy came from (v_cndmask with a mask known to be empty copies the centroid
    // I/J into other registers: the prim-mask bit 31 selection, README.md 2b).
    std::map<uint32_t, uint32_t> vgpr_alias;
    bool alias_now = false;
    uint32_t bary_of(uint32_t r) const {
        auto it = vgpr_alias.find(r);
        return it == vgpr_alias.end() ? r : it->second;
    }
    // v_interp_p1ll_f16 / v_interp_p2_f16 (VOP3): src0's field holds the attribute (bits 5..0), the channel
    // (7..6) and the high half (8); p1ll: src1 = I, p2: src1 = J, src2 = p1ll's result. The host reads the three
    // vertices' 32-bit words of a flat copy of the row (GetAttributeAtVertex) and interpolates their halves with
    // SV_Barycentrics: P0 + I (P1 - P0) + J (P2 - P0) in f32, rounded to half (README.md, 2b).
    // A new rounding mode (MODE bits 0..3). f32 results round to nearest even on the host, so that part must stay
    // 0; f16 results follow the mode where they are rounded (f16_round); f64 arithmetic is refused unless nearest even.
    void set_round(uint8_t r, bool unknown) {
        if (unknown) refuse("a rounding mode set in part while it differs between paths");
        if (r & 3) refuse(sfmt("rounding mode %#x: f32 results rounded other than to nearest even", r));
        st.round = r;
    }
    // The statement that rounds an f32 value to an f16 result under the current mode: v_cvt_f16_f32, 16-bit
    // arithmetic, v_fma_mix*_f16, v_interp_p2_f16 (not image d16 results or v_cvt_pkrtz, which do not follow it).
    // Exact for conversions; for 16-bit arithmetic computed in f32 the result is the f32 value rounded once more
    // (README.md, 6: double rounding).
    Opc f16_round() {
        if (st.round == 0xff) refuse("an f16 result while the rounding mode differs between paths");
        uint32_t m = st.round >> 2 & 3;
        if (m == 0) return Opc::F32ToF16;
        if (m == 3) return Opc::F32ToF16Rtz;
        refuse(sfmt("f16 results rounded towards %s infinity (rounding mode %#x)", m == 1 ? "plus" : "minus", st.round));
    }
    void interp16() {
        uint32_t w1 = in->raw[1], field = w1 & 0x1ff, attr = field & 0x3f, chan = field >> 6 & 3, hi = field >> 8 & 1;
        uint32_t d = in->dst[0].enc - 256;
        if (g.stage != HwStage::PS || !g.offline_gfx) refuse(std::string(gfx10::name(in->op)) + " outside an offline pixel stage");
        if (in->clamp || in->omod || in->src[1].neg || in->src[1].abs) refuse(std::string(gfx10::name(in->op)) + " with modifiers");
        uint32_t breg = bary_of((w1 >> 9 & 0x1ff) - 256);
        if (in->op == Op::v_interp_p1ll_f16) {
            if (((w1 >> 9) & 0x1ff) < 256 || !bary.count(breg)) refuse("v_interp_p1ll_f16 with a register that does not hold barycentrics at entry");
            half16[d] = {attr, chan, hi, breg};
            return;
        }
        uint32_t c = (w1 >> 18) & 0x1ff;
        auto it = c >= 256 ? half16.find(c - 256) : half16.end();
        if (it == half16.end() || it->second.attr != attr || it->second.chan != chan || it->second.hi != hi || it->second.bary_reg + 1 != breg)
            refuse("v_interp_p2_f16 that does not complete a v_interp_p1ll_f16 of the same attribute");
        ir::StageInKind how = bary[it->second.bary_reg];
        half16.erase(it);
        const PsInput* pi = nullptr;
        for (auto& x : g.ps_in)
            if (x.attr == attr) pi = &x;
        if (!pi) refuse("interpolation of an attribute the stage data does not list");
        offline_attr_check(*pi, chan, true, hi != 0);
        uint32_t row = pi->row;
        if (attr < 32 && pi->row >= 1 && g.flat_dup_row[pi->row - 1]) row = g.flat_dup_row[pi->row - 1];
        auto rk = row_kind.find(row);
        if (rk != row_kind.end() && rk->second != ir::StageInKind::Flat) refuse(sfmt("one pixel input interpolated in two ways (kinds %u and 16-bit)", (uint32_t)rk->second));
        row_kind[row] = ir::StageInKind::Flat;
        f.bary16 |= 1u << (uint32_t)how;
        if (std::popcount(f.bary16) > 2) refuse("16-bit interpolation with more than two kinds of barycentrics (the host has two)");
        Val v = tmp(), h = tmp();
        auto& s = L(Opc::StageIn, v, Val::imm((uint32_t)how));
        s.imm = row | chan << 8 | hi << 10, s.aux = (uint8_t)ir::StageInKind::Half16;
        L(f16_round(), h, v);
        // the result into the low half (op_sel bit 3: the high half); the other half keeps its bits
        bool dhi = in->vop3 && (in->opsel >> 3 & 1);
        Val dd = Val::v(d), keep = tmp(), part = tmp(), out = tmp();
        L(Opc::And, keep, dd, Val::imm(dhi ? 0xffffu : 0xffff0000u)).aux = 0x80;
        if (dhi) L(Opc::Shl, part, h, Val::imm(16));
        else part = h;
        L(Opc::Or, out, keep, part);
        L(Opc::Copy, dd, out);
    }
    void interp() {
        uint32_t d = in->dst[0].enc - 256, ac = (uint32_t)in->imm;
        if (in->op == Op::v_interp_p1_f32) {
            uint32_t ireg = bary_of(in->src[0].enc - 256);
            if (!bary.count(ireg)) refuse("v_interp_p1_f32 with a register that does not hold barycentrics at entry");
            half[d] = {ac, ireg};
            return;
        }
        if (in->op == Op::v_interp_p2_f32) {
            auto it = half.find(d);
            if (it == half.end() || it->second.attr_chan != ac || it->second.bary_reg + 1 != bary_of(in->src[0].enc - 256u))
                refuse("v_interp_p2_f32 that does not complete a v_interp_p1_f32 of the same attribute");
            ir::StageInKind how = bary[it->second.bary_reg];
            half.erase(it);
            const PsInput* pi = nullptr;
            for (auto& x : g.ps_in)
                if (x.attr == ac >> 2) pi = &x;
            if (!pi) refuse("interpolation of an attribute the stage data does not list");
            offline_attr_check(*pi, ac & 3);
            auto rk = row_kind.find(pi->row);
            // centre and centroid of one input: the host declares it at the centre and evaluates the centroid
            // (EvaluateAttributeCentroid); other mixes (perspective and linear, sample) have no host form
            auto family = [](ir::StageInKind k) {
                return k == ir::StageInKind::Center || k == ir::StageInKind::Centroid ? 1 : k == ir::StageInKind::LinearCenter || k == ir::StageInKind::LinearCentroid ? 2 : 0;
            };
            if (rk != row_kind.end() && rk->second != how && !(family(how) && family(how) == family(rk->second)))
                refuse(sfmt("one pixel input interpolated in two ways (kinds %u and %u)", (uint32_t)rk->second, (uint32_t)how));
            row_kind[pi->row] = how;
            auto& s = L(Opc::StageIn, Val::v(d));
            s.imm = pi->row | (ac & 3) << 8, s.aux = (uint8_t)how;
            return;
        }
        if (in->op == Op::v_interp_mov_f32) {
            // flat input: the parameter of vertex 0 (P0 = 2; P10/P20 are differences, not inputs)
            if (((in->src[0].enc - 256) & 3) != 2) refuse("v_interp_mov_f32 of a parameter difference (P10/P20)");
            const PsInput* pi = nullptr;
            for (auto& x : g.ps_in)
                if (x.attr == ac >> 2) pi = &x;
            if (!pi) refuse("interpolation of an attribute the stage data does not list");
            offline_attr_check(*pi, ac & 3);
            uint32_t row = pi->row;
            // a parameter also interpolated: its flat copy (README.md, 2b)
            if (g.offline_gfx && (ac >> 2) < 32 && pi->row >= 1 && g.flat_dup_row[pi->row - 1]) row = g.flat_dup_row[pi->row - 1];
            auto rk = row_kind.find(row);
            if (rk != row_kind.end() && rk->second != ir::StageInKind::Flat) refuse(sfmt("one pixel input interpolated in two ways (kinds %u and flat)", (uint32_t)rk->second));
            row_kind[row] = ir::StageInKind::Flat;
            auto& s = L(Opc::StageIn, Val::v(d));
            s.imm = row | (ac & 3) << 8, s.aux = (uint8_t)ir::StageInKind::Flat;
            return;
        }
        refuse(gfx10::name(in->op));
    }
    // Pixel stage: system values the hardware leaves in vector registers at entry (positions after the
    // barycentrics, SPI_PS_INPUT_ADDR order). Written for every lane, helpers included, as on the GPU.
    void pixel_entry_values() {
        for (auto& [r, what] : ps_sysval) {
            auto& s = L(Opc::StageIn, Val::v(r));
            s.guard = Val{};
            s.aux = (uint8_t)(what < 4 ? ir::StageInKind::Position : what == 4 ? ir::StageInKind::Face : ir::StageInKind::PixelCoord);
            s.imm = what < 4 ? what << 8 : 0;
        }
    }
    // Offline pixel stage: the code exports in the format SPI_SHADER_COL_FORMAT gives the target (the driver compiled
    // it for this pipeline). The host target gets the value the console's colour buffer would receive: 32-bit
    // channels as they are, packed 16-bit channels widened (float16 to float, UNORM16/SNORM16 to their float
    // value, 16-bit integers extended), channels the format does not export 0.
    void offline_color_export(uint32_t t) {
        uint32_t cf = g.col_format >> (4 * t) & 0xf;
        if (cf == 0) return;  // SPI_SHADER_ZERO: the target gets nothing
        // the values first (the statement comes after the conversions that make them)
        Val vals[4];
        Val* slot[4] = {&vals[0], &vals[1], &vals[2], &vals[3]};
        uint32_t en = 0;
        if (cf >= 4 && cf <= 8) {
            if (!in->exp_compr) refuse(sfmt("export to target %u without packing although its format is 16-bit", t));
            for (int k = 0; k < 4; k++) {
                if (!(in->exp_en >> k & 1)) {
                    *slot[k] = Val::imm(0);
                    continue;
                }
                Val r = Val::v(in->src[k / 2].enc - 256), h = tmp(), v = tmp();
                if (k & 1) L(Opc::LShr, h, r, Val::imm(16));
                else L(Opc::And, h, r, Val::imm(0xffff));
                if (cf == 4) {
                    L(Opc::F16ToF32, v, h);
                } else if (cf == 5) {  // unorm16: k / 65535
                    Val fl = tmp();
                    L(Opc::UToF, fl, h);
                    L(Opc::FMul, v, fl, Val::imm(0x37800080u));  // 1 / 65535 (rounded): see below
                } else if (cf == 6) {
                    // The packed channel is signed; use the already exact
                    // normalized integer decoder rather than a rounded
                    // reciprocal (the host RTV may itself be UNORM).
                    Val sh = tmp(), si = tmp();
                    L(Opc::Shl, sh, h, Val::imm(16));
                    L(Opc::AShr, si, sh, Val::imm(16));
                    auto& norm = L(Opc::NormToF, v, si);
                    norm.imm = 1, norm.aux = 16;
                } else if (cf == 7) {
                    L(Opc::Copy, v, h);
                } else {
                    Val sh = tmp();
                    L(Opc::Shl, sh, h, Val::imm(16));
                    L(Opc::AShr, v, sh, Val::imm(16));
                }
                *slot[k] = v;
                en |= 1u << k;
            }
        } else {
            if (in->exp_compr) refuse(sfmt("packed export to target %u whose format is 32-bit", t));
            // 1 32_R, 2 32_GR, 3 32_AR, 9 32_ABGR: which channels the colour buffer takes
            uint32_t take = cf == 1 ? 1 : cf == 2 ? 3 : cf == 3 ? 9 : cf == 9 ? 15 : 0;
            if (!take) refuse(sfmt("colour export format %u", cf));
            for (int k = 0; k < 4; k++) {
                bool on = (in->exp_en >> k & 1) && (take >> k & 1);
                *slot[k] = on ? Val::v(in->src[k].enc - 256) : Val::imm(0);
                if (on) en |= 1u << k;
            }
        }
        auto& s = L(Opc::StageOut, Val{});
        s.guard = guard;
        s.imm = ir::kOutTarget + t;
        s.c = vals[0], s.d = vals[1], s.e = vals[2], s.f = vals[3];
        s.aux = (uint8_t)en;
    }

    void export_() {
        uint32_t t = in->exp_target;
        if (in->exp_compr && !(g.offline_gfx && g.stage == HwStage::PS && t < 8)) refuse("compressed export (16-bit channels)");
        if (g.offline_gfx && g.stage == HwStage::PS && t < 8) {
            if (in->exp_vm && f.kills) S(Opc::Live, Val{}, exec());
            return offline_color_export(t);
        }
        if (g.offline_gfx && g.stage == HwStage::PS && t == 8 && g.z_format != 1) refuse(sfmt("depth export format %u (stencil, sample mask or alpha)", g.z_format));
        if ((g.offline_gfx || g.vs_out_cntl) && (g.stage == HwStage::VS || g.stage == HwStage::MS) && t >= 13 && t <= 15) {
            // pos1..3: the misc vector (point size, layer, viewport: VS_OUT_MISC_VEC_ENA, bit 21) and then the clip/cull
            // distance vectors (VS_OUT_CCDIST0/1_VEC_ENA, bits 22/23); distance i is a clip distance if CLIP_DIST_ENA_i,
            // else a cull distance if CULL_DIST_ENA_i (title: 0x0303 two clip distances, 0x0f00 four cull distances)
            uint32_t c = g.vs_out_cntl, k = t - 13;
            bool misc = c >> 21 & 1;
            if (misc && k == 0) refuse("vertex export of the misc vector (point size, render target or viewport index)");
            uint32_t vec = k - (misc ? 1 : 0);
            if (vec > 1 || !(c >> (22 + vec) & 1)) refuse(sfmt("vertex export pos%u that PA_CL_VS_OUT_CNTL does not enable", k + 1));
            if (in->exp_compr) refuse("packed clip/cull distance export");
            auto& s = L(Opc::StageOut, Val{});
            s.guard = guard;
            Val* slot[4] = {&s.c, &s.d, &s.e, &s.f};
            uint32_t en = 0;
            for (int q = 0; q < 4; q++) {
                uint32_t i = vec * 4 + q;
                bool on = (in->exp_en >> q & 1) && ((c >> i & 1) || (c >> (8 + i) & 1));
                *slot[q] = on ? Val::v(in->src[q].enc - 256) : Val::imm(0);
                if (on) en |= 1u << q;
            }
            s.imm = ir::kOutClip + vec, s.aux = (uint8_t)en;
            return;
        }
        uint32_t target;
        if (g.stage == HwStage::MS) {
            if (t == 12) target = ir::kOutPosition;
            else if (t == 20) target = ir::kOutPrim;
            else if (t >= 32) {
                if (t - 32 >= g.vs_params) return;  // a parameter no pixel input reads
                target = t - 32 + 1;
            } else refuse(sfmt("mesh export to target %u", t));
            if (t == 20 && in->exp_en != 1) refuse("primitive export with more than the index word");
        } else if (g.stage == HwStage::VS) {
            if (t == 12) {
                target = ir::kOutPosition;
            } else if (t >= 32) {
                const VsOutput* vo = nullptr;
                for (auto& x : g.vs_out)
                    if (x.param == t - 32) vo = &x;
                if (!vo) return;  // a parameter no pixel input reads (the hardware wants at least one): nothing on the host
                // a row of clip/cull distances only (the pixel stage could read them as inputs): no host row
                if (c_osg) {
                    bool only_cd = false, other = false;
                    for (auto& el : *c_osg)
                        if (el.reg == vo->row) (el.sysval == 2 || el.sysval == 3 ? only_cd : other) = true;
                    if (only_cd && !other) return;
                }
                target = vo->row;
                if (g.offline_gfx && t - 32 < 32 && g.flat_dup_row[t - 32] && !in->exp_compr) {
                    // its flat copy for the pixel stage (README.md, 2b)
                    auto& s2 = L(Opc::StageOut, Val{});
                    s2.guard = guard;
                    Val* sl[4] = {&s2.c, &s2.d, &s2.e, &s2.f};
                    for (int k = 0; k < 4; k++) *sl[k] = (in->exp_en >> k & 1) ? Val::v(in->src[k].enc - 256) : Val::imm(0);
                    s2.imm = g.flat_dup_row[t - 32], s2.aux = in->exp_en;
                }
            } else {
                refuse(sfmt("vertex export to target %u", t));
            }
        } else if (g.stage == HwStage::PS) {
            if (in->exp_vm && f.kills) {
                // the valid mask: a pixel whose EXEC bit is clear at this export dies (DB_SHADER_CONTROL kill_enable)
                S(Opc::Live, Val{}, exec());
            }
            if (t == 9) return;  // null export: no colour
            if (t == 8) {
                // mrtz: depth in the first channel; stencil, sample mask and alpha are not modelled yet
                if (in->exp_en != 1) refuse(sfmt("depth export with channels %#x (stencil, mask or alpha)", in->exp_en));
                auto& s = L(Opc::StageOut, Val{});
                s.guard = guard;
                s.c = Val::v(in->src[0].enc - 256), s.d = s.e = s.f = Val::imm(0);
                s.imm = ir::kOutDepth, s.aux = 1;
                return;
            }
            if (t > 7) refuse(sfmt("pixel export to target %u", t));
            target = ir::kOutTarget + t;
        } else {
            refuse("export in this stage");
        }
        auto& s = L(Opc::StageOut, Val{});
        s.guard = guard;
        Val* slot[4] = {&s.c, &s.d, &s.e, &s.f};
        for (int k = 0; k < 4; k++) *slot[k] = (in->exp_en >> k & 1) ? Val::v(in->src[k].enc - 256) : Val::imm(0);
        s.imm = target, s.aux = in->exp_en;
    }

    // v_add_co_u32 / v_sub_co_u32 / v_subrev_co_u32 (carry out) and v_add_co_ci_u32 / v_sub_co_ci_u32 /
    // v_subrev_co_ci_u32 (carry in and out): the carry is a lane mask, this lane's bit in the lane model.
    bool carry_op() {
        bool add = in->op == Op::v_add_co_u32 || in->op == Op::v_addc_co_u32;
        bool sub = in->op == Op::v_sub_co_u32 || in->op == Op::v_subb_co_u32;
        bool subrev = in->op == Op::v_subrev_co_u32 || in->op == Op::v_subbrev_co_u32;
        if (!add && !sub && !subrev) return false;
        bool cin = in->op == Op::v_addc_co_u32 || in->op == Op::v_subb_co_u32 || in->op == Op::v_subbrev_co_u32;
        if (in->ndst != 2 || !in->dst[0].is_vgpr()) refuse(gfx10::name(in->op));
        prepare_dpp();
        Val a = vsrc(0), b = vsrc(1);
        if (subrev) std::swap(a, b);
        Val c = cin ? mask_bit(in->src[2]) : Val::bimm(false);
        Val t = tmp(), r = tmp(), c1 = btmp(), c2 = btmp(), co = btmp();
        if (add) {
            L(Opc::Add, t, a, b);
            L(Opc::CmpLtU, c1, t, a);  // carry of a + b
            Val ci = tmp();
            L(Opc::Select, ci, Val::imm(1), Val::imm(0), c);
            L(Opc::Add, r, t, ci);
            L(Opc::CmpLtU, c2, r, t);  // carry of + carry-in
        } else {
            L(Opc::Sub, t, a, b);
            L(Opc::CmpGtU, c1, b, a);  // borrow of a - b
            Val ci = tmp();
            L(Opc::Select, ci, Val::imm(1), Val::imm(0), c);
            L(Opc::Sub, r, t, ci);
            L(Opc::CmpGtU, c2, ci, t);  // borrow of - borrow-in
        }
        L(Opc::BOr, co, c1, c2);
        L(Opc::Copy, def32(in->dst[0]), r);
        // the carry mask: inactive lanes get 0, like a compare
        Val m = def_mask_bit(in->dst[1]);
        if (!wave) {
            S(Opc::BAnd, m, exec(), co);
        } else {
            // wave model: every lane writes its own bit of the carry mask (active: the carry, inactive: 0), so a
            // carry-in in the same registers is read by each lane before it writes only its own bit
            Val e = btmp();
            auto& s1 = L(Opc::BAnd, e, exec(), co);
            s1.guard = Val{};
            auto& s2 = L(Opc::BCopy, m, e);
            s2.guard = Val{};
        }
        return true;
    }

    // Scalar arithmetic on the words of a loaded descriptor (the ACO cooker turns structured-buffer descriptors into
    // raw ones: stride cleared, size multiplied by it, then byte offsets). The descriptor still names the same
    // resource and every access addresses it from its base in bytes, which is how the translation reads it, so
    // the edit has no host statement: the words stay that descriptor, values taken from them only go back in.
    bool descriptor_edit() {
        if (in->fmt != gfx10::Fmt::SOP1 && in->fmt != gfx10::Fmt::SOP2 && in->fmt != gfx10::Fmt::SOPK) return false;
        if (in->op == Op::s_mov_b32 || in->op == Op::s_mov_b64) return false;  // moves keep their views already
        int res = -1;
        bool two = false;
        for (int k = 0; k < in->nsrc; k++) {
            const Operand& o = in->src[k];
            if (o.is_const()) continue;
            // a constant the code put into a register (the ACO cooker builds its masks with s_brev_b32)
            if (o.enc <= 105 && o.width == 1 && st.s[o.enc].v == View::Data && st.s[o.enc].known) continue;
            if (o.enc > 105 && !(desc_in_vcc(o.enc) && (o.width == 1 || desc_in_vcc(o.enc + 1)))) return false;
            for (uint32_t w = 0; w < o.width; w++) {
                const RegView& v = st.s[o.enc + w];
                if (v.v != View::Desc && v.v != View::DescBits) return false;
                if (res >= 0 && v.res != res) two = true;
                res = v.res;
            }
        }
        if (two) {
            // words of two descriptors combined: a number (no descriptor word), lowered as data where every bit read is
            // exact in the synthetic descriptors (two buffer sizes added: tests/bufdims)
            for (int k = 0; k < in->nsrc; k++)
                if (src_fmask(in->src[k]) != 0xffffffffu) refuse("descriptor words of two resources combined");
            return false;
        }
        if (res < 0 || in->ndst != 1 || in->dst[0].enc > reg::vcc_hi) return false;
        // which bits of the result are exact in the host's synthetic descriptor (desc_fmask)
        uint32_t fm = in->dst[0].width == 1 ? result_fmask() : 0;
        // the host value too, where the instruction is one the lowering knows (else the result has no value: 0 exact bits)
        bool keeps[2] = {};
        for (uint32_t w = 0; w < in->dst[0].width && w < 2; w++) {
            const RegView& d = st.s[in->dst[0].enc + w];
            // the first word stays the descriptor's (its identity for the instruction that uses it); an edited
            // later word holds the computed value (DescBits), which the use accepts as a word of the same descriptor
            // (only an edit in place: a word 0 the compiler reuses for a value computed from other words is that value)
            bool in_place = false;
            for (int k = 0; k < in->nsrc; k++)
                in_place = in_place || (!in->src[k].is_const() && in->src[k].enc <= in->dst[0].enc + w && in->dst[0].enc + w < in->src[k].enc + in->src[k].width);
            keeps[w] = d.v == View::Desc && d.res == res && d.word == 0 && in_place;
        }
        RegView before[2] = {st.s[in->dst[0].enc], in->dst[0].width > 1 ? st.s[in->dst[0].enc + 1] : RegView{}};
        size_t mark = cur->stmts.size(), nstat = f.statements;
        bool scc_known = st.scc_known;
        int8_t scc_val = st.scc_val;
        bool lowered = false;
        if (in->dst[0].width == 1) {
            fields_mode = true;
            try {
                lower_op();
                lowered = true;
            } catch (const Refuse& e) {
                if (getenv("XS_DESC")) fprintf(stderr, "descriptor_edit +%#x: no value: %s\n", in->offset, e.what.c_str());
            }
            fields_mode = false;
        }
        if (!lowered) {
            cur->stmts.resize(mark), f.statements = nstat;
            st.scc_known = scc_known, st.scc_val = scc_val;
            fm = 0;
            // Only instructions that actually write SCC in RDNA2 (defs contains 'c') invalidate/update SCC when
            // unlowered: non-SCC descriptor edits (e.g. ACO's s_mul_i32 multiplying buffer size by stride) leave SCC
            // untouched. Run before updating dst views so any known-constant operand aliased with dst is still visible.
            if (strchr(gfx10::info(in->op).defs, 'c')) scc_unknown_op();
        } else if (fm != 0xffffffffu && strchr(gfx10::info(in->op).defs, 'c')) {
            // Lowered, but the result is not exact everywhere: the SCC the lowering computed (result != 0, carry) depends
            // on bits the synthetic descriptor does not have (translator 23: buffer words have host values now, so edits
            // are lowered more often). Treat the edit as opaque for SCC: exact only where a known operand fixes it
            // (scc_unknown_op, translator 23 of gshader1), else unknown. Before the dst views change (aliasing).
            scc_unknown_op();
        }
        for (uint32_t w = 0; w < in->dst[0].width; w++) {
            RegView& d = st.s[in->dst[0].enc + w];
            if (w < 2 && keeps[w]) d = before[w];
            else d = RegView{View::DescBits, (int16_t)res}, d.fmask = fm;
        }
        static const bool dbg = getenv("XS_DESC") != nullptr;
        if (dbg) fprintf(stderr, "descriptor_edit +%#x %s: exact %#010x%s\n", in->offset, gfx10::name(in->op), fm, lowered ? "" : " (no value)");
        return true;
    }

    const Inst* descriptor_swap_middle = nullptr;
    const Inst* descriptor_swap_end = nullptr;

    // The compiler's register exchange without a free register (ACO's parallel copies: a ^= b; b ^= a; a ^= b) on
    // descriptor words, table pointers or program addresses: an exchange of two registers (s_xor_b32) or two register
    // pairs (s_xor_b64), bit-exact whatever the values (x ^ y ^ y = x). The views change places and the registers that
    // have host values exchange them; nothing is computed from the opaque words. Translator 55 adds the pair form,
    // VCC as one side, pointers and program addresses, and instructions between the three XORs that neither read nor
    // write either side nor read SCC (the scheduler moves vector arithmetic in between).
    static bool ranges_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn) { return a < b + bn && b < a + an; }
    bool swap_view_ok(uint32_t r, bool lane_mask) const {
        const RegView& v = st.s[r];
        if (v.umask || partial_reg(st, r) || st.vacant_zero.get(r)) return false;
        switch (v.v) {
            case View::Data: case View::Desc: case View::DescBits: case View::Ptr: case View::HeapAddress:
            case View::PcLow: case View::PcHigh: return true;
            case View::MaskLo: return lane_mask;
            default: return false;
        }
    }
    bool swap_has_value(uint32_t r) const {
        const RegView& v = st.s[r];
        return v.v == View::Data || (v.v == View::DescBits && v.fmask != 0);
    }
    // An instruction between the XORs that can neither observe nor change either side or SCC. The decoder names VCC
    // explicitly where VOP2 carries and selects read it and VOPC results write it (gfx10.cpp); SCC reads are in the
    // opcode table's operand kinds ('c'). Branches and anything that addresses registers indirectly end the search.
    bool swap_untouched(const Inst& op, uint32_t a, uint32_t b, uint32_t w) const {
        if (op.fmt == gfx10::Fmt::SOPP)
            return op.op == Op::s_nop || op.op == Op::s_waitcnt || op.op == Op::s_waitcnt_lgkmcnt || op.op == Op::s_waitcnt_vmcnt ||
                   op.op == Op::s_waitcnt_depctr || op.op == Op::s_clause || op.op == Op::s_inst_prefetch;
        if (op.op == Op::v_nop) return true;
        if (op.op == Op::unknown || op.op == Op::data_word || op.op == Op::s_setpc_b64 || op.op == Op::s_swappc_b64 ||
            op.op == Op::s_getpc_b64 || op.op == Op::s_setreg_b32 || op.op == Op::s_setreg_imm32_b32 ||
            op.op == Op::s_movrels_b32 || op.op == Op::s_movrels_b64 || op.op == Op::s_movreld_b32 ||
            op.op == Op::s_movreld_b64 || op.op == Op::s_movrelsd_2_b32 || op.op == Op::v_movrels_b32 ||
            op.op == Op::v_movreld_b32 || op.op == Op::v_movrelsd_b32 || op.op == Op::v_movrelsd_2_b32)
            return false;
        if (strchr(gfx10::info(op.op).uses, 'c')) return false;
        auto hits = [&](const Operand& o) {
            if (o.enc == reg::none || o.is_const()) return false;
            if (o.enc == reg::scc || o.enc == reg::vccz || o.enc == reg::execz) return true;
            if (o.enc > reg::vcc_hi) return false;
            const uint32_t n = std::max<uint32_t>(o.width, 1);
            return ranges_overlap(o.enc, n, a, w) || ranges_overlap(o.enc, n, b, w);
        };
        for (int k = 0; k < op.ndst; k++)
            if (hits(op.dst[k])) return false;
        for (int k = 0; k < op.nsrc; k++)
            if (hits(op.src[k])) return false;
        for (int k = 0; k < op.naddr; k++)
            if (hits(op.addr[k])) return false;
        return !hits(op.rsrc) && !hits(op.samp) && !hits(op.soffset);
    }

    bool descriptor_xor_swap() {
        if (in == descriptor_swap_middle) return true;
        const uint32_t w = in->op == Op::s_xor_b64 ? 2 : 1;
        if (in == descriptor_swap_end) {
            descriptor_swap_middle = descriptor_swap_end = nullptr;
            const unsigned a = in->dst[0].enc;
            const unsigned b = in->src[in->src[0].enc == a ? 1 : 0].enc;
            // host values first (before the views change places), then the views
            Val saved[2];
            Val saved_mask;
            if (!wave && W == 32 && w == 1 && st.s[a].v == View::MaskLo) {
                saved_mask = btmp();
                S(Opc::BCopy, saved_mask, Val::m(a));
            }
            for (uint32_t i = 0; i < w; i++)
                if (swap_has_value(a + i)) {
                    saved[i] = tmp();
                    S(Opc::Copy, saved[i], Val::s(a + i));
                }
            for (uint32_t i = 0; i < w; i++)
                if (swap_has_value(b + i)) S(Opc::Copy, Val::s(a + i), Val::s(b + i));
            for (uint32_t i = 0; i < w; i++)
                if (!saved[i].none()) S(Opc::Copy, Val::s(b + i), saved[i]);
            if (!wave && W == 32 && w == 1 && st.s[b].v == View::MaskLo)
                S(Opc::BCopy, Val::m(a), Val::m(b));
            if (!saved_mask.none()) S(Opc::BCopy, Val::m(b), saved_mask);
            for (uint32_t i = 0; i < w; i++) std::swap(st.s[a + i], st.s[b + i]);
            // A mask's individual bit is exact in this model, but its
            // wave-wide nonzero SCC need not be. Refuse an observer of it
            // rather than substitute the local lane's bit.
            if (!wave && W == 32 && w == 1 && st.s[a].v == View::MaskLo) {
                st.scc_known = false;
                st.scc_val = -1;
                return true;
            }
            // The last XOR leaves the original b in a and sets SCC = (a != 0): the only observable SCC write. Exact
            // where every bit of a is (data or a fully exact synthetic word); otherwise SCC is unknown from here on.
            bool exact = true;
            for (uint32_t i = 0; i < w; i++) exact = exact && swap_has_value(a + i) && desc_fmask(st.s[a + i]) == 0xffffffffu;
            if (exact) {
                for (uint32_t i = 0; i < w; i++)
                    if (st.s[a + i].v == View::DescBits && st.s[a + i].res >= 0) desc_as_data.insert(st.s[a + i].res);
                if (w == 1) {
                    scc_from_nonzero(Val::s(a));
                } else {
                    Val t = tmp();
                    S(Opc::Or, t, Val::s(a), Val::s(a + 1));
                    scc_from_nonzero(t);
                }
                st.scc_val = -1;
            } else {
                st.scc_known = false;
                st.scc_val = -1;
            }
            return true;
        }
        const unsigned a = in->dst[0].enc;
        if (in->nsrc != 2 || a > reg::vcc_hi || (in->src[0].enc != a && in->src[1].enc != a)) return false;
        const unsigned b = in->src[in->src[0].enc == a ? 1 : 0].enc;
        if (b > reg::vcc_hi || a + w - 1 > reg::vcc_hi || b + w - 1 > reg::vcc_hi || ranges_overlap(a, w, b, w)) return false;
        bool needs_view_swap = false;
        const bool lane_mask = !wave && W == 32 && w == 1 && g.stage == HwStage::CS && a <= 105 && b <= 105 &&
            (st.s[a].v == View::MaskLo) != (st.s[b].v == View::MaskLo);
        for (uint32_t i = 0; i < w; i++) {
            if (!swap_view_ok(a + i, lane_mask) || !swap_view_ok(b + i, lane_mask)) return false;
            // A numeric copy of a root dword may be the base of an offline
            // heap. The three XORs exchange its bits exactly, but ordinary
            // arithmetic drops that provenance. The same already-proven
            // exchange keeps the original view, including the root origin.
            needs_view_swap = needs_view_swap || st.s[a + i].v != View::Data || st.s[b + i].v != View::Data ||
                st.s[a + i].idx == -2 || st.s[b + i].idx == -2;
        }
        if (!needs_view_swap) return false;   // ordinary numbers: no view identity to preserve

        // The other two XORs, in this basic block, with only untouched instructions between them.
        auto next_xor = [&](size_t start, unsigned dst) -> size_t {
            for (size_t k = start; k < insts.size() && k < start + 32; k++) {
                const Inst& op = insts[k];
                if (leaders.count(op.offset)) break;
                if (op.op == in->op && op.dst[0].enc == dst && op.nsrc == 2 &&
                    ((op.src[0].enc == a && op.src[1].enc == b) || (op.src[0].enc == b && op.src[1].enc == a)))
                    return k;
                if (!swap_untouched(op, a, b, w)) break;
            }
            return insts.size();
        };
        size_t middle = next_xor(in_index + 1, b);
        if (middle == insts.size()) return false;
        size_t end = next_xor(middle + 1, a);
        if (end == insts.size()) return false;
        descriptor_swap_middle = &insts[middle];
        descriptor_swap_end = &insts[end];
        return true;
    }
    // The exact bits of the result of a scalar instruction on descriptor words and constants (descriptor_edit)
    uint32_t src_fmask(const Operand& o) const {
        if (o.is_const() || (o.enc > 105 && !desc_in_vcc(o.enc))) return 0xffffffffu;
        return desc_fmask(st.s[o.enc]);
    }
    uint32_t result_fmask() const {
        uint32_t a = in->nsrc > 0 ? src_fmask(in->src[0]) : ~0u, b = in->nsrc > 1 ? src_fmask(in->src[1]) : ~0u, k = 0;
        bool full = a == ~0u && b == ~0u;
        switch (in->op) {
            case Op::s_and_b32:
                if (known_value(in->src[1], k)) return a | ~k;
                if (known_value(in->src[0], k)) return b | ~k;
                return a & b;
            case Op::s_or_b32:
                if (known_value(in->src[1], k)) return a | k;
                if (known_value(in->src[0], k)) return b | k;
                return a & b;
            case Op::s_lshr_b32:
                if (known_value(in->src[1], k)) { k &= 31; return (a >> k) | ~(0xffffffffu >> k); }
                return full ? ~0u : 0;
            case Op::s_lshl_b32:
                if (known_value(in->src[1], k)) { k &= 31; return (a << k) | ((1u << k) - 1u); }
                return full ? ~0u : 0;
            case Op::s_bfe_u32:
                if (known_value(in->src[1], k)) {
                    uint32_t off = k & 31, wd = (k >> 16) & 0x7f;
                    if (wd == 0) return ~0u;
                    uint32_t m = wd >= 32 ? ~0u : (1u << wd) - 1u;
                    return ((a >> off) & m) | ~m;
                }
                return full ? ~0u : 0;
            default: return full ? ~0u : 0;  // arithmetic: exact only from exact operands
        }
    }

    // Synthetic descriptor words (desc_value) exist for shader-resource views of 1D and 2D textures (README.md, 2c);
    // and every statement on a heap resource must name its index (lower_inst)
    // ---- scalar registers spilled into lanes of a vector register ----
    // LLVM spills scalar registers it runs out of into lanes of a vector register it reserves for that:
    // `v_writelane_b32 v63, s80, 0` ... `v_readlane_b32 s80, v63, 0`. Both ignore EXEC and the lane is a constant, so
    // each (register, lane) is a wave-uniform value: a scalar register of its own
    // (State index kSlot0 + slot), with the view of what was parked there (data, lane mask, descriptor word, pointer).
    // The moves are then scalar moves, exact in the lane model for the same reason scalar registers are (README.md,
    // 5.1), and in the wave model by construction. Proven by tests/lanespill and tests/gfx/lanespill. Wave64 lane masks and uniform masks are two dwords: their halves move as a mask only
    // as a pair of consecutive instructions (lanes L, L + 1 from / into registers r, r + 1, the compiler's form); a
    // half moved alone is no mask afterwards. The register may hold ordinary values at other times (the allocator reuses
    // it when no slot is live): spill_vector_access refuses an ordinary read while slots were written since the last
    // ordinary write, and an ordinary write ends the slots.
    std::vector<int16_t> spill_base;  // per vector register: the slot of its lane 0, -1 when it is no spill register, -2 no room
    std::array<size_t,8> spill_pair_hi{}; // scheduled second moves within an eight-instruction gap
    unsigned spill_pending=0;
    int nregs = kSlot0;
    std::vector<int> spill_top;       // per vector register: the highest lane a spill moves
    bool spill_any = false;
    static bool dirty(const State& x, uint32_t v) { return x.spill_dirty[v >> 6] >> (v & 63) & 1; }
    // After an instruction's statements: a spill register read as a vector value while its lanes hold spilled scalar
    // registers is refused (lane L would read the slot on the console, the host thread its ordinary value); an ordinary
    // write ends its slots (their lanes now hold that value or, outside EXEC, the old one: either way unknown, so a
    // later v_readlane of them reads "different things", refused where it is used).
    void spill_vector_access(const ir::Block* b, size_t from) {
        for (size_t k = from; k < b->stmts.size(); k++) {
            const ir::Stmt& x = b->stmts[k];
            auto rd = [&](const Val& v) {
                if (v.k == VK::V && v.n < 256 && spill_base[v.n] >= 0 && dirty(st, v.n))
                    cross_lane(sfmt("v%u read as a vector value while its lanes hold spilled scalar registers", v.n));
            };
            for (const Val* v : {&x.a, &x.b, &x.c, &x.d, &x.e, &x.f, &x.guard, &x.ri, &x.si}) rd(*v);
            for (auto& v : x.x) rd(v);
            if (x.dst.k == VK::V && x.dst.n < 256 && spill_base[x.dst.n] >= 0) {
                uint32_t n = x.dst.n;
                for (int l = 0; l <= spill_top[n]; l++) {
                    const int slot = kSlot0 + spill_base[n] + l;
                    st.s[slot] = {View::Conflict, -1};
                    st.vacant_zero.set(slot, 0);
                }
                st.spill_dirty[n >> 6] &= ~(1ull << (n & 63));
            }
        }
    }               // State registers in use: the machine's and the slots
    std::set<uint32_t> leaders;       // code offsets that start a block
    static bool lane_const(const Operand& o, uint32_t W, uint32_t& lane) {
        if (!o.is_const()) return false;
        lane = o.const_bits() & (W - 1);
        return true;
    }
    // Cheap prerequisite for the expensive final retry: at least
    // one nonadjacent native low/high move must exist in the program.
    bool has_spill_gap_shape() const {
        if(W!=64||wave)return false;
        for(size_t k=0;k<insts.size();++k){
            const Inst& i=insts[k];
            bool wl=i.op==Op::v_writelane_b32;
            if(!wl&&i.op!=Op::v_readlane_b32)continue;
            const Operand& v=wl?i.dst[0]:i.src[0];
            const Operand& r=wl?i.src[0]:i.dst[0];
            uint32_t lane;
            if(!v.is_vgpr()||!lane_const(i.src[1],W,lane)||lane+1>=W||
                !(r.enc<=104||r.enc==reg::vcc_lo))continue;
            for(size_t j=k+1;j<insts.size()&&j<=k+8;++j){
                const Inst& q=insts[j];
                if(q.is_branch()||leaders.count(q.offset))break;
                if(q.op!=i.op)continue;
                const Operand& v2=wl?q.dst[0]:q.src[0];
                const Operand& r2=wl?q.src[0]:q.dst[0];
                uint32_t lane2;
                if(v2.enc==v.enc&&r2.enc==r.enc+1&&lane_const(q.src[1],W,lane2)&&lane2==lane+1){
                    if(j>k+1)return true;
                    break;
                }
            }
        }
        return false;
    }
    // Only a native constant low/high WRITELANE pair with actual
    // ordinary scalar OR in its bounded gap can trigger this retry.
    bool has_logic_spill_gap_shape()const{
        if(wave||W!=64||g.stage!=HwStage::PS)return false;
        for(size_t k=0;k<insts.size();++k){
            const Inst& a=insts[k];uint32_t lane;
            if(a.op!=Op::v_writelane_b32||a.src[0].enc>104||!a.dst[0].is_vgpr()||
                !lane_const(a.src[1],W,lane)||lane+1>=W)continue;
            bool logic=false;
            for(size_t j=k+1;j<insts.size()&&j<=k+8;++j){
                const Inst& b=insts[j];if(b.is_branch()||leaders.count(b.offset))break;
                logic|=b.op==Op::s_or_b64;
                if(b.op==Op::v_writelane_b32){
                    uint32_t other;
                    if(logic&&b.dst[0].enc==a.dst[0].enc&&b.src[0].enc==a.src[0].enc+1&&
                        lane_const(b.src[1],W,other)&&other==lane+1)return true;
                    break;
                }
            }
        }
        return false;
    }
    // Cheap shape filter for the late PS retry; the real proof in
    // spill_move still checks every instruction and both exact views.
    bool has_extra_read_spill_gap_shape(bool reverse=false) const {
        if(wave||W!=64||g.stage!=HwStage::PS)return false;
        for(size_t k=0;k<insts.size();++k){
            const Inst& a=insts[k];uint32_t lane;
            if(a.op!=Op::v_readlane_b32||a.dst[0].enc>(reverse?105:104)||!a.src[0].is_vgpr()||
               !lane_const(a.src[1],W,lane)||(reverse?(!lane||!a.dst[0].enc):lane+1>=W))continue;
            bool extra=false;
            for(size_t j=k+1;j<insts.size()&&j<=k+8;++j){
                const Inst& b=insts[j];if(b.is_branch()||leaders.count(b.offset))break;
                if(b.op==Op::s_mov_b64&&b.dst[0].enc==reg::exec_lo&&b.src[0].enc<=104)extra=true;
                if(b.op!=Op::v_readlane_b32)continue;
                uint32_t other;
                if(b.src[0].enc==a.src[0].enc&&int(b.dst[0].enc)==int(a.dst[0].enc)+(reverse?-1:1)&&
                   lane_const(b.src[1],W,other)&&int(other)==int(lane)+(reverse?-1:1)){
                    if(reverse||extra)return true;break;
                }
                extra=true; // candidate independent READLANE; checked at lowering
            }
        }
        return false;
    }
    void find_spill_registers() {
        spill_base.assign(256, -1);
        // A candidate has a v_writelane with a constant lane. Wave model: only registers used for nothing but those moves
        // (the machine's own lane arrays are exact there; a register with ordinary uses keeps that lowering). Lane model:
        // also registers the allocator reuses for ordinary values (spill_vector_access).
        spill_top.assign(256, -1);
        std::vector<bool> written(256, false), other(256, false);
        auto mark = [&](const Operand& o, uint32_t extra) {
            if (!o.is_vgpr()) return;
            for (uint32_t w = 0; w < std::max<uint32_t>(o.width, 1) + extra && o.enc - 256u + w < 256; w++) other[o.enc - 256u + w] = true;
        };
        for (auto& i : insts) {
            uint32_t lane = 0;
            bool wl = i.op == Op::v_writelane_b32 && i.dst[0].is_vgpr() && lane_const(i.src[1], W, lane) && !i.src[0].is_vgpr();
            bool rl = i.op == Op::v_readlane_b32 && i.src[0].is_vgpr() && lane_const(i.src[1], W, lane) && !i.dst[0].is_vgpr();
            if (wl || rl) {
                uint32_t r = (wl ? i.dst[0].enc : i.src[0].enc) - 256u;
                spill_top[r] = std::max(spill_top[r], (int)lane);
                if (wl) written[r] = true;
                continue;
            }
            bool memx = (i.fmt == gfx10::Fmt::MIMG || i.fmt == gfx10::Fmt::MUBUF || i.fmt == gfx10::Fmt::MTBUF) && (i.tfe || i.lwe);
            for (int q = 0; q < i.ndst; q++) mark(i.dst[q], memx ? 1 : 0);
            for (int q = 0; q < i.nsrc; q++) mark(i.src[q], 0);
            for (int q = 0; q < i.naddr; q++) mark(i.addr[q], 0);
        }
        for (int r = 0; r < 256; r++)
            if (!written[r] || (wave && other[r])) spill_top[r] = -1;
        int next = 0;
        for (int r = 0; r < 256; r++)
            if (spill_top[r] >= 0) {
                if (next + spill_top[r] + 1 > kSlots) spill_base[r] = -2;
                else spill_base[r] = (int16_t)next, next += spill_top[r] + 1, spill_any = true;
            }
        nregs = kSlot0 + next;
    }
    // the State index of a scalar register a spill moves (s0..s105, VCC), -1 for anything else
    static int spill_reg(const Operand& o) { return o.enc <= 105 || o.enc == reg::vcc_lo || o.enc == reg::vcc_hi ? (int)o.enc : -1; }
    bool wave32_mask_pair_move(const State& s) const {
        if (W != 32 || wave || in->op != Op::s_mov_b64) return false;
        const auto pair = [](const Operand& o) { return o.enc <= 104 || o.enc == reg::vcc_lo; };
        const auto tracked = [](View v) { return v == View::MaskLo || v == View::Data; };
        const Operand &d = in->dst[0], &a = in->src[0];
        if (!pair(d) || !pair(a)) return false;
        const RegView &lo = s.s[a.enc], &hi = s.s[a.enc + 1];
        return tracked(lo.v) && tracked(hi.v) &&
               (lo.v == View::MaskLo || hi.v == View::MaskLo || lo.umask);
    }
    // A fully defined numeric W64 pair may have only a partial cached
    // lane-bit projection. Its adjacent spill can snapshot the native
    // dwords only; discard the stale projection, never upgrade a
    // possibly nonuniform number into a uniform mask. Slots carry no windows.
    bool numeric_spill_dwords() const {
        if(!interleaved_spill||wave||W!=64||in->op!=Op::v_writelane_b32||
            in_index+1>=insts.size()||in->src[0].enc>104)return false;
        unsigned r=in->src[0].enc;
        if(!umask_in(st,r)||!partial_reg(st,kLb+r)||partial_reg(st,r)||partial_reg(st,r+1)||
            st.s[r].dc||st.s[r+1].dc||st.s[r].v!=View::Data||st.s[r+1].v!=View::Data)return false;
        const Operand& v=in->dst[0];uint32_t lane,other;
        if(!v.is_vgpr()||spill_base.empty()||spill_base[v.enc-256]<0||
            !lane_const(in->src[1],W,lane)||lane+1>=W)return false;
        const Inst& hi=insts[in_index+1];
        return hi.op==in->op&&!leaders.count(hi.offset)&&hi.dst[0].enc==v.enc&&
            hi.src[0].enc==r+1&&lane_const(hi.src[1],W,other)&&other==lane+1;
    }
    // one dword: view and value of State register s into d; pair: d is one half of a pair moved together (hi: the second)
    void spill_copy(int d, int s, bool pair, bool hi, bool dwords_only=false) {
        RegView v = st.s[s];
        // overwriting the high half of another mask ends that mask (set_data)
        if (!(pair && hi) && st.s[d].v == View::MaskHi && d > 0 && st.s[d - 1].v == View::MaskLo) st.s[d - 1] = {View::Conflict, -1};
        bool half = !wave && W == 64 && !pair && (v.v == View::MaskLo || v.v == View::MaskHi);
        // (wave model: a lane mask is its dwords, a value like any other)
        if (v.v == View::Data || v.v == View::DescBits || (wave && (v.v == View::MaskLo || v.v == View::MaskHi))) S(Opc::Copy, Val::s((uint32_t)d), Val::s((uint32_t)s));
        if (v.v == View::Data && v.umask && W == 64 && !pair) v.umask = 0;
        if(dwords_only)v.umask=0;
        if (!wave && ((v.v == View::MaskLo && !half) || (v.v == View::Data && v.umask == 1))) S(Opc::BCopy, Val::m((uint32_t)d), Val::m((uint32_t)s));
        if (half) v = {View::Conflict, -1};
        // an entry value names the user dword it came from (as s_mov_b32 does), never "its own register"
        if (v.v == View::Undef && v.res == -1) v.res = (int16_t)(g.offline && s <= 105 && user_dword_of((uint32_t)s) >= 0 ? user_dword_of((uint32_t)s) : -2);
        st.s[d] = v;
    }
    bool spill_move() {
        if (in_fetch || spill_base.empty()) return false;
        bool wl = in->op == Op::v_writelane_b32, rl = in->op == Op::v_readlane_b32;
        if (!wl && !rl) return false;
        uint32_t lane = 0;
        const Operand& v = wl ? in->dst[0] : in->src[0];
        if (!v.is_vgpr() || !lane_const(in->src[1], W, lane)) return false;
        if (spill_base[v.enc - 256] < 0) {
            if (spill_base[v.enc - 256] == -2) refuse(sfmt("more scalar registers spilled into lanes than %d slots", kSlots));
            return false;
        }
        for(unsigned k=0;k<spill_pending;++k) if(in_index==spill_pair_hi[k]){
            spill_pair_hi[k]=spill_pair_hi[--spill_pending];return true; // already copied with its low word
        }
        int slot = kSlot0 + spill_base[v.enc - 256] + (int)lane;
        if (wl) st.spill_dirty[(v.enc - 256) >> 6] |= 1ull << ((v.enc - 256) & 63);
        const Operand& r = wl ? in->src[0] : in->dst[0];
        const bool literal = r.is_const();
        if (wl && (literal || r.enc == reg::scc)) {
            // SCC is a scalar source of 0 or 1. Use the same validity check as a SALU read,
            // then snapshot the number in the spill slot independently of subsequent SCC writes.
            Val value = use32(r);
            bool known = literal || st.scc_val >= 0;
            uint32_t k = literal ? value.n : uint32_t(st.scc_val > 0);
            if (st.s[slot].v == View::MaskHi && st.s[slot - 1].v == View::MaskLo) st.s[slot - 1] = {View::Conflict, -1};
            S(Opc::Copy, Val::s((uint32_t)slot), known ? Val::imm(k) : value);
            st.s[slot] = {View::Data, -1, known, k};
            return true;
        }
        // pixel stage: M0 holds the attribute pointer (no host value); parked in a lane and put back as s_mov_b32 does it
        if (r.enc == reg::m0 && g.stage == HwStage::PS) {
            if (wl) st.s[slot] = {View::Ptr, -1};
            else if (st.s[slot].v != View::Ptr || st.s[slot].res != -1) refuse("m0 loaded from a spill slot that does not hold the attribute pointer");
            return true;
        }
        int ri = spill_reg(r);
        if (ri < 0) refuse(sfmt("%s %s a spill slot", gfx10::operand_to_string(r).c_str(), wl ? "written into" : "loaded from"));
        int d = wl ? slot : ri, s = wl ? ri : slot;
        // a lane no v_writelane filled (or an ordinary write overwrote): an ordinary read of another lane
        if (rl && (st.s[slot].v == View::Undef || st.s[slot].v == View::Conflict) && !dirty(st, v.enc - 256)) return false;
        // The ordinary consecutive pair, or (final W64 lane retry)
        // an independent scheduled VALU instruction between its halves.
        // The high move can execute early only if neither the source or
        // destination scalar pair nor the spill VGPR is observed/changed.
        size_t pair_at=SIZE_MAX;
        // A high-first READLANE does not materialize a numeric half.
        // Normalize only a complete, fully valid mask snapshot and prove
        // the later low read with exactly the same scheduling exclusions.
        const bool reverse=reverse_read_spill&&rl&&!wave&&W==64&&g.stage==HwStage::PS&&
            ri>0&&ri<=105&&lane>0&&st.s[s].v==View::MaskHi&&st.s[s-1].v==View::MaskLo&&
            !st.s[s].dc&&!st.s[s-1].dc&&!partial_reg(st,s)&&!partial_reg(st,s-1);
        const int step=reverse?-1:1;
        const int pair_ri=ri+(reverse?-1:0);
        const unsigned pair_lane=lane-(reverse?1:0);
        if(reverse){--d;--s;}
        bool scalar_interleaving=false, exec_interleaving=false, read_interleaving=false,logic_interleaving=false;
        if (W == 64 && pair_lane+1<W && s+1<kRegs && d+1<kRegs && in_index + 1 < insts.size() && (pair_ri <= 104 || pair_ri == reg::vcc_lo)) {
            const RegView &lo=st.s[s],&hi=st.s[s+1];
            const bool exact_mask_pair=lo.v==View::MaskLo&&hi.v==View::MaskHi&&
                !lo.dc&&!hi.dc&&!partial_reg(st,s)&&!partial_reg(st,s+1);
            const size_t limit=interleaved_spill&&!wave&&exact_mask_pair?8:1;
            for(size_t k=in_index+1;k<insts.size()&&k<=in_index+limit;++k){
                const Inst& n2=insts[k];
                if(leaders.count(n2.offset)||n2.is_branch()||ends_program(n2))break;
                uint32_t lane2=0;
                const Operand& v2=wl?n2.dst[0]:n2.src[0];
                const Operand& r2=wl?n2.src[0]:n2.dst[0];
                if(n2.op==in->op&&v2.enc==v.enc&&lane_const(n2.src[1],W,lane2)&&int(lane2)==int(lane)+step&&
                    !r2.is_const()&&int(r2.enc)==int(r.enc)+step){pair_at=k;break;}
                auto ordinary_pair=[&](const Operand& o){return o.enc+o.width<=106||
                    (n2.op==Op::s_mov_b64&&o.enc==reg::vcc_lo&&o.width==2);};
                // WRITELANE neither reads nor writes SCC or EXEC.
                // An independent scalar OR of ordinary full pairs may
                // remain exactly where it was between the two copies;
                // swap_untouched still excludes every operand alias.
                const bool logic_gap=spill_logic_gap&&wl&&pair_ri<=104&&g.stage==HwStage::PS&&
                    n2.op==Op::s_or_b64&&n2.ndst==1&&n2.nsrc==2&&n2.dst[0].width==2&&
                    n2.dst[0].enc<=104&&(n2.src[0].is_const()||(n2.src[0].width==2&&n2.src[0].enc<=104))&&
                    (n2.src[1].is_const()||(n2.src[1].width==2&&n2.src[1].enc<=104));
                const bool scalar_gap=logic_gap||(extended_spill_gap&&(n2.op==Op::s_mov_b32||n2.op==Op::s_mov_b64)&&n2.ndst==1&&n2.nsrc==1&&
                    ordinary_pair(n2.dst[0])&&(n2.src[0].is_const()||ordinary_pair(n2.src[0])));
                // A READLANE pair ignores EXEC. A plain restore from an
                // independent SGPR pair between its halves therefore cannot
                // observe their scheduling. Keep the existing full source
                // proof, and never cross a branch, compare, or other EXEC write.
                const bool exec_gap=extra_read_spill_gap&&!wl&&pair_ri<=104&&g.stage==HwStage::PS&&
                    n2.op==Op::s_mov_b64&&n2.ndst==1&&n2.nsrc==1&&
                    n2.dst[0].enc==reg::exec_lo&&n2.src[0].enc<=104&&n2.src[0].width==2;
                // Two independent scalar restores can be interleaved by
                // the scheduler. A constant READLANE of another spill cell
                // neither writes the VGPR nor observes either destination
                // dword. Multiple scheduled high copies are kept explicitly.
                uint32_t other_lane=0;
                const bool read_gap=extra_read_spill_gap&&!wl&&pair_ri<=104&&g.stage==HwStage::PS&&
                    n2.op==Op::v_readlane_b32&&n2.dst[0].enc<=105&&n2.src[0].is_vgpr()&&
                    lane_const(n2.src[1],W,other_lane)&&spill_base[n2.src[0].enc-256]>=0&&
                    (n2.src[0].enc!=v.enc||(other_lane!=pair_lane&&other_lane!=pair_lane+1));
                if(limit==1||(!starts(gfx10::name(n2.op),"v_")&&!scalar_gap&&!exec_gap)||
                    (writes_exec(n2)&&!exec_gap)||n2.op==Op::v_writelane_b32||(n2.op==Op::v_readlane_b32&&!read_gap)||
                    !swap_untouched(n2,pair_ri,pair_ri,2))break;
                auto hits_v=[&](const Operand& o){
                    return o.is_vgpr()&&ranges_overlap(o.enc,std::max<unsigned>(o.width,1),v.enc,1);
                };
                bool hit=false;
                for(unsigned q=0;q<n2.ndst;++q)hit|=hits_v(n2.dst[q]);
                for(unsigned q=0;q<n2.nsrc;++q)if(!read_gap||q!=0)hit|=hits_v(n2.src[q]);
                for(unsigned q=0;q<n2.naddr;++q)hit|=hits_v(n2.addr[q]);
                hit|=hits_v(n2.rsrc)||hits_v(n2.samp)||hits_v(n2.soffset);
                if(hit)break;
                scalar_interleaving|=scalar_gap;exec_interleaving|=exec_gap;read_interleaving|=read_gap;logic_interleaving|=logic_gap;
            }
        }
        if (pair_at!=SIZE_MAX) {
            const bool dwords_only=numeric_spill_dwords();
            spill_copy(d, s, true, false,dwords_only);
            spill_copy(d + 1, s + 1, true, true,dwords_only);
            if(reverse){
                ++reverse_spill_sites;
                // The early low copy invalidates every old name/window
                // of that dword now, even if its view type is unchanged.
                spill_extra_fact_write=d;
            }
            if(spill_pending>=spill_pair_hi.size())refuse("too many interleaved scalar spill restores");
            spill_pair_hi[spill_pending++]=pair_at;
            if(pair_at!=in_index+1){++interleaved_spills;if(scalar_interleaving)++scalar_spill_gaps;if(exec_interleaving)++exec_spill_gaps;if(read_interleaving)++read_spill_gaps;if(logic_interleaving)++logic_spill_gaps;}
        } else {
            if(reverse){++d;++s;} // the original orphan high word (unchanged refusal path)
            spill_copy(d, s, false, false);
        }
        return true;
    }
    // Translator 100 (descproof): a computed table offset needs an exact R32_UINT Texture2D view and d32 X access only.
    // A Texture2D used both as floats and as integers is no longer refused here (translator 107): a channel-class twin
    // makes every full-width access exact (translate.cpp channel_classes); `mixed_uint_proof` records whether translator
    // 100's R32_UINT proof applies (fixed offline table entry, native lanes, d32 X access, no sampling, atomics or d16):
    // such a texture keeps the proof as on main 106 and gets no twin.
    void check_exact_uint_textures() {
        for (auto& r : f.resources)
            if (r.kind == 2 && r.mixed && !r.computed_image)
                r.mixed_uint_proof = r.root_type == 3 && r.root_param < 64 && g.offline && !wave;
        auto need = [](const auto& r) { return r.computed_image || (r.kind == 2 && r.mixed); };
        if (std::none_of(f.resources.begin(), f.resources.end(), need)) return;
        for (const auto& b : f.blocks)
            for (const auto& s : b.stmts) {
                if (s.res < 0) continue;
                auto& r = f.resources[s.res];
                if (!need(r)) continue;
                const bool supported = r.kind == 2 && !r.atomic && !r.narrow_image && s.op != Opc::ImgSample &&
                    (s.op != Opc::ImgLoad || s.imm == 0) && r.is_float != 1;
                if (supported) continue;
                if (!r.computed_image) {
                    r.mixed_uint_proof = false;
                    continue;
                }
                refuse("computed image table entry needs d32 X access to R32_UINT Texture2D");
            }
    }

    // Read X and XY from the same packed R32G32_UINT UAV used by the atomic.
    // One typed load supplies both words of a native XY load.
    void check_atomic_views() {
        auto uses_atomic_view = [&](const ir::Stmt& s) {
            return s.res >= 0 && f.resources[s.res].atomic == 2 &&
                   (s.op == Opc::ImgLoad || s.op == Opc::ImgStore || s.op == Opc::ImgSample);
        };
        for (auto& b : f.blocks) {
            auto first = std::find_if(b.stmts.begin(), b.stmts.end(), uses_atomic_view);
            if (first == b.stmts.end()) continue;
            std::vector<ir::Stmt> statements;
            statements.reserve(b.stmts.size() + 1);
            statements.insert(statements.end(), std::make_move_iterator(b.stmts.begin()), std::make_move_iterator(first));
            for (auto it = first; it != b.stmts.end();) {
                if (!uses_atomic_view(*it)) {
                    statements.push_back(std::move(*it++));
                    continue;
                }
                const auto& s = *it;
                auto& r = f.resources[s.res];
                if (s.op != Opc::ImgLoad || r.kind != 2 || r.narrow_image || !s.c.is_imm(0))
                    refuse("a view with 64-bit image atomics also loaded, stored or sampled");
                if (wave || !g.offline || g.stage != HwStage::CS || r.root_type != 3 || r.root_param >= 64)
                    refuse("64-bit image load and atomic need a fixed compute Texture2D UAV and native lanes");
                r.atomic_load = true;
                const Val pair = Val::q(s.code_offset);
                ir::Stmt load = s;
                load.dst = pair;
                load.imm = ir::kPackedAtomicLoad;
                statements.push_back(std::move(load));
                do {
                    if (it->imm > 1) refuse("64-bit image atomic view read outside its two UINT channels");
                    ir::Stmt extract;
                    extract.op = Opc::Extract;
                    extract.dst = it->dst;
                    extract.a = pair;
                    extract.imm = it->imm;
                    extract.code_offset = it->code_offset;
                    statements.push_back(std::move(extract));
                    ++it;
                } while (it != b.stmts.end() && it->op == Opc::ImgLoad && it->res == s.res &&
                         it->code_offset == s.code_offset);
            }
            b.stmts = std::move(statements);
        }
    }
    void check_desc_words() {
        for (auto& b : f.blocks)
            for (auto& st2 : b.stmts) {
                if (st2.res >= 0 && (f.resources[st2.res].root_type == 5 || f.resources[st2.res].root_type == 6) && st2.ri.none())
                    refuse("a resource of the descriptor heap used without its index");
                if (st2.samp >= 0 && (f.resources[st2.samp].root_type == 5 || f.resources[st2.samp].root_type == 6) && st2.si.none())
                    refuse("a sampler of the descriptor heap used without its index");
                if (st2.op == Opc::DescWord) {
                    auto& r = f.resources[st2.res];
                    // buffers: a view of a known kind (its NUM_RECORDS counts elements or bytes by kind); the stride word of
                    // a structured view only (a raw or typed view's STRIDE field is not derived from the host view)
                    bool buf = st2.aux == 4 && (r.cls == 0 || r.cls == 1) && (r.kind == 10 || r.kind == 11 || r.kind == 12) &&
                               (st2.imm == 2 || (st2.imm == 1 && r.kind == 12));
                    // (descriptor_edit lowers the edits of every descriptor's words; where none of them is read as data,
                    // the values only went back into descriptor words and the statement is dead: it gives 0)
                    // (words 0 and 3, and word 1 of a view the records do not call structured, have no exact bit: the
                    // exact-bit masks guarantee that no data value depends on them)
                    bool no_exact = st2.imm == 0 || st2.imm == 3 || (st2.imm == 1 && r.stride <= 1);
                    if (st2.aux == 4 && !buf && (no_exact || !desc_as_data.count(st2.res))) {
                        st2.op = Opc::Copy, st2.a = Val::imm(0), st2.res = -1, st2.ri = Val{};
                        continue;
                    }
                    if (st2.aux == 4 && !buf)
                        refuse(sfmt("word %u of a buffer descriptor (%s) read as data", st2.imm, r.kind ? resource_kind_name(r.kind) : "a view the code does not access"));
                    if (!buf && (r.cls != 0 || (r.kind != 1 && r.kind != 2) || st2.aux != 8))
                        refuse(sfmt("a descriptor word of a %s read as data", resource_kind_name(r.kind)));
                }
            }
    }
    void lower_checked() {
        facts_precheck();
        check_pixel_exec();
        lower_inst();
        facts_after();
    }
    // ACO can schedule a parallel register copy as word moves plus
    // XOR exchanges, even though some words are halves of W64 masks.
    // Treat the whole local permutation as such, not any intermediate
    // half as a number. Only a pure final word mapping, with no other
    // observer of intermediate values or SCC, is admitted.
    std::vector<size_t> mask_perm_steps;
    std::array<unsigned,108> mask_perm_source{};
    std::bitset<108> mask_perm_orphan, mask_perm_touched;
    size_t mask_perm_end=SIZE_MAX;
    bool mask_perm_native=false, mask_perm_extended=false;
    unsigned mask_perm_applied=0;
    bool plan_mask_permutation() {
        if (!mask_permutation || wave || W!=64 || (g.stage!=HwStage::MS && g.stage!=HwStage::CS && !(pixel_mask_permutation&&g.stage==HwStage::PS)))return false;
        auto pair_word=[](const Operand& o){return o.width==2&&((o.enc<=104&&!(o.enc&1u))||o.enc==reg::vcc_lo);};
        auto is_mask=[&](unsigned r){return r<108&&(st.s[r].v==View::MaskLo||st.s[r].v==View::MaskHi);};
        const bool half_start=in->op==Op::s_mov_b32&&in->nsrc==1&&in->src[0].enc<=105&&
            (st.s[in->src[0].enc].v==View::MaskHi||(extended_permutation&&st.s[in->src[0].enc].v==View::MaskLo));
        const bool pair_start=extended_permutation&&in->op==Op::s_xor_b64&&in->ndst==1&&in->nsrc==2&&pair_word(in->dst[0])&&
            pair_word(in->src[0])&&pair_word(in->src[1])&&(is_mask(in->src[0].enc)||is_mask(in->src[1].enc));
        if(!half_start&&!pair_start)return false;
        if (!st.split_views.empty()) return false;
        using Expr=std::bitset<108>;
        std::array<Expr,108> expr;
        for (unsigned r=0;r<108;++r) expr[r].set(r);
        std::vector<size_t> steps;
        Expr touched;
        bool saw_xor=false,new_shape=pair_start||(half_start&&st.s[in->src[0].enc].v==View::MaskLo);
        const size_t start=in_index;
        for (size_t k=start;k<insts.size() && k<start+64;++k) {
            const Inst& i=insts[k];
            if ((k!=start && leaders.count(i.offset)) || i.is_branch() || ends_program(i) || opaque_sgpr_use(i) || writes_exec(i)) break;
            // A VCC move is a boundary between separately proven
            // permutations; do not let a later overwrite hide an
            // incomplete XOR exchange from the original proof.
            if(extended_permutation&&i.op==Op::s_mov_b64&&(i.dst[0].enc==reg::vcc_lo||i.src[0].enc==reg::vcc_lo))break;
            const bool pair_move=extended_permutation&&i.op==Op::s_mov_b64 && i.ndst==1 && i.nsrc==1 && pair_word(i.dst[0])&&pair_word(i.src[0]);
            const bool pair_xor=extended_permutation&&i.op==Op::s_xor_b64 && i.ndst==1 && i.nsrc==2 && pair_word(i.dst[0])&&pair_word(i.src[0])&&pair_word(i.src[1]);
            if(pair_move||pair_xor){
                new_shape=true;saw_xor|=pair_xor;
                const unsigned d=i.dst[0].enc,a=i.src[0].enc;
                if(pair_move&&(expr[d].count()!=1||expr[d+1].count()!=1))return false;
                Expr lo=expr[a],hi=expr[a+1]; // native pair reads both before either write
                touched.set(d);touched.set(d+1);touched.set(a);touched.set(a+1);
                if(pair_xor){unsigned b=i.src[1].enc;lo^=expr[b];hi^=expr[b+1];touched.set(b);touched.set(b+1);}
                expr[d]=lo;expr[d+1]=hi;steps.push_back(k);continue;
            }
            const bool move=i.op==Op::s_mov_b32, xor_op=i.op==Op::s_xor_b32;
            if ((!move && !xor_op) || i.ndst!=1 || i.dst[0].enc>105 || i.dst[0].width!=1 ||
                i.nsrc!=unsigned(move?1:2) || i.src[0].enc>105 || i.src[0].width!=1 ||
                (xor_op && (i.src[1].enc>105 || i.src[1].width!=1))) continue;
            const unsigned d=i.dst[0].enc,a=i.src[0].enc;
            touched.set(d);touched.set(a);
            if (xor_op) {const unsigned b=i.src[1].enc;touched.set(b);expr[d]=expr[a]^expr[b];saw_xor=true;}
            else expr[d]=expr[a];
            steps.push_back(k);
        }
        if (steps.size()<2 || steps.front()!=start || (!extended_permutation&&(!saw_xor||steps.size()<4)))return false;
        new_shape|=!saw_xor;
        const size_t end=steps.back();
        if (live_in.empty()) compute_live_in();
        if (end+1>=live_in.size() || live_in[end+1].test(kSccDemand)) return false;
        auto live=[&](unsigned r){return r>=106||live_in[end+1].test(r);};
        // A mask is stored by the host as one bit of its *pair*. A
        // partner of any involved half is therefore involved too.
        for (unsigned r=0;r<108;++r) if (touched.test(r)) {
            const auto v=st.s[r].v;
            if (v==View::MaskLo) {if (r==105 || r==107 || st.s[r+1].v!=View::MaskHi) return false; touched.set(r+1);}
            if (v==View::MaskHi) {if (!r || r==106 || st.s[r-1].v!=View::MaskLo) return false; touched.set(r-1);}
        }
        // All other instructions execute at their original positions.
        // They must be entirely independent of the permutation.
        auto hits=[&](const Operand& o) {
            if (o.enc==reg::none || o.is_const()) return false;
            if (o.enc==reg::scc || o.enc==reg::vccz || o.enc==reg::execz) return true;
            for (unsigned w=0;w<std::max<unsigned>(o.width,1) && o.enc+w<108;++w) if (touched.test(o.enc+w)) return true;
            return false;
        };
        for (size_t k=start;k<=end;++k) {
            if (std::binary_search(steps.begin(),steps.end(),k)) continue;
            const Inst& i=insts[k];const auto& info=gfx10::info(i.op);
            if (strchr(info.uses,'c') || strchr(info.defs,'c') || writes_exec(i) || opaque_sgpr_use(i)) return false;
            if (i.op!=Op::s_mov_b64 && !starts(gfx10::name(i.op),"v_")) return false;
            for (unsigned q=0;q<i.ndst;++q) if(hits(i.dst[q])) return false;
            for (unsigned q=0;q<i.nsrc;++q) if(hits(i.src[q])) return false;
            for (unsigned q=0;q<i.naddr;++q) if(hits(i.addr[q])) return false;
            if(hits(i.rsrc)||hits(i.samp)||hits(i.soffset)) return false;
        }
        std::array<unsigned,108> source;
        Expr orphan;
        unsigned independent_neighbors=0;
        for (unsigned r=0;r<108;++r) {
            if(expr[r].count()!=1) return false;
            for(unsigned a=0;a<108;++a) if(expr[r].test(a)){source[r]=a;break;}
        }
        // A final mask pair must consist of precisely its original low
        // and high halves. A split/orphan half can be discarded only if
        // no successor reads it before a whole overwrite.
        for (unsigned r=0;r<108;++r) if (touched.test(r)) {
            unsigned a=source[r];const auto v=st.s[a].v;
            bool bad=(v==View::MaskLo && (r==105 || r==107 || source[r+1]!=a+1)) ||
                     (v==View::MaskHi && (!r || r==106 || source[r-1]+1!=a));
            if(bad){
                if(live(r))return false;
                const bool neighbor_live=(v==View::MaskLo&&r<107&&live(r+1))||(v==View::MaskHi&&r>0&&live(r-1));
                if(neighbor_live){
                    // Every successor's native dword liveness includes the
                    // discarded word for any pair read. A live neighboring
                    // number is not a mask partner after this permutation;
                    // keep its independent exact source, not the old bit.
                    if(!independent_orphan_neighbor)return false;
                    unsigned nr=v==View::MaskLo?r+1:r-1,ns=source[nr];
                    const auto& nv=st.s[ns];
                    if(nr>105||nv.v!=View::Data||nv.umask||nv.dc||partial_reg(st,ns))return false;
                    ++independent_neighbors;
                }
                orphan.set(r);
            }
        }
        for (unsigned r=0;r<108;++r) if (touched.test(r) && !orphan.test(r)) {
            unsigned a=source[r];
            const RegView& v=st.s[a];
            if (v.v!=View::MaskLo && v.v!=View::MaskHi && !live(r)) {orphan.set(r);continue;}
            if (v.umask || v.dc || partial_reg(st,a)) return false;
            // Like the existing pair-copy rule, a still-conflicting pair
            // can be moved as a pair but cannot be materialized or read.
            // Keep the refusal attached to both new registers.
            if (v.v==View::Conflict && (r^1u)<108 && (a^1u)<108 &&
                source[r^1u]==(a^1u) && st.s[a^1u].v==View::Conflict &&
                !st.s[a^1u].dc && !partial_reg(st,a^1u)) continue;
            if (v.v!=View::MaskLo && v.v!=View::MaskHi && !swap_view_ok(a,false)) return false;
        }
        mask_perm_steps=std::move(steps);mask_perm_source=source;
        mask_perm_touched=touched;mask_perm_orphan=orphan;mask_perm_end=end;mask_perm_extended=new_shape;mask_perm_orphan_neighbors=independent_neighbors;
        return true;
    }
    void finish_mask_permutation() {
        const State old=st;
        std::array<Val,108> saved{};
        const auto& source=mask_perm_source;
        // Capture each original host value exactly once, before any
        // destination changes. Opaque descriptor/pointer words keep
        // their RegView identity and are never materialized as numbers.
        for(unsigned r=0;r<108;++r) if(mask_perm_touched.test(r)&&!mask_perm_orphan.test(r)) {
            unsigned a=source[r];if (a==r || !saved[a].none()) continue;
            if(old.s[a].v==View::MaskLo) {saved[a]=btmp();S(Opc::BCopy,saved[a],Val::m(a));}
            else if(swap_has_value(a)){saved[a]=tmp();S(Opc::Copy,saved[a],Val::s(a));}
        }
        for(unsigned r=0;r<108;++r) if(mask_perm_touched.test(r)) {
            const unsigned a=source[r];
            if(mask_perm_orphan.test(r)){st.s[r]={View::Undef,-2};st.vacant_zero.set(r,0);continue;}
            if(a!=r){if(old.s[a].v==View::MaskLo)S(Opc::BCopy,Val::m(r),saved[a]);
                else if(!saved[a].none())S(Opc::Copy,Val::s(r),saved[a]);}
            st.s[r]=old.s[a];st.vacant_zero.set(r,old.vacant_zero.get(a));
        }
        // Remap mask-name facts to every surviving copy of that exact
        // native mask. Involved values were fully valid on entry, so
        // none needs a partial-result window. Unrelated partial values
        // retain their windows, with both positive and exclusion names.
        std::array<std::vector<unsigned>,256> names;
        for(unsigned r=0;r<256;++r) if(r>=108 || !mask_perm_touched.test(r))names[r].push_back(r);
        for(unsigned r=0;r<108;++r) if(mask_perm_touched.test(r)&&!mask_perm_orphan.test(r)&&st.s[r].v==View::MaskLo)
            names[source[r]].push_back(r);
        st.sub.clear();st.win.clear();
        for(uint16_t e:old.sub)for(unsigned a:names[e>>8])for(unsigned b:names[e&0xff])st.sub.push_back(uint16_t(a<<8|b));
        std::vector<uint32_t> lost;
        for(uint32_t e:old.win){
            unsigned p=e>>16;
            if(p==kScc || (p<108&&mask_perm_touched.test(p)) ||
                (p>=kLb&&p<kLb+108&&mask_perm_touched.test(p-kLb)))continue;
            const auto& rs=names[e>>8&0xff];
            const auto& qs=names[e&0xff];
            if(rs.empty()||qs.empty())lost.push_back(p);
            for(unsigned r:rs)for(unsigned q:qs)st.win.push_back(p<<16|r<<8|q);
        }
        std::sort(st.sub.begin(),st.sub.end());st.sub.erase(std::unique(st.sub.begin(),st.sub.end()),st.sub.end());
        std::sort(st.win.begin(),st.win.end());st.win.erase(std::unique(st.win.begin(),st.win.end()),st.win.end());
        // An unrelated partial value whose last naming mask vanished
        // has no remaining validity region, not full validity.
        for(uint32_t p:lost)if(!partial_reg(st,p))facts_conflict(p);
        st.scc_known=false;st.scc_unread=false;st.scc_val=-1;st.scc_comparison={};st.predicate={};st.split_comparison={};st.split_views.clear();
        ++mask_perm_applied;orphan_neighbor_sites+=mask_perm_orphan_neighbors;mask_perm_orphan_neighbors=0;if(mask_perm_extended)++extended_permutation_sites;mask_perm_extended=false;mask_perm_end=SIZE_MAX;mask_perm_steps.clear();
    }
    bool mask_permutation_step() {
        mask_perm_native=false;
        if(mask_perm_end==SIZE_MAX && !plan_mask_permutation())return false;
        if(!std::binary_search(mask_perm_steps.begin(),mask_perm_steps.end(),in_index))return false;
        if(in_index==mask_perm_end)finish_mask_permutation();
        mask_perm_native=true;return true;
    }
    // A compiler loop preserves the old accumulator outside the lanes
    // processed this iteration. Some paths skip the saved copy because
    // they process the entire outer EXEC. Prove the native disjunction
    // (saved == old accumulator OR EXEC == outer) over all incoming
    // paths before using the old accumulator in place of the save.
    struct AccPath {
        std::bitset<128> outer;
        bool saved_equal=false;
        bool operator==(const AccPath&) const = default;
    };
    bool accumulator_region(size_t start, size_t end, unsigned outer, unsigned acc, unsigned save, bool establish_outer=false) {
        if(start>=end || end-start>256)return false;
        // Reverse reachability cuts off the loop at its exact entry
        // proof. All other predecessors must be inside this acyclic
        // region; no flow arriving from a different block is ignored.
        std::vector<std::vector<size_t>> pred(end-start+1);
        auto edge=[&](size_t from,size_t to){
            if(to>start && to<=end)pred[to-start].push_back(from);
        };
        for(size_t k=0;k<insts.size();++k){
            const Inst& i=insts[k];
            if(ends_program(i))continue;
            if(i.is_branch()){size_t t=index_of(i.target);if(t<insts.size())edge(k,t);}
            if(i.op!=Op::s_branch && k+1<insts.size())edge(k,k+1);
        }
        std::vector<bool> needed(end-start+1);
        std::vector<size_t> pending{end};
        bool entry_seen=false;
        while(!pending.empty()){
            size_t k=pending.back();pending.pop_back();
            if(k==start){entry_seen=true;needed[0]=true;continue;}
            if(k<start||k>end) return false;
            if(needed[k-start])continue;
            needed[k-start]=true;
            if(pred[k-start].empty())return false;
            for(size_t p:pred[k-start]){
                if(p<start||p>=k)return false;
                pending.push_back(p);
            }
        }
        if(!entry_seen)return false;
        std::vector<std::vector<AccPath>> visit(end-start+1);
        AccPath initial;if(!establish_outer)initial.outer.set(outer);initial.outer.set(reg::exec_lo);
        visit[0].push_back(initial);
        auto add=[&](size_t k,const AccPath& p){
            if(k<start||k>end||!needed[k-start])return true;
            auto& v=visit[k-start];
            if(std::find(v.begin(),v.end(),p)==v.end())v.push_back(p);
            return v.size()<=32;
        };
        for(size_t k=start;k<end;++k){
            if(!needed[k-start])continue;
            const Inst& i=insts[k];
            if(opaque_sgpr_use(i)||i.op==Op::data_word||i.op==Op::s_barrier)return false;
            for(AccPath p:visit[k-start]){
                const AccPath old=p;
                const bool outer_copy=i.op==Op::s_mov_b64&&i.ndst==1&&i.nsrc==1&&
                    i.dst[0].enc==outer&&i.dst[0].width==2&&i.src[0].width==2&&
                    i.src[0].enc<127&&old.outer.test(i.src[0].enc);
                auto write=[&](unsigned r,unsigned width) {
                    if(r>=128)return true;
                    if(ranges_overlap(r,width,outer,2)&&!outer_copy)return false; // immutable outer name
                    if(ranges_overlap(r,width,acc,2)||ranges_overlap(r,width,save,2))p.saved_equal=false;
                    for(unsigned q=0;q<127;++q)
                        if(p.outer.test(q)&&ranges_overlap(r,width,q,2))p.outer.reset(q);
                    return true;
                };
                for(unsigned d=0;d<i.ndst;++d)
                    if(!write(i.dst[d].enc,std::max<unsigned>(i.dst[d].width,1)))return false;
                if(writes_exec(i)&&!write(reg::exec_lo,2))return false;
                if(i.op==Op::s_mov_b64 && i.ndst==1 && i.nsrc==1 &&
                    i.dst[0].width==2 && i.src[0].width==2 && (i.dst[0].enc<=104 || i.dst[0].enc==reg::exec_lo)){
                    unsigned d=i.dst[0].enc,a=i.src[0].enc;
                    if((a<=104||a==reg::exec_lo)&&old.outer.test(a))p.outer.set(d);
                    if(d==save&&a==acc)p.saved_equal=true;
                }
                if(i.is_branch()){
                    const size_t t=index_of(i.target);
                    if(!add(t,p))return false;
                }
                if(i.op!=Op::s_branch&&!add(k+1,p))return false;
            }
        }
        const auto& last=visit[end-start];
        return !last.empty()&&std::all_of(last.begin(),last.end(),[](const AccPath& p){
            return p.saved_equal||p.outer.test(reg::exec_lo);
        });
    }
    bool accumulator_restore() {
        if(!accum_restore||wave||W!=64||(g.stage!=HwStage::MS && g.stage!=HwStage::CS)||in->op!=Op::s_andn2_b64||
            in->ndst!=1||in->nsrc!=2||in->dst[0].enc>104||in->src[0].enc>104||
            in->src[1].enc!=reg::exec_lo)return false;
        unsigned acc=in->dst[0].enc,save=in->src[0].enc;
        auto exact_pair_view=[&](unsigned r) {
            return !st.s[r].dc&&!st.s[r+1].dc &&
                ((st.s[r].v==View::MaskLo&&st.s[r+1].v==View::MaskHi)||umask_in(st,r));
        };
        if(ranges_overlap(acc,2,save,2)||!exact_pair_view(acc))return false;
        if(live_in.empty())compute_live_in();
        if(in_index+1>=live_in.size()||live_in[in_index+1].test(kSccDemand))return false;
        const Operand a=in->dst[0];
        const Valid av=valid_op(st,a,true);
        unsigned outer=106;
        for(unsigned r=0;r<=104;r+=2){
            if(ranges_overlap(r,2,acc,2)||ranges_overlap(r,2,save,2)||!exact_pair_view(r)||
                !le(st,reg::exec_lo,r)||partial_reg(st,r)||partial_reg(st,r+1)||
                (umask_in(st,r)&&partial_reg(st,kLb+r)))continue;
            bool have=av.full;
            for(uint16_t w:av.w)if((w&255)==kNo&&le(st,r,w>>8))have=true;
            if(!have)continue;
            size_t lo=in_index>256?in_index-256:0;
            for(size_t k=in_index;k-->lo;){
                const Inst& i=insts[k];
                if(i.op==Op::s_mov_b64 && i.ndst==1 && i.nsrc==1 &&
                    i.dst[0].enc==r && i.dst[0].width==2 && i.src[0].enc==reg::exec_lo &&
                    i.src[0].width==2 && accumulator_region(k,in_index,r,acc,save,true)){outer=r;break;}
                auto it=entry.find(i.offset);
                if(it==entry.end()||!it->second.reached)continue;
                const State& e=it->second;
                if(!name_ok(e,r)||!le(e,r,reg::exec_lo)||!le(e,reg::exec_lo,r))continue;
                if(accumulator_region(k,in_index,r,acc,save)){outer=r;break;}
            }
            if(outer<106)break;
        }
        if(outer>=106)return false;
        facts_precheck(); // original native mask relation, not the substitute
        check_pixel_exec();
        Val old=mask_bit(a);
        S(Opc::BAndNot,def_mask_bit(a),old,exec());
        // The host substitution is exact on outer, regardless of the
        // stale save's bits outside that mask. Never promote them to full
        // validity, and never materialize the wave-wide SCC from them.
        std::erase_if(fadd.valid,[&](const auto& v){return v.first==acc||v.first==acc+1||
            v.first==kLb+acc||v.first==kLb+acc+1||v.first==kScc;});
        Valid v;v.full=false;v.w.push_back(uint16_t(outer<<8|kNo));
        fadd.valid.push_back({acc,v});fadd.valid.push_back({acc+1,v});
        st.scc_known=false;st.scc_val=-1;st.scc_unread=false;
        facts_after();
        ++accum_restores;
        if(getenv("XS_FACTS"))fprintf(stderr,"accumulator restore +%x s%u through outer s%u\n",in->offset,acc,outer);
        return true;
    }
    // Native VOPC overwrites VCC[n] with EXEC[n] & test[n] (RDNA2
    // program-state). For DPP16, accept only a full enabled in-quad
    // permutation with bounds-control write; no destination can be
    // skipped and the old VCC is not an operand.
    static bool full_quad_compare(const Inst& i) {
        return i.fmt==gfx10::Fmt::VOPC && i.has_dpp && !i.has_dpp8 && !i.has_sdwa &&
            i.dpp_ctrl<=0xff && i.dpp_row_mask==15 && i.dpp_bank_mask==15 && i.dpp_bound_ctrl &&
            i.ndst==1 && i.dst[0].enc==reg::vcc_lo && i.dst[0].width==2 &&
            starts(gfx10::name(i.op),"v_cmp_");
    }
    void lower_checked_move() {
        if (accumulator_restore()) return;
        if (mask_permutation_step()) return;
        // In wave32 a lane mask occupies one word. A scalar pair can move a
        // mask alongside an independent number, including into or out of VCC.
        const Inst* pair = in;
        const unsigned s = pair->src[0].enc, d = pair->dst[0].enc;
        auto pair_reg = [](unsigned r) { return r <= 104 || r == reg::vcc_lo; };
        if (wave || W != 32 || g.stage != HwStage::PS || in->op != Op::s_mov_b64 ||
            !pair_reg(s) || !pair_reg(d) ||
            !(st.s[s].v == View::MaskLo || st.s[s + 1].v == View::MaskLo ||
              ((s == reg::vcc_lo || d == reg::vcc_lo) && st.s[s].v == View::Data && st.s[s + 1].v == View::Data))) {
            lower_checked();
            return;
        }
        Inst word = *pair;
        word.op = Op::s_mov_b32;
        word.src[0].width = word.dst[0].width = 1;
        // Each word gets its own definedness checks and transfer of mask facts.
        // Copy high first if the destination overlaps the upper source word.
        for (unsigned n = 0; n < 2; ++n) {
            unsigned i = d == s + 1 ? 1 - n : n;
            word.src[0].enc = s + i;
            word.dst[0].enc = d + i;
            in = &word;
            lower_checked();
        }
        in = pair;
    }
    void lower_inst() {
        scc_val_set = false;
        alias_now = false;
        omod_done = false;
        // the heap index of the resource operand as it is BEFORE the instruction (a load may overwrite it)
        int heap_res = -1;
        Val heap_ri;
        if (in->rsrc.enc <= 105 && st.s[in->rsrc.enc].v == View::Desc) heap_res = st.s[in->rsrc.enc].res, heap_ri = desc_index(in->rsrc);
        ir::Block* b0 = cur;
        size_t n0 = cur->stmts.size();

        vpc_now = false;
        lower_inst_();
        if (!vpc_now && !vpc.empty())
            for (int q = 0; q < in->ndst; q++)
                if (in->dst[q].is_vgpr())
                    for (uint32_t w = 0; w < in->dst[q].width; w++) vpc.erase(in->dst[q].enc - 256u + w);

        if (spill_any && cur == b0) spill_vector_access(cur, n0);
        // every statement on a resource of a descriptor heap names its index (the emitter takes the view from the
        // heap at each use); the statements of this instruction on its resource operand get the operand's
        if (cur == b0 && heap_res >= 0)
            for (size_t k = n0; k < cur->stmts.size(); k++)
                if (cur->stmts[k].res == heap_res && cur->stmts[k].ri.none()) cur->stmts[k].ri = heap_ri;
        if (in->omod && !omod_done) refuse(std::string(gfx10::name(in->op)) + " with an output modifier");
        if (!alias_now && !vgpr_alias.empty())
            for (int q = 0; q < in->ndst; q++)
                if (in->dst[q].is_vgpr())
                    for (uint32_t w = 0; w < in->dst[q].width; w++) vgpr_alias.erase(in->dst[q].enc - 256u + w);
        // any other writer of SCC leaves its value unknown
        if (!scc_val_set && strchr(gfx10::info(in->op).defs, 'c')) st.scc_val = -1;
    }
    // The loop-exhaustion path copies stale raw descriptor words into
    // vector temporaries, and also adds exactly those lanes to a reject
    // mask. Prove that those particular lane writes are never observed:
    // every reader is lane-local and its native EXEC is disjoint from
    // the tagged lanes, or a whole overwrite has already covered them.
    // A native P1/P2 pair creates a new 32-bit interpolation. The host
    // emits the complete value at P2, so regard the old destination as
    // overwritten only if both halves execute in exactly the same mask
    // and nothing can use or replace the partial result in between.
    bool full_interp_pair(size_t k) const {
        const Inst& i=insts[k];
        const bool first=i.op==Op::v_interp_p1_f32;
        if(!first&&i.op!=Op::v_interp_p2_f32)return false;
        if(i.ndst!=1||i.nsrc!=1||i.dst[0].width!=1||!i.dst[0].is_vgpr()||
            i.dst[0].enc==i.src[0].enc||!i.src[0].is_vgpr()||(!first&&i.src[0].enc==256))return false;
        const unsigned d=i.dst[0].enc,bary0=i.src[0].enc-(first?0:1);
        for(unsigned n=1;n<=16;++n){
            if((first&&k+n>=insts.size())||(!first&&k<n))return false;
            const size_t j=first?k+n:k-n;
            const Inst& q=insts[j];
            if(leaders.count(insts[first?j:j+1].offset)||q.is_branch()||writes_exec(q))return false;
            if(q.op==(first?Op::v_interp_p2_f32:Op::v_interp_p1_f32)&&q.ndst==1&&q.nsrc==1&&
                q.dst[0].enc==d&&q.dst[0].width==1&&q.imm==i.imm&&
                (first?q.src[0].enc==i.src[0].enc+1:i.src[0].enc==q.src[0].enc+1)&&q.src[0].enc!=d)return true;
            if(q.fmt!=gfx10::Fmt::VINTRP||q.ndst!=1||q.dst[0].enc==d||
                ranges_overlap(q.dst[0].enc,std::max<unsigned>(q.dst[0].width,1),bary0,2)||q.src[0].enc==d)return false;
        }
        return false;
    }
    bool dead_vector_lanes(uint32_t target,unsigned count,bool windows=false) {
        using Bits=std::bitset<128>;
        struct D {
            Bits cover,disjoint;
            Bits same; // exact native names equal to the current EXEC
            Bits clean[2]; // every lane of that name has exact target dword
            unsigned remain=0;
            bool reached=false;
        };
        auto maskreg=[](unsigned r){return r<=104||r==reg::vcc_lo||r==reg::exec_lo;};
        std::vector<D> at(insts.size());
        std::vector<size_t> work;
        auto push=[&](size_t k,const D& v){
            if(!v.remain)return true;
            if(k>=insts.size()||k==in_index)return false;
            auto& a=at[k];
            if(!a.reached){a=v;a.reached=true;work.push_back(k);}
            else {
                D b=a;b.cover&=v.cover;b.disjoint&=v.disjoint;b.remain|=v.remain;
                if(windows){b.same&=v.same;for(unsigned j=0;j<count;++j)b.clean[j]&=v.clean[j];}
                if(b.cover!=a.cover||b.disjoint!=a.disjoint||b.remain!=a.remain||
                    (windows&&(b.same!=a.same||b.clean[0]!=a.clean[0]||b.clean[1]!=a.clean[1]))){a=b;work.push_back(k);}
            }
            return true;
        };
        D start;start.remain=(1u<<count)-1;start.cover.set(reg::exec_lo);start.same.set(reg::exec_lo);
        for(unsigned r=0;r<127;++r)if(maskreg(r)&&name_ok(st,r)){
            if(le(st,reg::exec_lo,r))start.cover.set(r);
            if(le(st,r,kZ))start.disjoint.set(r);
            if(windows&&le(st,r,reg::exec_lo)&&le(st,reg::exec_lo,r))start.same.set(r);
        }
        if(!push(in_index+1,start))return false;
        auto hit=[&](const Operand& o,unsigned rem){
            if(!o.is_vgpr())return false;
            for(unsigned q=0;q<count;++q)if((rem>>q&1)&&
                o.enc<=target+q&&target+q<o.enc+std::max<unsigned>(o.width,1))return true;
            return false;
        };
        size_t budget=0;
        bool used_byte=false,used_mixpair=false;
        while(!work.empty()){
            size_t k=work.back();work.pop_back();
            if(++budget>32768)return false;
            const Inst& i=insts[k];D old=at[k],next=old;
            if(opaque_sgpr_use(i)||i.op==Op::unknown||i.op==Op::data_word)return false;
            const char* name=gfx10::name(i.op);
            // A pair of adjacent mixed-FMA writes defines opposite
            // halves of one dword under exactly the same EXEC. Neither
            // may observe the stale dword explicitly, and no edge may
            // enter the second write without the first.
            auto mix_half=[&](const Inst& x){
                return x.ndst==1&&x.nsrc==3&&x.dst[0].is_vgpr()&&x.dst[0].width==1&&
                    !x.has_sdwa&&!x.has_dpp&&!x.has_dpp8&&
                    (x.op==Op::v_fma_mixlo_f16||x.op==Op::v_fma_mixhi_f16);
            };
            if(dead_vec_mixpair&&windows&&mix_half(i)&&k+1<insts.size()&&hit(i.dst[0],old.remain)){
                const Inst& h=insts[k+1];
                if(mix_half(h)&&i.op!=h.op&&i.dst[0].enc==h.dst[0].enc&&!leaders.count(h.offset)){
                    bool clean_sources=true;
                    for(const Inst* x:{&i,&h})for(unsigned q=0;q<x->nsrc;++q){
                        const Operand& o=x->src[q];
                        if(o.is_vgpr()&&ranges_overlap(o.enc,std::max<unsigned>(o.width,1),i.dst[0].enc,1))clean_sources=false;
                        for(unsigned j=0;j<count;++j)if((old.remain>>j&1)&&hit(o,1u<<j)&&
                            !old.disjoint.test(reg::exec_lo)&&!old.clean[j].test(reg::exec_lo))clean_sources=false;
                    }
                    if(clean_sources){
                        for(unsigned j=0;j<count;++j)if(hit(i.dst[0],1u<<j)){
                            if(old.cover.test(reg::exec_lo))next.remain&=~(1u<<j);
                            next.clean[j]|=old.same;
                        }
                        used_mixpair=true;
                        if(next.remain&&!push(k+2,next))return false;
                        continue;
                    }
                }
            }
            unsigned read=0;
            auto note_read=[&](const Operand& o){for(unsigned j=0;j<count;++j)if((old.remain>>j&1)&&hit(o,1u<<j))read|=1u<<j;};
            for(unsigned q=0;q<i.nsrc;++q)note_read(i.src[q]);
            for(unsigned q=0;q<i.naddr;++q)note_read(i.addr[q]);
            note_read(i.rsrc);note_read(i.samp);note_read(i.soffset);
            const bool full_interp=windows&&full_interp_pair(k);
            // These scalar-to-vector conversions and add always define
            // a complete result dword; SDWA selecting all 32 output bits
            // has no implicit read of the old destination, even if a
            // selected input is only a byte/word.
            // A complete in-quad DPP destination is also a full new
            // dword. The source may be read cross-lane, but the old
            // destination is not a source unless explicitly named.
            const bool full_dpp=windows&&i.ndst==1&&i.dst[0].is_vgpr()&&i.dst[0].width==1&&
                i.has_dpp&&!i.has_dpp8&&!i.has_sdwa&&i.dpp_ctrl<=0xff&&i.dpp_row_mask==15&&
                i.dpp_bank_mask==15&&i.dpp_bound_ctrl&&(i.op==Op::v_subrev_f32||i.op==Op::v_mov_b32);
            // Ordinary byte-to-f32 conversion defines the whole dword,
            // not just its selected source byte (RDNA2 VOP1). No SDWA,
            // DPP, output selector, or preserved destination is admitted.
            const bool byte_overwrite=dead_vec_byte_overwrite&&windows&&i.ndst==1&&i.dst[0].is_vgpr()&&i.dst[0].width==1&&
                !i.has_sdwa&&!i.has_dpp&&!i.has_dpp8&&!i.opsel&&
                (i.op==Op::v_cvt_f32_ubyte0||i.op==Op::v_cvt_f32_ubyte1);
            const bool full_alu=windows&&i.ndst==1&&i.dst[0].is_vgpr()&&i.dst[0].width==1&&
                !i.has_dpp&&!i.has_dpp8&&!i.opsel&&(!i.has_sdwa||i.sdwa_dst_sel==6)&&
                (i.op==Op::v_cvt_f32_u32||i.op==Op::v_cvt_i32_f32||i.op==Op::v_add_f32||
                 i.op==Op::v_fma_f32||i.op==Op::v_mul_f32||i.op==Op::v_sub_f32||i.op==Op::v_subrev_f32);
            const bool partial=has(name,"mac")||has(name,"writelane")||has(name,"d16")||has(name,"16")||
                has(name,"swap")||has(name,"perm")||(has(name,"interp")&&!full_interp)||
                i.d16||i.opsel||(i.has_sdwa&&!full_alu)||(i.has_dpp&&!full_dpp)||i.has_dpp8||reads_dst(i);
            for(unsigned q=0;q<i.ndst;++q)if(partial)note_read(i.dst[q]);
            const bool lane_local=(i.fmt==gfx10::Fmt::VOP1||i.fmt==gfx10::Fmt::VOP2||
                i.fmt==gfx10::Fmt::VOP3||i.fmt==gfx10::Fmt::VOPC||i.fmt==gfx10::Fmt::EXP||
                (windows&&(i.op==Op::v_fma_mix_f32||i.op==Op::v_fma_mixlo_f16||i.op==Op::v_fma_mixhi_f16))||
                i.fmt==gfx10::Fmt::MUBUF||i.fmt==gfx10::Fmt::MTBUF) &&
                !i.has_dpp&&!i.has_dpp8&&!has(name,"lane")&&!has(name,"swizzle")&&!has(name,"perm")&&!has(name,"interp");
            // Never treat sampled gradients, lane reads, shuffles or
            // other quad/wave observers as ordinary predicated readers.
            if(read&&!lane_local)return false;
            if(read&&!old.disjoint.test(reg::exec_lo))
                for(unsigned j=0;j<count;++j)if((read>>j&1)&&(!windows||!old.clean[j].test(reg::exec_lo)))return false;
            // A full image_sample result is a new sequence of dwords;
            // d16/status variants and any alias with an address source
            // are not used as kills. The native EXEC must cover T.
            const bool full_sample=i.op==Op::image_sample&&!i.d16&&!i.tfe&&!i.lwe&&i.ndst==1&&
                i.dmask&&i.dst[0].width==std::popcount(unsigned(i.dmask));
            if(!partial&&(i.op==Op::v_mov_b32||full_sample||full_interp||full_alu||full_dpp||byte_overwrite)){
                for(unsigned q=0;q<i.ndst;++q)
                    for(unsigned j=0;j<count;++j)if(hit(i.dst[q],1u<<j)){
                        used_byte|=byte_overwrite;
                        if(old.cover.test(reg::exec_lo))next.remain&=~(1u<<j);
                        // A full dword write is exact on every active lane.
                        // Retain all native aliases of this EXEC as windows.
                        if(windows)next.clean[j]|=old.same;
                    }
            }
            if(!next.remain||ends_program(i))continue;
            auto kill=[&](unsigned r,unsigned width){
                if(r>=128)return;
                for(unsigned q=0;q<127;++q)if(maskreg(q)&&ranges_overlap(r,width,q,2)){
                    next.cover.reset(q);next.disjoint.reset(q);
                    if(windows){next.same.reset(q);for(unsigned j=0;j<count;++j)next.clean[j].reset(q);}
                }
            };
            for(unsigned q=0;q<i.ndst;++q) {
                unsigned width=std::max<unsigned>(i.dst[q].width,1);
                if(i.dst[q].enc==reg::vcc_lo||i.dst[q].enc==reg::exec_lo)width=std::max(width,2u);
                kill(i.dst[q].enc,width);
            }
            const bool changes_exec=writes_exec(i);
            if(changes_exec){kill(reg::exec_lo,2);if(windows){next.same.reset();next.same.set(reg::exec_lo);}}
            auto c=[&](const Operand& o){return o.enc==reg::neg_first||
                (o.width==2&&maskreg(o.enc)&&old.cover.test(o.enc));};
            auto z=[&](const Operand& o){return o.enc==reg::zero||
                (o.width==2&&maskreg(o.enc)&&old.disjoint.test(o.enc));};
            auto set=[&](unsigned d,bool a,bool b){if(maskreg(d)){next.cover.set(d,a);next.disjoint.set(d,b);}};
            auto good=[&](unsigned j,const Operand& o){return z(o)||(o.width==2&&maskreg(o.enc)&&old.clean[j].test(o.enc));};
            auto exec_good=[&](unsigned j){return old.disjoint.test(reg::exec_lo)||old.clean[j].test(reg::exec_lo);};
            if(i.ndst==1&&i.dst[0].width==2&&maskreg(i.dst[0].enc)){
                unsigned d=i.dst[0].enc;
                const Operand& a=i.src[0],&b=i.src[1];
                if(i.op==Op::s_mov_b64)set(d,c(a),z(a));
                if(i.op==Op::s_not_b64)set(d,z(a),c(a));
                if(i.op==Op::s_and_b64)set(d,c(a)&&c(b),z(a)||z(b));
                if(i.op==Op::s_or_b64)set(d,c(a)||c(b),z(a)&&z(b));
                if(i.op==Op::s_nor_b64)set(d,z(a)&&z(b),c(a)||c(b));
                if(i.op==Op::s_andn2_b64)set(d,c(a)&&z(b),z(a)||c(b));
                if(i.op==Op::s_orn2_b64)set(d,c(a)||z(b),z(a)&&c(b));
                if(i.op==Op::s_wqm_b64)set(d,c(a),false);
                if(i.op==Op::s_and_saveexec_b64||i.op==Op::s_or_saveexec_b64){
                    const bool ec=old.cover.test(reg::exec_lo),ez=old.disjoint.test(reg::exec_lo);
                    set(d,ec,ez);
                    if(i.op==Op::s_and_saveexec_b64)set(reg::exec_lo,ec&&c(a),ez||z(a));
                    else set(reg::exec_lo,ec||c(a),ez&&z(a));
                }
                if(starts(name,"v_cmp_")&&!i.has_sdwa&&!i.has_dpp&&!i.has_dpp8)
                    set(d,false,old.disjoint.test(reg::exec_lo));
                if(windows){
                    for(unsigned j=0;j<count;++j){
                        bool clean=false;
                        if(i.op==Op::s_mov_b64)clean=good(j,a);
                        if(i.op==Op::s_and_b64)clean=good(j,a)||good(j,b);
                        if(i.op==Op::s_andn2_b64)clean=good(j,a);
                        if(i.op==Op::s_or_b64)clean=good(j,a)&&good(j,b);
                        if(starts(name,"v_cmp_")&&!i.has_sdwa&&!i.has_dpp&&!i.has_dpp8)clean=exec_good(j);
                        if(i.op==Op::s_and_saveexec_b64||i.op==Op::s_or_saveexec_b64){
                            clean=exec_good(j);
                            next.clean[j].set(reg::exec_lo,i.op==Op::s_and_saveexec_b64?
                                exec_good(j)||good(j,a):exec_good(j)&&good(j,a));
                        }
                        next.clean[j].set(d,clean);
                    }
                    // Exact copies are the only new equality we infer. A
                    // move into EXEC names its source as an alias; a move
                    // from EXEC adds that destination until it is written.
                    if(i.op==Op::s_mov_b64&&a.width==2&&maskreg(a.enc)){
                        if(d==reg::exec_lo) {
                            if(old.same.test(a.enc))next.same=old.same;
                            next.same.set(a.enc);next.same.set(reg::exec_lo);
                        } else if(old.same.test(a.enc))next.same.set(d);
                    }
                }
            }
            if(starts(name,"v_cmpx_")&&!i.has_sdwa&&!i.has_dpp&&!i.has_dpp8){
                set(reg::exec_lo,false,old.disjoint.test(reg::exec_lo));
                if(windows)for(unsigned j=0;j<count;++j)next.clean[j].set(reg::exec_lo,exec_good(j));
            }
            if(i.is_branch()){
                D taken=next;
                if(i.op==Op::s_cbranch_execz){taken.cover.reset(reg::exec_lo);taken.disjoint.set(reg::exec_lo);}
                if(!push(index_of(i.target),taken))return false;
            }
            if(i.op!=Op::s_branch){
                if(i.op==Op::s_cbranch_execnz){next.cover.reset(reg::exec_lo);next.disjoint.set(reg::exec_lo);}
                if(!push(k+1,next))return false;
            }
        }
        if(used_byte)++dead_vec_byte_sites;
        if(used_mixpair)++dead_vec_mixpair_sites;
        return true;
    }
    unsigned prove_dead_descriptor_vector_copy() {
        if(!dead_vec_copy||wave||W!=64||g.stage!=HwStage::PS||in->ndst!=1||
            !in->dst[0].is_vgpr()||in->has_sdwa||in->has_dpp||in->has_dpp8||
            in->omod||in->clamp||in->opsel)return false;
        unsigned n=0,r=reg::none;
        if(in->op==Op::v_mov_b32&&in->nsrc==1){n=1;r=in->src[0].enc;}
        if(in->op==Op::v_lshrrev_b64&&in->nsrc==2&&in->src[0].is_const()&&
            in->src[0].const_bits()==0){n=2;r=in->src[1].enc;}
        if(!n||r+n>106||in->dst[0].width!=n||in->dst[0].enc+n>512)return false;
        bool opaque=false;
        for(unsigned q=0;q<n;++q)opaque|=st.s[r+q].v==View::Desc||st.s[r+q].v==View::DescBits||
            st.s[r+q].v==View::Conflict||st.s[r+q].v==View::Ptr||st.s[r+q].v==View::Undef||
            partial_reg(st,r+q)||st.s[r+q].dc;
        if(!opaque)return false;
        for(unsigned q=0;q<n;++q){
            unsigned v=in->dst[0].enc-256+q;
            if(!spill_base.empty()&&spill_base[v]>=0)return false;
            if(vpc.count(v)||half.count(v))return false;
        }
        if(!dead_vector_lanes(in->dst[0].enc,n)){
            if(!dead_vec_windows||!dead_vector_lanes(in->dst[0].enc,n,true))return 0;
            ++dead_vec_window_sites;
            if(getenv("XS_FACTS"))fprintf(stderr,"dead vector overwrite window +%x\n",in->offset);
        }
        return n;
    }
    bool dead_descriptor_vector_copy() {
        const unsigned n=dead_vec_proven;
        if(!n)return false;
        // A value in an unobservable lane is immaterial. This explicit
        // write establishes the ordinary IR's definition on the path;
        // all lanes where it can be seen retain their exact native data.
        for(unsigned q=0;q<n;++q)L(Opc::Copy,Val::v(in->dst[0].enc-256+q),Val::imm(0));
        ++dead_vec_sites;
        if(getenv("XS_FACTS"))fprintf(stderr,"dead vector descriptor copy +%x %u words\n",in->offset,n);
        return true;
    }
    void lower_inst_() {
        const char* n = gfx10::name(in->op);
        guard = exec();
        dpp_val = Val{};
        if (width_select != SIZE_MAX && in_index == width_select + 2) {
            // The per-lane vector move has consumed its width. After the waterfall,
            // a native SGPR holds only the last subgroup's result.
            st.s[insts[width_select].dst[0].enc] = {View::Conflict, -1};
            width_select = SIZE_MAX;
        }
        if (width_select != SIZE_MAX && in_index <= width_select && width_select-in_index < 9) {
            if (in_index == width_select) {
                S(Opc::Copy, def32(in->dst[0]), heap_width);
            } else if (in->op == Op::s_cmp_eq_i32) {
                scc_set(Opc::CmpEq, heap_width, Val::imm(0));
            } else if (in->op != Op::s_waitcnt) {
                st.s[in->dst[0].enc] = {View::Conflict, -1};
                st.scc_known = false;
            }
            return;
        }
        // the first half of an interpolation leaves a register that nothing may read until the second half
        if (!half16.empty() && in->op != Op::v_interp_p1ll_f16 && in->op != Op::v_interp_p2_f16 && in->op != Op::v_interp_mov_f32)  // (mov: no register)
            for (int k = 0; k < in->nsrc; k++)
                for (uint32_t w = 0; w < in->src[k].width; w++)
                    if (in->src[k].is_vgpr() && half16.count(in->src[k].enc - 256 + w)) refuse(sfmt("register read between the halves of a 16-bit interpolation (+%#x)", in->offset));
        if (!half.empty() && in->op != Op::v_interp_p1_f32 && in->op != Op::v_interp_p2_f32 && in->op != Op::v_interp_mov_f32) {  // (mov: P0/P10/P20, no register)
            for (int k = 0; k < in->nsrc; k++)
                for (uint32_t w = 0; w < in->src[k].width; w++)
                    if (in->src[k].is_vgpr() && half.count(in->src[k].enc - 256 + w)) refuse(sfmt("register read between the halves of an interpolation (+%#x)", in->offset));
            for (int k = 0; k < in->naddr; k++)
                if (half.count(in->addr[k].enc - 256)) refuse(sfmt("register read between the halves of an interpolation (+%#x)", in->offset));
        }
        if (in->op == Op::unknown || in->op == Op::data_word) refuse(sfmt("unknown opcode (word %#010x at +%#x)", in->raw[0], in->offset));
        if (!light_actions.empty()) {
            auto it = light_actions.find(in_index);
            if (it != light_actions.end()) {
                const auto action = it->second;
                if (action.step == LightStep::Reduce) {
                    S(Opc::LightReduce, def32(in->dst[0]), use32(in->src[0])).imm = action.value;
                } else if (action.step == LightStep::Identity) {
                    S(Opc::Copy, def32(in->dst[0]), Val::imm(action.value));
                } else if (action.step == LightStep::Broadcast) {
                    S(Opc::Copy, def32(in->dst[0]), use32(in->src[0]));
                }
                return;
            }
        }
        if (in->op == Op::v_readlane_b32 && in_index > full_restore && full_values.count(in->src[0].enc)) {
            S(Opc::Copy, def32(in->dst[0]), Val::imm(full_values.at(in->src[0].enc)));
            return;
        }
        if (in_index < full_restore && !full_float_results.empty()) {
            auto bits = full_float_results.find(in_index);
            if (bits != full_float_results.end()) {
                L(Opc::Copy, def32(in->dst[0]), Val::imm(bits->second));
                return;
            }
        }
        if (pc_scalar_read() || pc_scalar_load()) return;
        if (!vpc.empty()) vpc_check();
        pc_scalar_capture();
        if (vpc_add() || vpc_add_high()) return;
        const bool pc_vcc = interleaved_spill && !wave && W==64 &&
            (g.stage==HwStage::CS || g.stage==HwStage::MS);
        if (in->op == Op::s_mov_b64 && (in->src[0].enc <= 104 || (pc_vcc && in->src[0].enc==reg::vcc_lo)) &&
            st.s[in->src[0].enc].v == View::PcLow) {
            unsigned src = in->src[0].enc, dst = in->dst[0].enc;
            if (dst > 104 || st.s[src+1].v != View::PcHigh) refuse("s_getpc_b64 copied to an unsupported register pair");
            RegView lo = st.s[src], hi = st.s[src+1];
            set_data(dst); set_data(dst+1);
            st.s[dst] = lo; st.s[dst+1] = hi;
            return;
        }
        if (in->op == Op::s_mov_b32 && in->src[0].enc <= 105 && in->dst[0].enc <= 105) {
            const RegView word = st.s[in->src[0].enc];
            if (word.v == View::PcLow || word.v == View::PcHigh) {
                const uint32_t dst = in->dst[0].enc;
                set_data(dst);
                st.s[dst] = word;
                return;
            }
        }
        if (in->op == Op::s_add_u32) {
            for (int k = 0; k < 2; ++k) {
                unsigned r = in->src[k].enc, dst = in->dst[0].enc;
                if ((r > 105 && !(pc_vcc && r==reg::vcc_lo)) || st.s[r].v != View::PcLow) continue;
                uint32_t delta;
                if ((dst > 105 && !(pc_vcc && dst==reg::vcc_lo)) || !known_value(in->src[1-k], delta) ||
                    uint64_t(st.s[r].value) + delta >= g.code.size())
                    refuse("s_getpc_b64 arithmetic outside the program or with a variable displacement");
                RegView lo = st.s[r];
                lo.value += delta;
                set_data(dst); st.s[dst] = lo;
                // Shader storage is allocated inside one 32-bit graphics window.
                // Positive movement between two words of the program cannot carry.
                scc_set(Opc::CmpNe, Val::imm(0), Val::imm(0));
                return;
            }
        }
        // The high half of that sum (translator 52): s_addc_u32 hi, hi, 0 with SCC known to be 0 (the low add above
        // sets it so) is hi itself, and 0 + hi + 0 cannot carry.
        if (in->op == Op::s_addc_u32 && in->dst[0].enc <= 105 && st.scc_val == 0) {
            for (int k = 0; k < 2; ++k) {
                const unsigned r = in->src[k].enc;
                if (r > 105 || st.s[r].v != View::PcHigh || !is_zero(in->src[1 - k])) continue;
                const RegView hi = st.s[r];
                set_data(in->dst[0].enc);
                st.s[in->dst[0].enc] = hi;
                scc_set(Opc::CmpNe, Val::imm(0), Val::imm(0));
                return;
            }
        }
        if (spill_move()) return;
        if (!vtag.empty() && vertex_index_inst()) return;
        if (in->fmt == gfx10::Fmt::VINTRP) return interp();
        if (in->fmt == gfx10::Fmt::EXP) return export_();
        if ((in->op == Op::s_add_u32 || in == heap_sum_high) && heap_address_add()) return;
        if ((in->op == Op::s_xor_b32 || in->op == Op::s_xor_b64) && descriptor_xor_swap()) return;
        if (descriptor_edit()) return;
        if (dead_descriptor_vector_copy()) return;
        lower_op();
    }
    void lower_op() {
        const char* n = gfx10::name(in->op);
        switch (in->op) {
            case Op::s_getpc_b64: {
                uint32_t d = in->dst[0].enc, next = in->offset + 4;
                if (auto it = original_pc.find(in->offset); it != original_pc.end()) next = it->second + 4;
                // Native code can park the same opaque two-word PC in VCC.
                // Only the lane spill-retry's exact pointer operations can
                // consume it; numeric or mask reads remain refused.
                if (d > 104 && !(interleaved_spill && !wave && W==64 && d==reg::vcc_lo &&
                    (g.stage==HwStage::CS || g.stage==HwStage::MS)))
                    refuse("s_getpc_b64 destination outside ordinary SGPR pairs");
                set_data(d); set_data(d+1);
                st.s[d].v = View::PcLow; st.s[d].value = next; st.s[d].idx = next;
                st.s[d+1].v = View::PcHigh; st.s[d+1].idx = next;
                return;
            }
            case Op::s_swappc_b64:
                if (g.stage == HwStage::VS && g.uses_fetch_shader && in->src[0].enc == g.fetch_reg) return stage_inputs_after_fetch();
                if (g.offline_gfx && g.stage == HwStage::VS && !g.fetch_code.empty() && in->src[0].enc <= 104 &&
                    st.s[in->src[0].enc].v == View::Ptr && st.s[in->src[0].enc].res == kFetchReturn)
                    return inline_fetch();
                refuse("s_swappc_b64 that is not the call of the vertex fetch routine");
            // nothing to do on the host: scheduling, cache hints, the hash words at the start
            case Op::s_waitcnt_vmcnt: case Op::s_waitcnt_expcnt: case Op::s_waitcnt_lgkmcnt: case Op::s_sleep: case Op::s_wakeup:
            case Op::s_icache_inv: case Op::s_version: case Op::s_incperflevel: case Op::s_decperflevel: case Op::s_ttracedata:
            case Op::s_ttracedata_imm: case Op::buffer_gl0_inv: case Op::buffer_gl1_inv: case Op::s_gl1_inv: case Op::s_dcache_inv:
            case Op::s_nop: case Op::v_nop: case Op::s_waitcnt: case Op::s_waitcnt_vscnt: case Op::s_inst_prefetch: case Op::s_clause:
            case Op::v_nop_xbox_data: case Op::s_setprio: case Op::s_waitcnt_depctr: case Op::s_code_end:
                return;
            case Op::s_endpgm: S(Opc::End, Val{}); return;
            case Op::s_round_mode: set_round((uint8_t)(in->imm & 0xf), false); return;
            case Op::s_denorm_mode:
                // the denormal modes: the host keeps the program's own (one per shader); a change is refused
                if (((uint32_t)in->imm & 0xf) != (g.float_mode >> 4 & 0xf)) refuse(sfmt("s_denorm_mode %#x (the float mode has %#x)", (uint32_t)in->imm & 0xf, g.float_mode >> 4 & 0xf));
                return;
            case Op::s_sendmsg: {
                // mesh stage: GS_ALLOC_REQ (message 9) with M0 = vertices | primitives << 12
                if (g.stage != HwStage::MS || ((uint32_t)in->imm & 0xf) != 9) refuse(sfmt("s_sendmsg %#x", (uint32_t)in->imm));
                S(Opc::MeshCounts, Val{}, Val::s(reg::m0));
                return;
            }
            case Op::s_barrier: S(Opc::Barrier, Val{}); return;
            // ---- scalar ----
            case Op::s_mov_b32: {
                const Operand& s = in->src[0];
                const Operand& d = in->dst[0];
                // (lane model: also out of and into VCC, which holds the upper half of a descriptor copied into
                // s[104:107]; translator 21)
                bool vcc_d = d.enc == reg::vcc_lo || d.enc == reg::vcc_hi;
                if ((s.enc <= 105 || desc_in_vcc(s.enc)) && (d.enc <= 105 || vcc_d) && (st.s[s.enc].v == View::Ptr || st.s[s.enc].v == View::Desc)) {
                    if (st.s[d.enc].v == View::MaskHi && d.enc > 0 && st.s[d.enc - 1].v == View::MaskLo) st.s[d.enc - 1] = {View::Conflict, -1};
                    st.s[d.enc] = st.s[s.enc];  // a pointer or descriptor word moves; it has no host value
                    return;
                }
                // a value computed from descriptor words (descriptor_edit) moves as such: into a descriptor register it is
                // that descriptor's word again (the ACO cook builds a structured view's raw form in other registers), as
                // data it is read through its exact bits; its host value (if the edit had one) moves with it
                if ((s.enc <= 105 || desc_in_vcc(s.enc)) && (d.enc <= 105 || vcc_d) && st.s[s.enc].v == View::DescBits) {
                    if (st.s[d.enc].v == View::MaskHi && d.enc > 0 && st.s[d.enc - 1].v == View::MaskLo) st.s[d.enc - 1] = {View::Conflict, -1};
                    if (st.s[s.enc].fmask) S(Opc::Copy, Val::s(d.enc), Val::s(s.enc));
                    st.s[d.enc] = st.s[s.enc];
                    return;
                }
                // an offline program's user dword that no record describes moves as what it is (the ACO cook copies the
                // descriptor heap's base before loading through it): res names the user dword it came from
                if (g.offline && s.enc <= 105 && d.enc <= 105 && st.s[s.enc].v == View::Undef && user_dword_of(s.enc) >= 0) {
                    st.s[d.enc] = {View::Undef, (int16_t)user_dword_of(s.enc)};
                    return;
                }
                if (d.enc == reg::null) return;
                if (d.enc == reg::m0 && g.stage == HwStage::MS) {
                    // mesh stage: M0 carries the output counts to s_sendmsg
                    S(Opc::Copy, Val::s(reg::m0), use32(s));
                    return;
                }
                // pixel stage: M0 gets the pointer the interpolation instructions use; no host value
                if (d.enc == reg::m0 && g.stage == HwStage::PS && s.enc <= 105 && st.s[s.enc].v == View::Ptr) return;
                // pixel stage: M0 saved (the attribute pointer; a later s_mov_b32 m0 puts it back)
                if (s.enc == reg::m0 && g.stage == HwStage::PS && d.enc <= 105) {
                    st.s[d.enc] = {View::Ptr, -1};
                    return;
                }
                // a number parked in VCC (vcc_data)
                // In wave32, SCC supplies a scalar 0 or 1 to either VCC word.
                const bool save_scc_word = !wave && W == 32 && g.stage == HwStage::PS && s.enc == reg::scc &&
                                           (d.enc == reg::vcc_lo || d.enc == reg::vcc_hi);
                if (vcc_number(d, 1) || save_scc_word) {
                    Val value = use32(s);
                    S(Opc::Copy, def32(d), value);
                    return;
                }
                // a constant into VCC (lane model): a number with a known value, as the title's compiler parks immediate
                // sampler words in s[104:107]. Keep the old wave32 mask path for inline operands and uniform masks.
                // Nonuniform literals still supply their exact lane bits if VCC is read as a mask (vcc_bit).
                const bool wave32_mask_move = W == 32 && d.enc == reg::vcc_lo && (s.enc != reg::literal || uniform_mask(s, false));
                if (!wave && (d.enc == reg::vcc_lo || d.enc == reg::vcc_hi) && s.is_const() && !wave32_mask_move) {
                    S(Opc::Copy, def32(d), Val::imm(s.const_bits()));
                    set_known(d, s.const_bits());
                    return;
                }
                // in a wave32 program a lane mask is one register and moves with s_mov_b32
                if (!wave && W == 32 && (is_mask(s) || d.enc == reg::exec_lo || d.enc == reg::vcc_lo)) {
                    Val a = mask_bit(s);
                    S(Opc::BCopy, def_mask_bit(d), a);
                    return;
                }
                if (!wave && (d.enc == reg::exec_lo || d.enc == reg::exec_hi || d.enc == reg::vcc_lo || d.enc == reg::vcc_hi))
                    cross_lane("EXEC or VCC written with a number");
                uint32_t kv = 0;
                bool k = known_value(s, kv);
                if (guarded_validity && s.enc == reg::scc && st.scc_known && st.scc_val >= 0 && !partial_reg(st, kScc)) {
                    k = true;
                    kv = uint32_t(st.scc_val);
                }
                bool uni = W == 32 && uniform_mask(s, false);
                Val a = use32(s);
                S(Opc::Copy, def32(d), a);
                if (k) set_known(d, kv);
                if (uni) set_umask(d);  // 0, -1 or a uniform mask: a number and a lane mask
                if (s.enc <= 105 && d.enc <= 105 && st.s[s.enc].v == View::Data && st.s[s.enc].idx == -2) {
                    st.s[d.enc].idx = -2;
                    st.s[d.enc].res = st.s[s.enc].res;
                }
                return;
            }
            case Op::s_movk_i32:
                S(Opc::Copy, def32(in->dst[0]), Val::imm((uint32_t)in->imm));
                set_known(in->dst[0], (uint32_t)in->imm);
                return;
            case Op::s_brev_b32: {
                uint32_t kv = 0;
                bool k = known_value(in->src[0], kv);
                Val a = use32(in->src[0]);
                S(Opc::BitRev, def32(in->dst[0]), a);
                if (k) {
                    uint32_t r = 0;
                    for (int b = 0; b < 32; b++) r |= (kv >> b & 1u) << (31 - b);
                    set_known(in->dst[0], r);
                }
                return;
            }
            case Op::s_setreg_imm32_b32: {
                // hardware registers: the scratch base (no scratch is modelled: a program that uses scratch is refused
                // where it accesses it), and MODE bits that keep the program's own float mode (rounding to nearest)
                uint32_t v = (uint16_t)in->imm, id = v & 0x3f, off = v >> 6 & 0x1f, size = (v >> 11 & 0x1f) + 1;
                uint32_t val = in->src[0].const_bits();
                if (id == 20 || id == 21) return;
                if (id == 1) {
                    // the rounding modes (bits 0..3) are followed (set_round); every other MODE bit must keep the
                    // program's own value (the denormal modes: the host keeps one per shader)
                    uint32_t mask = size >= 32 ? 0xffffffffu : ((1u << size) - 1u) << off;
                    uint32_t v2 = val << off;
                    uint32_t mode = g.float_mode | (g.dx10_clamp ? 0x100u : 0) | (g.ieee_mode ? 0x200u : 0);
                    if (!g.offline && (mask & 0x300u)) refuse("s_setreg on IEEE or DX10 mode without a state packet");
                    if ((v2 & mask & ~0xfu) != (mode & mask & ~0xfu))
                        refuse(sfmt("s_setreg_imm32_b32 changes the float mode (MODE bits %u..%u to %#x)", off, off + size - 1, val));
                    if (mask & 0xf) set_round((uint8_t)(((st.round == 0xff ? 0 : st.round) & ~mask & 0xf) | (v2 & mask & 0xf)), st.round == 0xff && (mask & 0xf) != 0xf);
                    return;
                }
                refuse(sfmt("s_setreg_imm32_b32 of hardware register %u", id));
            }
            case Op::s_wqm_b64: case Op::s_wqm_b32: {
                if ((in->op == Op::s_wqm_b64) != (W == 64))
                    refuse(std::string(n) + " on a partial or oversized wave mask");
                // whole quad mode: every lane of a quad with at least one lane set. Quad model: any lane of the quad.
                if (!f.quad) refuse("s_wqm outside the quad model");
                Val a = mask_bit(in->src[0]);
                Val b = btmp();
                S(Opc::QuadAny, b, a);
                S(Opc::BCopy, def_mask_bit(in->dst[0]), b);
                mask_result_scc(light_restores.empty() ? b : any_bit(b));
                return;
            }
            case Op::s_bitset1_b32: {
                // descriptor bits set in the high dword of a root descriptor's address (bit 20: stride 16 of the
                // buffer descriptor the code builds around it): still that address, no host value
                if (in->dst[0].enc <= 105 && st.s[in->dst[0].enc].v == View::Ptr && in->src[0].is_const()) {
                    st.s[in->dst[0].enc].ptr_edited = true;   // (translator 132: no longer the address word)
                    return;
                }
                Val b = use32(in->src[0]), d0 = use32(in->dst[0]);
                Val t = tmp(), t2 = tmp();
                S(Opc::Shl, t, Val::imm(1), b);
                S(Opc::Or, t2, d0, t);
                S(Opc::Copy, def32(in->dst[0]), t2);
                return;
            }
            case Op::s_ff1_i32_b32: S(Opc::FindLsb, def32(in->dst[0]), use32(in->src[0])); return;
            case Op::s_ff1_i32_b64: {
                // first set bit of 64 (-1 if none); of a lane mask only in the wave model (use32 refuses otherwise)
                Val lo = use32(in->src[0], 0), hi = use32(in->src[0], 1);
                Val fl = tmp(), fh = tmp(), fh32 = tmp(), nz = btmp(), r = tmp();
                S(Opc::FindLsb, fl, lo);
                S(Opc::FindLsb, fh, hi);
                S(Opc::Or, fh32, fh, Val::imm(32));  // 32 + index; 0xffffffff stays
                S(Opc::CmpNe, nz, lo, Val::imm(0));
                S(Opc::Select, r, fl, fh32, nz);
                S(Opc::Copy, def32(in->dst[0]), r);
                return;
            }
            case Op::s_andn2_wrexec_b64: case Op::s_andn1_wrexec_b64: case Op::s_andn2_wrexec_b32: case Op::s_andn1_wrexec_b32: {
                // andn2: D = S0 & ~EXEC; andn1: D = ~S0 & EXEC; then EXEC = D, SCC = D != 0
                bool n2 = in->op == Op::s_andn2_wrexec_b64 || in->op == Op::s_andn2_wrexec_b32;
                const Operand &d = in->dst[0], &a = in->src[0];
                if (!wave) {
                    Val x = mask_bit(a), t = btmp();
                    if (n2) S(Opc::BAndNot, t, x, exec());
                    else S(Opc::BAndNot, t, exec(), x);
                    S(Opc::BCopy, exec(), t);
                    S(Opc::BCopy, def_mask_bit(d), t);
                } else {
                    for (uint32_t i = 0; i < W / 32; i++) {
                        Val x = use32(a, i), e = Val::s(reg::exec_lo + i), nx = tmp(), r = tmp();
                        S(Opc::Not, nx, n2 ? e : x);
                        S(Opc::And, r, n2 ? x : e, nx);
                        S(Opc::Copy, e, r);
                        S(Opc::Copy, def32(d, i), r);
                    }
                    invalidate_mask_high(d);
                }
                exec_nonzero_to_scc();
                return;
            }
            case Op::s_cmpk_eq_u32: case Op::s_cmpk_lg_u32: case Op::s_cmpk_gt_u32: case Op::s_cmpk_ge_u32: case Op::s_cmpk_lt_u32:
            case Op::s_cmpk_le_u32: case Op::s_cmpk_eq_i32: case Op::s_cmpk_lg_i32: case Op::s_cmpk_gt_i32: case Op::s_cmpk_ge_i32:
            case Op::s_cmpk_lt_i32: case Op::s_cmpk_le_i32: {
                // the immediate is zero-extended for the unsigned and sign-extended for the signed compares
                const char* nm = gfx10::name(in->op);
                bool sgn = has(nm, "_i32");
                uint32_t k = sgn ? (uint32_t)(int32_t)(int16_t)in->imm : (uint32_t)(uint16_t)in->imm;
                std::string cc(nm + 7, 2);
                Opc op = cc == "eq" ? Opc::CmpEq : cc == "lg" ? Opc::CmpNe : cc == "gt" ? (sgn ? Opc::CmpGtS : Opc::CmpGtU)
                         : cc == "ge" ? (sgn ? Opc::CmpGeS : Opc::CmpGeU) : cc == "lt" ? (sgn ? Opc::CmpLtS : Opc::CmpLtU)
                                      : (sgn ? Opc::CmpLeS : Opc::CmpLeU);
                scc_set(op, use32(in->dst[0]), Val::imm(k));
                return;
            }
            case Op::s_addk_i32: {
                Val d0 = use32(in->dst[0]);
                Val t = tmp();
                S(Opc::Add, t, d0, Val::imm((uint32_t)in->imm));
                Val old = tmp();
                S(Opc::Copy, old, d0);
                S(Opc::Copy, def32(in->dst[0]), t);
                scc_overflow(old, Val::imm((uint32_t)in->imm), t, false);
                return;
            }
            case Op::s_mov_b64: {
                if (wave32_mask_pair_move(st)) {
                    // RDNA 2 SALU moves both dwords. Wave32 only changes the width of each VALU
                    // predicate. The neighboring SGPR can hold a separate predicate or scalar data.
                    const unsigned d = in->dst[0].enc, a = in->src[0].enc;
                    if (d != a) {
                        // Read the overlapping source word before its destination is overwritten.
                        const unsigned first = d == a + 1 ? 1 : 0;
                        spill_copy(d + first, a + first, false, false);
                        spill_copy(d + (first ^ 1), a + (first ^ 1), false, false);
                    }
                    return;
                }
                // (VCC: a constant other than 0 / -1, a literal without its sign bit: the title's immediate sampler words)
                // The wave model already writes the same two numeric dwords. Keep their constant
                // facts as well, so a later sampler read can use the existing static binding path.
                bool vcc_const = in->dst[0].enc == reg::vcc_lo &&
                                 ((in->src[0].enc == reg::literal && !(in->src[0].lit >> 31) && in->src[0].lit) ||
                                  (in->src[0].enc >= reg::int_first && in->src[0].enc <= reg::int_last));
                if (in->src[0].is_const() && (in->dst[0].enc <= 104 || vcc_const)) {
                    uint32_t lo = in->src[0].const_bits();
                    // lane model: 0 or -1 is a lane mask (no lane, every lane); in the wave model masks are dwords anyway
                    bool whole = !wave && (lo == 0 || in->src[0].enc == reg::neg_first);
                    // Both dwords are numbers even in wave32. Treating this as a 32-bit mask
                    // move leaves stale data or a descriptor view in the high SGPR.
                    if (whole) {
                        uint32_t k = lo == 0 ? 0 : 0xffffffffu;
                        S(Opc::Copy, def32(in->dst[0], 0), Val::imm(k));
                        S(Opc::Copy, def32(in->dst[0], 1), Val::imm(k));
                        Operand hi = in->dst[0];
                        hi.enc++;
                        set_known(in->dst[0], k), set_known(hi, k);
                        set_umask(in->dst[0]);
                        if (W == 32) set_umask(hi);
                        return;
                    }
                    Val a0 = use32(in->src[0], 0), a1 = use32(in->src[0], 1);
                    S(Opc::Copy, def32(in->dst[0], 0), a0);
                    S(Opc::Copy, def32(in->dst[0], 1), a1);
                    set_known(in->dst[0], a0.n);
                    Operand hi = in->dst[0];
                    hi.enc++;
                    set_known(hi, a1.n);
                    return;
                }
                // A pair that is no lane mask moves dword by dword with its views (spill_copy): a pointer pair (the spill
                // table's address, a root descriptor's), two words of a descriptor (the title copies buffer descriptors
                // into s[104:107], whose upper half is VCC: lane model only, where VCC's views are tracked), a word and
                // a number computed from it. Before translator 21 only pairs whose low dword was a pointer or descriptor
                // word moved, without the value of a data dword above it; any other mix was taken for a lane mask and
                // refused. A known-constant or number pair keeps the paths below (known values, uniform masks).
                {
                    const Operand &d = in->dst[0], &a = in->src[0];
                    auto pair_reg = [](const Operand& o) { return o.enc <= 104 || o.enc == reg::vcc_lo; };
                    if (pair_reg(d) && pair_reg(a)) {
                        const RegView &v0 = st.s[a.enc], &v1 = st.s[a.enc + 1];
                        bool no_mask = !mask_view(v0.v) && !mask_view(v1.v) && !umask_in(st, a.enc);
                        bool numbers2 = v0.v == View::Data && v1.v == View::Data;
                        bool views = v0.v == View::Ptr || v0.v == View::Desc || v1.v == View::Desc || v0.v == View::DescBits || v1.v == View::DescBits;
                        if (no_mask && !numbers2 && (views || !wave)) {
                            if (d.enc == a.enc) return;
                            // through temporaries: the pairs may overlap (s[11:12] <- s[10:11])
                            RegView k0 = v0, k1 = v1;
                            Val t0, t1;
                            if (k0.v == View::Data || k0.v == View::DescBits) t0 = tmp(), S(Opc::Copy, t0, Val::s(a.enc));
                            if (k1.v == View::Data || k1.v == View::DescBits) t1 = tmp(), S(Opc::Copy, t1, Val::s(a.enc + 1));
                            for (int i = 0; i < 2; i++) {
                                uint32_t r = d.enc + i;
                                RegView k = i ? k1 : k0;
                                // overwriting the high half of another mask ends that mask (set_data)
                                if (i == 0 && st.s[r].v == View::MaskHi && r > 0 && st.s[r - 1].v == View::MaskLo) st.s[r - 1] = {View::Conflict, -1};
                                if (k.v == View::Data && k.umask) k.umask = 0;
                                if (k.v == View::Undef && k.res == -1) k.res = (int16_t)(g.offline && a.enc + i <= 105 && user_dword_of(a.enc + i) >= 0 ? user_dword_of(a.enc + i) : -2);
                                st.s[r] = k;
                                if (k.v == View::Data || k.v == View::DescBits) S(Opc::Copy, Val::s(r), i ? t1 : t0);
                            }
                            return;
                        }
                    }
                }
                // lane model: a pair of numbers (two dwords the code moves together, e.g. loaded constants it parks in
                // other registers) moves as numbers; used as a lane mask later it is refused there
                // Wave32 compute also parks two ordinary dwords in VCC and copies them back.
                // A later mask use still has to prove the lane bit.
                const bool numeric_vcc = W == 64 || g.stage == HwStage::CS;
                const auto number_pair = [numeric_vcc](const Operand& o) {
                    return o.enc <= 104 || (numeric_vcc && o.enc == reg::vcc_lo);
                };
                const uint32_t src = in->src[0].enc;
                // In the wave model the title also parks a root heap base in
                // another SGPR pair. A preceding register-offset heap load
                // corroborates the root dword; the high word is provably zero.
                // Preserve exactly those facts through the pair move. Without
                // them a later eight-word image load becomes a raw address
                // read, leaving numerical words in place of a descriptor.
                const bool wave_heap_pair = wave && g.offline && src <= 104 && in->dst[0].enc <= 104 &&
                    st.s[src].v == View::Data && st.s[src].idx == -2 && st.s[src].res >= 0 &&
                    direct_heap_bases.test(st.s[src].res) && st.s[src + 1].v == View::Data &&
                    st.s[src + 1].known && st.s[src + 1].value == 0 && !partial_reg(st, src) &&
                    !partial_reg(st, src + 1);
                bool numbers = (!wave || wave_heap_pair) && number_pair(in->dst[0]) && number_pair(in->src[0]) &&
                               st.s[src].v == View::Data && st.s[src + 1].v == View::Data && !umask_at(src);
                if (numbers) {
                    RegView k0 = st.s[in->src[0].enc], k1 = st.s[in->src[0].enc + 1];
                    Val a0 = use32(in->src[0], 0), a1 = use32(in->src[0], 1), t0 = tmp(), t1 = tmp();
                    S(Opc::Copy, t0, a0);
                    S(Opc::Copy, t1, a1);
                    S(Opc::Copy, def32(in->dst[0], 0), t0);
                    S(Opc::Copy, def32(in->dst[0], 1), t1);
                    Operand hi = in->dst[0];
                    hi.enc++;
                    if (k0.known) set_known(in->dst[0], k0.value);
                    if (k1.known) set_known(hi, k1.value);
                    if (k0.idx == -2) st.s[in->dst[0].enc].idx = -2, st.s[in->dst[0].enc].res = k0.res;
                    if (k1.idx == -2) st.s[hi.enc].idx = -2, st.s[hi.enc].res = k1.res;
                } else if (!wave && W == 64 && in->dst[0].enc <= 104 && in->src[0].enc <= 104 && umask_at(in->src[0].enc)) {
                    Val a0 = use32(in->src[0], 0), a1 = use32(in->src[0], 1), t0 = tmp(), t1 = tmp();
                    S(Opc::Copy, t0, a0);
                    S(Opc::Copy, t1, a1);
                    S(Opc::Copy, def32(in->dst[0], 0), t0);
                    S(Opc::Copy, def32(in->dst[0], 1), t1);
                    set_umask(in->dst[0]);
                } else if (!wave) {
                    Val a = mask_bit(in->src[0]);
                    S(Opc::BCopy, def_mask_bit(in->dst[0]), a);
                } else {
                    Val a0 = use32(in->src[0], 0), a1 = use32(in->src[0], 1);
                    Val t0 = tmp(), t1 = tmp();
                    S(Opc::Copy, t0, a0);
                    S(Opc::Copy, t1, a1);
                    S(Opc::Copy, def32(in->dst[0], 0), t0);
                    S(Opc::Copy, def32(in->dst[0], 1), t1);
                }
                return;
            }
            case Op::s_and_b64: mask_op(Opc::BAnd, Opc::And); return;
            case Op::s_or_b64: mask_op(Opc::BOr, Opc::Or); return;
            case Op::s_xor_b64: mask_op(Opc::BXor, Opc::Xor); return;
            case Op::s_andn2_b64: mask_op(Opc::BAndNot, Opc::BAndNot); return;
            case Op::s_orn2_b64: mask_op(Opc::BOrNot, Opc::BOrNot); return;
            case Op::s_nand_b64: mask_op(Opc::BAnd, Opc::And, true); return;
            case Op::s_nor_b64: mask_op(Opc::BOr, Opc::Or, true); return;
            case Op::s_xnor_b64: mask_op(Opc::BXor, Opc::Xor, true); return;
            case Op::s_and_saveexec_b64: case Op::s_and_saveexec_b32: saveexec(0); return;
            case Op::s_or_saveexec_b64: case Op::s_or_saveexec_b32: saveexec(1); return;
            case Op::s_andn2_saveexec_b64: case Op::s_andn2_saveexec_b32: saveexec(2); return;
            case Op::s_xor_saveexec_b64: case Op::s_xor_saveexec_b32: saveexec(3); return;
            case Op::s_orn2_saveexec_b64: case Op::s_orn2_saveexec_b32: saveexec(4); return;
            case Op::s_nand_saveexec_b64: case Op::s_nand_saveexec_b32: saveexec(5); return;
            case Op::s_nor_saveexec_b64: case Op::s_nor_saveexec_b32: saveexec(6); return;
            case Op::s_xnor_saveexec_b64: case Op::s_xnor_saveexec_b32: saveexec(7); return;
            case Op::s_andn1_saveexec_b64: case Op::s_andn1_saveexec_b32: saveexec(8); return;
            case Op::s_orn1_saveexec_b64: case Op::s_orn1_saveexec_b32: saveexec(9); return;
            case Op::s_cselect_b64: {
                Val c = use_scc();
                // 64 lanes, a choice between 0, -1 and uniform masks into a register pair: a uniform mask (number and
                // lane bit; tests/gfx/umask)
                if (!wave && W == 64 && in->dst[0].enc <= 104 && uniform_mask(in->src[0], true) && uniform_mask(in->src[1], true)) {
                    Val t[2];
                    for (int i = 0; i < 2; i++) {
                        Val a = use32(in->src[0], i), b = use32(in->src[1], i);
                        t[i] = tmp();
                        S(Opc::Select, t[i], a, b, c);
                    }
                    for (int i = 0; i < 2; i++) S(Opc::Copy, def32(in->dst[0], i), t[i]);
                    set_umask(in->dst[0]);
                    return;
                }
                if (!wave && !number64(in->src[0], in->src[1], in->dst[0])) {
                    Val a = mask_bit(in->src[0]), b = mask_bit(in->src[1]);
                    int8_t known = st.scc_val;
                    S(Opc::BSelect, def_mask_bit(in->dst[0]), a, b, c);
                    // SCC known from constants and the chosen operand the empty mask: the mask is known empty
                    const Operand& pick = known == 1 ? in->src[0] : in->src[1];
                    if (known >= 0 && pick.enc == reg::zero && in->dst[0].enc <= 104) st.s[in->dst[0].enc].known = true, st.s[in->dst[0].enc].value = 0;
                } else {
                    for (int i = 0; i < 2; i++) {
                        Val a = use32(in->src[0], i), b = use32(in->src[1], i);
                        Val t = tmp();
                        S(Opc::Select, t, a, b, c);
                        S(Opc::Copy, def32(in->dst[0], i), t);
                    }
                }
                return;
            }
            case Op::s_bcnt1_i32_b64: case Op::s_bcnt1_i32_b32: {
                if (!wave && is_mask(in->src[0])) cross_lane("population count of a lane mask");
                Val t = tmp();
                S(Opc::PopCnt, t, use32(in->src[0], 0));
                if (in->op == Op::s_bcnt1_i32_b64) {
                    Val t1 = tmp(), t2 = tmp();
                    S(Opc::PopCnt, t1, use32(in->src[0], 1));
                    S(Opc::Add, t2, t, t1);
                    t = t2;
                }
                Val d = def32(in->dst[0]);
                S(Opc::Copy, d, t);
                scc_from_nonzero(d);
                return;
            }
            case Op::s_add_i32: case Op::s_sub_i32: case Op::s_add_u32: case Op::s_sub_u32: {
                bool sub = in->op == Op::s_sub_i32 || in->op == Op::s_sub_u32, sgn = in->op == Op::s_add_i32 || in->op == Op::s_sub_i32;
                Val a = use32(in->src[0]), b = use32(in->src[1]);
                Val ta = tmp(), tb = tmp(), r = tmp();
                S(Opc::Copy, ta, a);
                S(Opc::Copy, tb, b);
                S(sub ? Opc::Sub : Opc::Add, r, ta, tb);
                S(Opc::Copy, def32(in->dst[0]), r);
                if (sgn) scc_overflow(ta, tb, r, sub);
                else scc_set(sub ? Opc::CmpGtU : Opc::CmpLtU, sub ? tb : r, ta);  // borrow: b > a; carry: r < a
                return;
            }
            case Op::s_mul_i32: scalar2(Opc::Mul, 0); return;
            case Op::s_cmov_b32: case Op::s_cmovk_i32: {  // D = SCC ? S0 : D
                Val c = use_scc();
                Val a = in->op == Op::s_cmovk_i32 ? Val::imm((uint32_t)(int32_t)(int16_t)in->imm) : use32(in->src[0]);
                Val d0 = use32(in->dst[0]), t = tmp();
                S(Opc::Select, t, a, d0, c);
                S(Opc::Copy, def32(in->dst[0]), t);
                return;
            }
            case Op::s_cmov_b64: {
                if (!wave && (is_mask(in->src[0]) || is_mask(in->dst[0]))) cross_lane("s_cmov_b64 of a lane mask");
                Val c = use_scc();
                for (int i = 0; i < 2; i++) {
                    Val a = use32(in->src[0], i), d0 = use32(in->dst[0], i), t = tmp();
                    S(Opc::Select, t, a, d0, c);
                    S(Opc::Copy, def32(in->dst[0], i), t);
                }
                return;
            }
            case Op::s_addc_u32: case Op::s_subb_u32: {
                // with the carry (borrow) in SCC; SCC = the carry (borrow) out
                bool sub = in->op == Op::s_subb_u32;
                Val c = use_scc();
                Val a = use32(in->src[0]), b = use32(in->src[1]);
                Val ci = tmp(), ta = tmp(), t = tmp(), r = tmp(), c1 = btmp(), c2 = btmp();
                S(Opc::Select, ci, Val::imm(1), Val::imm(0), c);
                S(Opc::Copy, ta, a);
                if (!sub) {
                    S(Opc::Add, t, ta, b);
                    S(Opc::CmpLtU, c1, t, ta);
                    S(Opc::Add, r, t, ci);
                    S(Opc::CmpLtU, c2, r, t);
                } else {
                    S(Opc::Sub, t, ta, b);
                    S(Opc::CmpGtU, c1, b, ta);
                    S(Opc::Sub, r, t, ci);
                    S(Opc::CmpGtU, c2, ci, t);
                }
                S(Opc::Copy, def32(in->dst[0]), r);
                S(Opc::BOr, Val::scc(), c1, c2);
                st.scc_known = true;
                return;
            }
            case Op::s_ff0_i32_b32: {
                Val a = use32(in->src[0]), n0 = tmp();
                S(Opc::Not, n0, a);
                S(Opc::FindLsb, def32(in->dst[0]), n0);
                return;
            }
            case Op::s_brev_b64: {
                Val lo = use32(in->src[0], 0), hi = use32(in->src[0], 1), r0 = tmp(), r1 = tmp();
                S(Opc::BitRev, r0, hi);
                S(Opc::BitRev, r1, lo);
                S(Opc::Copy, def32(in->dst[0], 0), r0);
                S(Opc::Copy, def32(in->dst[0], 1), r1);
                return;
            }
            case Op::s_bitset0_b64: case Op::s_bitset1_b64: {
                if (!wave && is_mask(in->dst[0])) cross_lane("a bit of a lane mask set (s_bitset)");
                Val b = use32(in->src[0]), b6 = tmp(), hi = btmp(), sh = tmp(), m = tmp();
                S(Opc::And, b6, b, Val::imm(63));
                S(Opc::CmpGeU, hi, b6, Val::imm(32));
                S(Opc::And, sh, b6, Val::imm(31));
                S(Opc::Shl, m, Val::imm(1), sh);
                for (int i = 0; i < 2; i++) {
                    Val d0 = use32(in->dst[0], i), mi = tmp(), r = tmp();
                    S(Opc::Select, mi, i ? m : Val::imm(0), i ? Val::imm(0) : m, hi);
                    if (in->op == Op::s_bitset1_b64) {
                        S(Opc::Or, r, d0, mi);
                    } else {
                        Val nm = tmp();
                        S(Opc::Not, nm, mi);
                        S(Opc::And, r, d0, nm);
                    }
                    S(Opc::Copy, def32(in->dst[0], i), r);
                }
                return;
            }
            case Op::s_bfe_u64: case Op::s_bfe_i64: {
                // 64-bit field: offset src1[5:0], width src1[22:16]; via the 64-bit shift
                Val lo = use32(in->src[0], 0), hi = use32(in->src[0], 1), b = use32(in->src[1]);
                Val off = tmp(), w = tmp(), wl = tmp(), sl = tmp(), r0 = tmp(), r1 = tmp(), t0 = tmp(), t1 = tmp(), z = btmp();
                S(Opc::And, off, b, Val::imm(63));
                S(Opc::BfeU, w, b, Val::imm(16), Val::imm(7));
                S(Opc::Sub, wl, Val::imm(64), w);  // shift left by 64 - width - offset, then right by 64 - width
                S(Opc::Sub, sl, wl, off);
                auto& a0 = S(Opc::Shift64, t0, lo, hi, sl);
                a0.aux = 0, a0.imm = 0;
                auto& a1 = S(Opc::Shift64, t1, lo, hi, sl);
                a1.aux = 0, a1.imm = 1;
                auto& b0 = S(Opc::Shift64, r0, t0, t1, wl);
                b0.aux = in->op == Op::s_bfe_i64 ? 2 : 1, b0.imm = 0;
                auto& b1 = S(Opc::Shift64, r1, t0, t1, wl);
                b1.aux = in->op == Op::s_bfe_i64 ? 2 : 1, b1.imm = 1;
                S(Opc::CmpEq, z, w, Val::imm(0));
                Val f0 = tmp(), f1 = tmp(), o = tmp();
                S(Opc::Select, f0, Val::imm(0), r0, z);
                S(Opc::Select, f1, Val::imm(0), r1, z);
                S(Opc::Copy, def32(in->dst[0], 0), f0);
                S(Opc::Copy, def32(in->dst[0], 1), f1);
                S(Opc::Or, o, f0, f1);
                scc_from_nonzero(o);
                return;
            }
            case Op::s_mulk_i32: {  // D = D * simm16
                Val d0 = use32(in->dst[0]), t = tmp();
                S(Opc::Mul, t, d0, Val::imm((uint32_t)(int32_t)(int16_t)in->imm));
                S(Opc::Copy, def32(in->dst[0]), t);
                return;
            }
            case Op::s_pack_ll_b32_b16: case Op::s_pack_lh_b32_b16: case Op::s_pack_hh_b32_b16: {
                // ll: lo(a) | lo(b) << 16;  lh: lo(a) | hi(b) << 16;  hh: hi(a) | hi(b) << 16
                uint32_t ka = 0, kb = 0;
                bool kk = known_value(in->src[0], ka) && known_value(in->src[1], kb);
                Val a = use32(in->src[0]), b = use32(in->src[1]);
                Val lo = tmp(), hi = tmp(), r = tmp();
                if (in->op == Op::s_pack_hh_b32_b16) S(Opc::LShr, lo, a, Val::imm(16));
                else S(Opc::And, lo, a, Val::imm(0xffff));
                if (in->op == Op::s_pack_ll_b32_b16) S(Opc::Shl, hi, b, Val::imm(16));
                else S(Opc::And, hi, b, Val::imm(0xffff0000u));
                S(Opc::Or, r, lo, hi);
                S(Opc::Copy, def32(in->dst[0]), r);
                if (kk) {
                    uint32_t l = in->op == Op::s_pack_hh_b32_b16 ? ka >> 16 : ka & 0xffff;
                    uint32_t h = in->op == Op::s_pack_ll_b32_b16 ? kb << 16 : kb & 0xffff0000u;
                    set_known(in->dst[0], l | h);
                }
                return;
            }
            case Op::s_bitcmp0_b32: case Op::s_bitcmp1_b32: case Op::s_bitcmp0_b64: case Op::s_bitcmp1_b64: {
                // SCC = bit S1 of S0 is 0 (bitcmp0) / 1 (bitcmp1)
                bool b64 = in->op == Op::s_bitcmp0_b64 || in->op == Op::s_bitcmp1_b64;
                bool one = in->op == Op::s_bitcmp1_b32 || in->op == Op::s_bitcmp1_b64;
                if (!wave && (is_mask(in->src[0]))) cross_lane("a bit of a lane mask tested (s_bitcmp)");
                Val a = use32(in->src[0]), n2 = use32(in->src[1]);
                Val w = a;
                Val sh = tmp();
                S(Opc::And, sh, n2, Val::imm(31));
                if (b64) {
                    Val hi = use32(in->src[0], 1), ge = btmp(), w2 = tmp(), n6 = tmp();
                    S(Opc::And, n6, n2, Val::imm(63));
                    S(Opc::CmpGeU, ge, n6, Val::imm(32));
                    S(Opc::Select, w2, hi, a, ge);
                    w = w2;
                }
                Val t = tmp(), bit = tmp();
                S(Opc::LShr, t, w, sh);
                S(Opc::And, bit, t, Val::imm(1));
                scc_set(one ? Opc::CmpNe : Opc::CmpEq, bit, Val::imm(0));
                uint32_t ka = 0, kn = 0;
                if (!b64 && known_value(in->src[0], ka) && known_value(in->src[1], kn)) st.scc_val = (int8_t)(((ka >> (kn & 31)) & 1) == (one ? 1u : 0u));
                return;
            }
            case Op::s_not_b64: {
                // (a uniform mask is no lane-mask view: it goes the number path below and stays a uniform mask)
                if (!wave && (is_mask(in->src[0]) || in->dst[0].enc == reg::exec_lo || in->dst[0].enc == reg::vcc_lo)) {
                    Val a = mask_bit(in->src[0]), r = def_mask_bit(in->dst[0]);
                    S(Opc::BNot, r, a);
                    mask_result_scc(any_bit(r));
                    return;
                }
                // 64 lanes: the complement of a uniform mask is one (translator 21; tests/gfx/umask64)
                bool uni = W == 64 && uniform_mask(in->src[0], true);
                Val a0 = use32(in->src[0], 0), a1 = use32(in->src[0], 1), r0 = tmp(), r1 = tmp(), o = tmp();
                S(Opc::Not, r0, a0);
                S(Opc::Not, r1, a1);
                S(Opc::Copy, def32(in->dst[0], 0), r0);
                S(Opc::Copy, def32(in->dst[0], 1), r1);
                if (uni) set_umask(in->dst[0]);
                S(Opc::Or, o, r0, r1);
                scc_from_nonzero(o);
                return;
            }
            case Op::s_nand_b32: case Op::s_nor_b32: case Op::s_xnor_b32: {
                if (!wave && (is_mask(in->src[0]) || is_mask(in->src[1]) || in->dst[0].enc == reg::exec_lo || (in->dst[0].enc == reg::vcc_lo && !vcc_number(in->dst[0], 2)))) {
                    if (W != 32) cross_lane("32-bit logic on half of a 64-lane mask");
                    // a 32-lane program: mask logic, each lane's bit (as s_nand_b64 & co. in wave64)
                    Opc b = in->op == Op::s_nand_b32 ? Opc::BAnd : in->op == Op::s_nor_b32 ? Opc::BOr : Opc::BXor;
                    mask_op(b, b, true);
                    return;
                }
                bool uni = W == 32 && uniform_mask(in->src[0], false) && uniform_mask(in->src[1], false);
                Val a = use32(in->src[0]), b = use32(in->src[1]), t = tmp(), r = tmp();
                S(in->op == Op::s_nand_b32 ? Opc::And : in->op == Op::s_nor_b32 ? Opc::Or : Opc::Xor, t, a, b);
                S(Opc::Not, r, t);
                S(Opc::Copy, def32(in->dst[0]), r);
                if (uni) set_umask(in->dst[0]);
                scc_from_nonzero(r);
                return;
            }
            case Op::s_abs_i32: {
                Val a = use32(in->src[0]), n0 = tmp(), r = tmp();
                S(Opc::Sub, n0, Val::imm(0), a);
                S(Opc::SMax, r, a, n0);  // abs(INT_MIN) = INT_MIN, as the hardware
                S(Opc::Copy, def32(in->dst[0]), r);
                scc_from_nonzero(r);
                return;
            }
            case Op::s_absdiff_i32: {
                Val a = use32(in->src[0]), b = use32(in->src[1]), d1 = tmp(), d2 = tmp(), r = tmp();
                S(Opc::Sub, d1, a, b);
                S(Opc::Sub, d2, b, a);
                S(Opc::SMax, r, d1, d2);
                S(Opc::Copy, def32(in->dst[0]), r);
                scc_from_nonzero(r);
                return;
            }
            case Op::s_flbit_i32_b32: S(Opc::Ffbh, def32(in->dst[0]), use32(in->src[0])); return;
            case Op::s_flbit_i32_b64: {
                // (translator 109) zeros before the first one from bit 63 (-1 if none; RDNA2 ISA 12.3): the high
                // dword's count when it has a one, else 32 + the low dword's (its -1 stays -1); SCC is not written.
                // Of a lane mask only in the wave model (use32 refuses otherwise). Proof: shader_test flbit64.
                if (wave && !images_wave_enabled()) f.needs_per_lane_form = true;  // (a new form: translate.cpp)
                Val lo = use32(in->src[0], 0), hi = use32(in->src[0], 1);
                Val fl = tmp(), fh = tmp(), fl32 = tmp(), nz = btmp(), r = tmp();
                S(Opc::Ffbh, fl, lo);
                S(Opc::Ffbh, fh, hi);
                S(Opc::Or, fl32, fl, Val::imm(32));  // 32 + count; 0xffffffff stays
                S(Opc::CmpNe, nz, hi, Val::imm(0));
                S(Opc::Select, r, fh, fl32, nz);
                S(Opc::Copy, def32(in->dst[0]), r);
                return;
            }
            case Op::s_flbit_i32: S(Opc::FfbhS, def32(in->dst[0]), use32(in->src[0])); return;
            case Op::s_sext_i32_i8: case Op::s_sext_i32_i16: {
                uint32_t bits = in->op == Op::s_sext_i32_i8 ? 8 : 16;
                Val a = use32(in->src[0]), t = tmp(), r = tmp();
                S(Opc::Shl, t, a, Val::imm(32 - bits));
                S(Opc::AShr, r, t, Val::imm(32 - bits));
                S(Opc::Copy, def32(in->dst[0]), r);
                return;
            }
            case Op::s_bitset0_b32: {
                Val b = use32(in->src[0]), d0 = use32(in->dst[0]), t = tmp(), m = tmp(), r = tmp();
                S(Opc::Shl, t, Val::imm(1), b);
                S(Opc::Not, m, t);
                S(Opc::And, r, d0, m);
                S(Opc::Copy, def32(in->dst[0]), r);
                return;
            }
            case Op::s_bcnt0_i32_b32: case Op::s_bcnt0_i32_b64: {
                if (!wave && is_mask(in->src[0])) cross_lane("population count of a lane mask");
                Val t = tmp(), r = tmp();
                S(Opc::PopCnt, t, use32(in->src[0], 0));
                uint32_t bits = 32;
                if (in->op == Op::s_bcnt0_i32_b64) {
                    Val t1 = tmp(), t2 = tmp();
                    S(Opc::PopCnt, t1, use32(in->src[0], 1));
                    S(Opc::Add, t2, t, t1);
                    t = t2, bits = 64;
                }
                S(Opc::Sub, r, Val::imm(bits), t);
                Val d = def32(in->dst[0]);
                S(Opc::Copy, d, r);
                scc_from_nonzero(d);
                return;
            }
            case Op::s_mul_hi_u32: scalar2(Opc::MulHiU, 0); return;
            case Op::s_mul_hi_i32: scalar2(Opc::MulHiS, 0); return;
            case Op::s_cmp_eq_u64: case Op::s_cmp_lg_u64: {
                Val a0 = use32(in->src[0], 0), a1 = use32(in->src[0], 1), b0 = use32(in->src[1], 0), b1 = use32(in->src[1], 1);
                Val e0 = btmp(), e1 = btmp(), e = btmp();
                S(Opc::CmpEq, e0, a0, b0);
                S(Opc::CmpEq, e1, a1, b1);
                S(Opc::BAnd, e, e0, e1);
                if (in->op == Op::s_cmp_eq_u64) S(Opc::BCopy, Val::scc(), e);
                else S(Opc::BNot, Val::scc(), e);
                st.scc_known = true;
                return;
            }
            case Op::s_min_u32: case Op::s_max_u32: case Op::s_min_i32: case Op::s_max_i32: {
                Opc op = in->op == Op::s_min_u32 ? Opc::UMin : in->op == Op::s_max_u32 ? Opc::UMax : in->op == Op::s_min_i32 ? Opc::SMin : Opc::SMax;
                Opc pick = in->op == Op::s_min_u32 ? Opc::CmpLtU : in->op == Op::s_max_u32 ? Opc::CmpGtU : in->op == Op::s_min_i32 ? Opc::CmpLtS : Opc::CmpGtS;
                Val a = use32(in->src[0]), b = use32(in->src[1]);
                Val ta = tmp(), tb = tmp();
                S(Opc::Copy, ta, a);
                S(Opc::Copy, tb, b);
                S(op, def32(in->dst[0]), ta, tb);
                scc_set(pick, ta, tb);  // SCC = the first operand was chosen
                return;
            }
            case Op::s_and_b32: case Op::s_or_b32: case Op::s_xor_b32: case Op::s_andn2_b32: case Op::s_orn2_b32: {
                // in a wave32 program these are also the mask operations
                bool masks = !wave && (is_mask(in->src[0]) || is_mask(in->src[1]) || in->dst[0].enc == reg::exec_lo ||
                                       (in->dst[0].enc == reg::vcc_lo && !vcc_number(in->dst[0], 2)));
                if (masks) {
                    if (W != 32) cross_lane("32-bit logic on half of a 64-lane mask");
                    Opc b = in->op == Op::s_and_b32 ? Opc::BAnd : in->op == Op::s_or_b32 ? Opc::BOr : in->op == Op::s_xor_b32 ? Opc::BXor
                            : in->op == Op::s_andn2_b32 ? Opc::BAndNot : Opc::BOrNot;
                    mask_op(b, b);
                    return;
                }
                const Operand& s0 = in->src[0];
                if (in->op == Op::s_and_b32 && wave_info_read()) return;
                // address arithmetic on a root descriptor's address (the code ORs descriptor bits into the high
                // dword): the result is still that address, no host value; update SCC per RDNA2 ISA
                if (s0.enc <= 105 && st.s[s0.enc].v == View::Ptr && in->src[1].is_const() && in->dst[0].enc <= 105) {
                    st.s[in->dst[0].enc] = st.s[s0.enc];
                    st.s[in->dst[0].enc].ptr_edited = true;   // (translator 132: no longer the address word)
                    scc_unknown_op();
                    return;
                }
                Val a = use32(s0), b = use32(in->src[1]);
                if (in->op == Op::s_andn2_b32 || in->op == Op::s_orn2_b32) {
                    Val t = tmp();
                    S(Opc::Not, t, b);
                    b = t;
                }
                Val r = tmp();
                uint32_t ka = 0, kb = 0;
                bool kk = known_value(s0, ka) && known_value(in->src[1], kb);
                bool uni = W == 32 && uniform_mask(s0, false) && uniform_mask(in->src[1], false);
                S(in->op == Op::s_and_b32 || in->op == Op::s_andn2_b32 ? Opc::And : in->op == Op::s_xor_b32 ? Opc::Xor : Opc::Or, r, a, b);
                Val d = def32(in->dst[0]);
                S(Opc::Copy, d, r);
                if (uni) set_umask(in->dst[0]);  // logic of uniform masks is one
                scc_from_nonzero(r);
                if (kk) {
                    uint32_t v = in->op == Op::s_and_b32 ? ka & kb : in->op == Op::s_andn2_b32 ? ka & ~kb : in->op == Op::s_xor_b32 ? ka ^ kb
                                 : in->op == Op::s_orn2_b32 ? ka | ~kb : ka | kb;
                    set_known(in->dst[0], v);
                    st.scc_val = v != 0, scc_val_set = true;
                }
                return;
            }
            case Op::s_lshl_b32: scalar2(Opc::Shl, 1); return;
            case Op::s_lshr_b32:
                // pixel stage: bit 31 of the attribute register (PRIM_MASK) tells the code to use the centre barycentrics
                // for centroid inputs (set for draws that are not multisampled). Taken as 0: the code keeps its
                // centroid path, and the host's centroid interpolation is the centre itself when not multisampled.
                if (g.stage == HwStage::PS && in->src[0].enc <= 105 && st.s[in->src[0].enc].v == View::Ptr && st.s[in->src[0].enc].res == -1 &&
                    in->src[1].is_const() && in->src[1].const_bits() == 31 && in->dst[0].enc <= 105) {
                    S(Opc::Copy, def32(in->dst[0]), Val::imm(0));
                    set_known(in->dst[0], 0);
                    scc_from_nonzero(Val::imm(0));
                    return;
                }
                scalar2(Opc::LShr, 1);
                return;
            case Op::s_lshl_b64: case Op::s_lshr_b64: case Op::s_ashr_i64: {
                Val lo = use32(in->src[0], 0), hi = use32(in->src[0], 1), sh = use32(in->src[1]);
                Val r0 = tmp(), r1 = tmp(), any = tmp();
                uint8_t kind = in->op == Op::s_lshl_b64 ? 0 : in->op == Op::s_lshr_b64 ? 1 : 2;
                auto& s0 = S(Opc::Shift64, r0, lo, hi, sh);
                s0.aux = kind, s0.imm = 0;
                auto& s1 = S(Opc::Shift64, r1, lo, hi, sh);
                s1.aux = kind, s1.imm = 1;
                S(Opc::Copy, def32(in->dst[0], 0), r0);
                S(Opc::Copy, def32(in->dst[0], 1), r1);
                S(Opc::Or, any, r0, r1);
                scc_from_nonzero(any);
                return;
            }
            case Op::s_bitreplicate_b64_b32: {
                Val a = use32(in->src[0]);
                Val lo16 = tmp(), hi16 = tmp(), r0 = tmp(), r1 = tmp();
                S(Opc::And, lo16, a, Val::imm(0xffff));
                S(Opc::LShr, hi16, a, Val::imm(16));
                S(Opc::BitRep, r0, lo16);
                S(Opc::BitRep, r1, hi16);
                S(Opc::Copy, def32(in->dst[0], 0), r0);
                S(Opc::Copy, def32(in->dst[0], 1), r1);
                // a known source gives known words (the ACO cook builds bit-doubled immediate sampler words so:
                // point / wrap S# word 0; translator 54, tests/cubecs)
                uint32_t k;
                if (known_value(in->src[0], k)) {
                    uint32_t w[2] = {0, 0};
                    for (int i = 0; i < 32; i++)
                        if (k >> i & 1) w[i >> 4] |= 3u << (2 * (i & 15));
                    set_known(in->dst[0], w[0]);
                    set_known(Operand{(uint16_t)(in->dst[0].enc + 1)}, w[1]);
                }
                return;
            }
            case Op::s_lshl1_add_u32: case Op::s_lshl2_add_u32: case Op::s_lshl3_add_u32: case Op::s_lshl4_add_u32: {
                // (a << n) + b, SCC = the carry of the addition
                uint32_t sh = 1 + (uint32_t)((int)in->op - (int)Op::s_lshl1_add_u32);
                Val a = use32(in->src[0]), b = use32(in->src[1]);
                Val t = tmp(), r = tmp(), tb = tmp();
                S(Opc::Shl, t, a, Val::imm(sh));
                S(Opc::Copy, tb, b);
                S(Opc::Add, r, t, tb);
                S(Opc::Copy, def32(in->dst[0]), r);
                scc_set(Opc::CmpLtU, r, t);
                return;
            }

            case Op::s_ashr_i32: scalar2(Opc::AShr, 1); return;
            case Op::s_not_b32: {
                // a 32-lane program: the complement of a lane mask is the mask of the other lanes, each lane's bit
                // negated (as s_not_b64 in wave64)
                if (!wave && W == 32 && (is_mask(in->src[0]) || in->dst[0].enc == reg::exec_lo || (in->dst[0].enc == reg::vcc_lo && !vcc_number(in->dst[0], 1)))) {
                    Val a = mask_bit(in->src[0]), r = def_mask_bit(in->dst[0]);
                    S(Opc::BNot, r, a);
                    mask_result_scc(any_bit(r));
                    return;
                }
                bool uni = W == 32 && uniform_mask(in->src[0], false);
                Val a = use32(in->src[0]);
                Val d = def32(in->dst[0]);
                S(Opc::Not, d, a);
                if (uni) set_umask(in->dst[0]);
                scc_from_nonzero(d);
                return;
            }
            case Op::s_bfe_u32: case Op::s_bfe_i32: {
                if (wave_info_read()) return;
                // the high bits of a 40-bit address cut out of a pointer dword: still that pointer; update SCC per ISA
                if (in->src[0].enc <= 105 && st.s[in->src[0].enc].v == View::Ptr && in->src[1].is_const() && in->dst[0].enc <= 105) {
                    st.s[in->dst[0].enc] = st.s[in->src[0].enc];
                    st.s[in->dst[0].enc].ptr_edited = true;   // (translator 132: no longer the address word)
                    scc_unknown_op();
                    return;
                }
                // second operand: offset in bits 4:0, width in bits 22:16
                Val a = use32(in->src[0]), b = use32(in->src[1]);
                Val w = tmp(), r = tmp();
                S(Opc::LShr, w, b, Val::imm(16));
                S(in->op == Op::s_bfe_u32 ? Opc::BfeU : Opc::BfeS, r, a, b, w);  // width field: 7 bits
                Val d = def32(in->dst[0]);
                S(Opc::Copy, d, r);
                scc_from_nonzero(r);
                return;
            }
            case Op::s_bfm_b64: case Op::s_bfm_b32: {
                // ((1 << src0[5:0]) - 1) << src1[5:0]
                uint32_t kc = 0, ks = 0;
                if (known_value(in->src[0], kc) && known_value(in->src[1], ks)) {
                    // a constant (the code builds sampler words, float class masks and descriptor words this way)
                    bool b64 = in->op == Op::s_bfm_b64;
                    uint32_t c = kc & (b64 ? 63 : 31), sh = ks & (b64 ? 63 : 31);
                    uint64_t v = (c ? ((1ull << c) - 1ull) : 0ull) << sh;
                    S(Opc::Copy, def32(in->dst[0]), Val::imm((uint32_t)v));
                    set_known(in->dst[0], (uint32_t)v);
                    if (b64) {
                        Operand hi = in->dst[0];
                        hi.enc += 1, hi.width = 1;
                        S(Opc::Copy, def32(in->dst[0], 1), Val::imm((uint32_t)(v >> 32)));
                        set_known(hi, (uint32_t)(v >> 32));
                    }
                    return;
                }
                // Not a lane mask by itself: the result is a number (the same in every lane), exact in either model.
                // Used as a lane mask later, it is refused there in the lane model ("does not hold one") unless known.
                Val cnt = use32(in->src[0]), sh = use32(in->src[1]);
                if (in->op == Op::s_bfm_b32) {  // ((1 << c) - 1) << s, both five bits
                    Val c5 = tmp(), one = tmp(), m = tmp(), s5 = tmp();
                    S(Opc::And, c5, cnt, Val::imm(31));
                    S(Opc::Shl, one, Val::imm(1), c5);
                    S(Opc::Sub, m, one, Val::imm(1));
                    S(Opc::And, s5, sh, Val::imm(31));
                    S(Opc::Shl, def32(in->dst[0]), m, s5);
                    return;
                }
                // TODO: the 64-bit form of numbers has no test of its own yet (wave_ops covers only constants)
                if (!wave) cross_lane("s_bfm_b64 of numbers that are not constants (lane model)");
                Val c6 = tmp();
                S(Opc::And, c6, cnt, Val::imm(in->op == Op::s_bfm_b64 ? 63 : 31));
                // low dword: count >= 32 ? ~0 : (1 << count) - 1; high dword: count <= 32 ? 0 : (1 << (count - 32)) - 1
                Val ge = btmp(), one = tmp(), m = tmp(), lo = tmp();
                S(Opc::CmpGeU, ge, c6, Val::imm(32));
                S(Opc::Shl, one, Val::imm(1), c6);
                S(Opc::Sub, m, one, Val::imm(1));
                S(Opc::Select, lo, Val::imm(0xffffffff), m, ge);
                Val hi = tmp();
                S(Opc::Select, hi, m, Val::imm(0), ge);  // (1 << (count & 31)) - 1 when count >= 32
                if (!sh.is_imm(0)) {
                    // then shifted left by src1[5:0] (src1[4:0] for 32 bits)
                    Val s6 = tmp(), l2 = tmp(), h2 = tmp();
                    S(Opc::And, s6, sh, Val::imm(in->op == Op::s_bfm_b64 ? 63 : 31));
                    S(Opc::Shift64, l2, lo, hi, s6).imm = 0;
                    S(Opc::Shift64, h2, lo, hi, s6).imm = 1;
                    lo = l2, hi = h2;
                }
                S(Opc::Copy, def32(in->dst[0], 0), lo);
                if (in->op == Op::s_bfm_b64) S(Opc::Copy, def32(in->dst[0], 1), hi);
                return;
            }
            case Op::s_cmp_eq_u32: case Op::s_cmp_eq_i32: scc_set(Opc::CmpEq, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_lg_u32: case Op::s_cmp_lg_i32: scc_set(Opc::CmpNe, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_gt_u32: scc_set(Opc::CmpGtU, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_ge_u32: scc_set(Opc::CmpGeU, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_lt_u32: scc_set(Opc::CmpLtU, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_le_u32: scc_set(Opc::CmpLeU, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_gt_i32: scc_set(Opc::CmpGtS, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_ge_i32: scc_set(Opc::CmpGeS, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_lt_i32: scc_set(Opc::CmpLtS, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cmp_le_i32: scc_set(Opc::CmpLeS, use32(in->src[0]), use32(in->src[1])); return;
            case Op::s_cselect_b32: {
                Val c = use_scc();
                // a 32-lane program: a select of lane masks (an operand that holds one, or the result in VCC/EXEC) is
                // the lane mask of the chosen operand, each lane's bit (proof: tests/gfx/w32_uselect)
                if (!wave && W == 32 && (is_mask(in->src[0]) || is_mask(in->src[1]) || in->dst[0].enc == reg::vcc_lo || in->dst[0].enc == reg::exec_lo)) {
                    Val ma = mask_bit(in->src[0]), mb = mask_bit(in->src[1]);
                    S(Opc::BSelect, def_mask_bit(in->dst[0]), ma, mb, c);
                    return;
                }
                bool uni = W == 32 && uniform_mask(in->src[0], false) && uniform_mask(in->src[1], false);
                Val a = use32(in->src[0]), b = use32(in->src[1]);
                S(Opc::Select, def32(in->dst[0]), a, b, c);
                // 32 lanes, a choice between 0, -1 and uniform masks by SCC: a uniform mask (the title's
                // s_cselect_b32 s<n>, -1, 0 later used both as a lane mask and as a number; tests/gfx/w32_umask)
                if (uni) set_umask(in->dst[0]);
                return;
            }
            // ---- lanes ----
            case Op::v_readfirstlane_b32: {
                if (min_local_reads.count(in_index)) {
                    S(Opc::Copy, def32(in->dst[0]), Val::v(in->src[0].enc-256));
                    return;
                }
                if (!in->src[0].is_vgpr()) {
                    S(Opc::Copy, def32(in->dst[0]), use32(in->src[0]));
                } else if (wave) {
                    S(Opc::ReadFirst, def32(in->dst[0]), Val::v(in->src[0].enc - 256));
                } else if (f.quad) {
                    // the quad is the wave: the first lane of the quad that is in EXEC
                    S(Opc::ReadFirst, def32(in->dst[0]), Val::v(in->src[0].enc - 256));
                } else {
                    // One lane is a legal wave: its first lane is itself (README.md, "Lanes and waves"); not where a
                    // constant lane mask made the lanes differ (5.1b): EXEC a known constant whose first lane is lane
                    // 0 (or none: lane 0 too) reads lane 0's copy; without one the program needs the wave model
                    const uint32_t r = in->src[0].enc - 256;
                    if (lane0_model()) {
                        const uint64_t e = st.exec_bits & all_lanes();
                        if (st.exec_known && (e & 1 || !e) && reg_bit(st.lane0_valid, r)) {
                            S(Opc::Copy, def32(in->dst[0]), Val::v(kLane0 + r));
                            return;
                        }
                        if (reg_bit(st.lane0_partial, r))
                            cross_lane(sfmt("v_readfirstlane_b32 of a register a constant lane mask wrote in some lanes "
                                            "only (v%u at +%#x)", r, in->offset));
                    }
                    S(Opc::Copy, def32(in->dst[0]), Val::v(r));
                }
                return;
            }
            case Op::v_readlane_b32: {
                if (!wave) cross_lane("v_readlane_b32 reads a fixed lane of the wave");
                Val l = use32(in->src[1]);
                S(Opc::ReadLane, def32(in->dst[0]), Val::v(in->src[0].enc - 256), l);
                return;
            }
            case Op::v_mbcnt_lo_u32_b32: case Op::v_mbcnt_hi_u32_b32: {
                if (!wave && in->src[0].enc == reg::neg_first && !in->clamp) {
                    // the mask is every lane: the count is the lane's own index (low half: up to 32), whatever EXEC
                    Val add = use32(in->src[1]), c = tmp(), t = tmp();
                    if (in->op == Op::v_mbcnt_lo_u32_b32) {
                        L(Opc::UMin, c, Val::lane(), Val::imm(32));
                    } else {
                        Val m = tmp();
                        L(Opc::UMax, m, Val::lane(), Val::imm(32));
                        L(Opc::Sub, c, m, Val::imm(32));
                    }
                    L(Opc::Add, t, c, add);
                    L(Opc::Copy, def32(in->dst[0]), t);
                    f.uses_lane = true;
                    return;
                }
                if (!wave) cross_lane("v_mbcnt counts lanes below this one");
                Val m = use32(in->src[0]), add = use32(in->src[1]);
                Val t = tmp();
                L(Opc::MbCnt, t, m, add).imm = in->op == Op::v_mbcnt_hi_u32_b32;
                L(Opc::Copy, def32(in->dst[0]), t);
                f.uses_lane = true;
                return;
            }
            case Op::v_permlane16_b32: case Op::v_permlanex16_b32: {
                if (!wave) cross_lane("v_permlane reads other lanes");
                if (!in->src[0].is_vgpr()) refuse("v_permlane of a non-vector operand");
                // source lane: the row (the other row of the pair for x16) and a 4-bit selector per position,
                // taken from the 64 bits {src2, src1}
                Val l = Val::lane();
                Val p = tmp(), p4 = tmp(), lo = btmp(), sh = tmp(), w = tmp(), nib0 = tmp(), nib = tmp(), row = tmp(), src = tmp();
                L(Opc::And, p, l, Val::imm(15));
                L(Opc::Shl, p4, p, Val::imm(2));
                L(Opc::CmpLtU, lo, p, Val::imm(8));
                L(Opc::And, sh, p4, Val::imm(31));
                L(Opc::Select, w, use32(in->src[1]), use32(in->src[2]), lo);
                L(Opc::LShr, nib0, w, sh);
                L(Opc::And, nib, nib0, Val::imm(15));
                L(Opc::And, row, l, Val::imm(~15u));
                if (in->op == Op::v_permlanex16_b32) {
                    Val r2 = tmp();
                    L(Opc::Xor, r2, row, Val::imm(16));
                    row = r2;
                }
                L(Opc::Or, src, row, nib);
                Val val = tmp();
                L(Opc::LaneRead, val, Val::v(in->src[0].enc - 256), src);
                if (!(in->opsel & 1)) {  // not "fetch inactive": a source lane outside EXEC
                    Val act = btmp();
                    L(Opc::LaneBit, act, Val::s(reg::exec_lo), src);
                    if (in->opsel & 2) {
                        Val v2 = tmp();
                        L(Opc::Select, v2, val, Val::imm(0), act);
                        val = v2;
                    } else {
                        Val g2 = btmp();
                        L(Opc::BAnd, g2, exec(), act);
                        guard = g2;
                    }
                }
                L(Opc::Copy, def32(in->dst[0]), val);
                f.uses_lane = true;
                return;
            }
            default: break;
        }
        if (compare(n)) return;
        if (in->fmt == gfx10::Fmt::SMEM) return smem();
        if (in->fmt == gfx10::Fmt::GLOBAL) return global_memory();
        if (in->fmt == gfx10::Fmt::MUBUF) return mubuf();
        if (in->fmt == gfx10::Fmt::MTBUF) {
            if (vertex_slot_of(in->rsrc) >= 0) return vertex_fetch((uint32_t)vertex_slot_of(in->rsrc));
            return mubuf();
        }
        if (in->fmt == gfx10::Fmt::MIMG) return mimg();
        if (in->fmt == gfx10::Fmt::DS) return ds();
        bool mix = in->op == Op::v_fma_mix_f32 || in->op == Op::v_fma_mixlo_f16 || in->op == Op::v_fma_mixhi_f16;
        if (in->fmt == gfx10::Fmt::VOP3P && !mix) return packed();
        if (half_op()) return;
        if (half_transcendental()) return;
        if (in->op == Op::v_swap_b32) {
            // exchange two vector registers (lane by lane)
            if (in->has_dpp || in->has_sdwa) refuse("v_swap_b32 with DPP/SDWA");
            Val a = Val::v(in->dst[0].enc - 256), b = Val::v(in->src[0].enc - 256), t = tmp();
            L(Opc::Copy, t, a);
            L(Opc::Copy, a, b);
            L(Opc::Copy, b, t);
            return;
        }
        if (in->op == Op::v_writelane_b32) {
            // one lane of a vector register gets a scalar value (the wave model holds every lane)
            if (!wave) cross_lane("v_writelane_b32 writes a fixed lane");
            Val v = use32(in->src[0]), l = use32(in->src[1]), lm = tmp();
            S(Opc::And, lm, l, Val::imm(W - 1));
            S(Opc::WriteLane, Val::v(in->dst[0].enc - 256), v, lm);
            return;
        }
        if (in->fmt != gfx10::Fmt::VOP1 && in->fmt != gfx10::Fmt::VOP2 && in->fmt != gfx10::Fmt::VOP3 && !mix) refuse(n);
        if (carry_op()) return;
        if (in->op == Op::v_lshlrev_b64 || in->op == Op::v_lshrrev_b64 || in->op == Op::v_ashrrev_i64) {
            // 64-bit shift of the pair in src1 by src0
            Val sh = use32(in->src[0]), lo = use32(in->src[1], 0), hi = use32(in->src[1], 1);
            Val r0 = tmp(), r1 = tmp();
            uint8_t kind = in->op == Op::v_lshlrev_b64 ? 0 : in->op == Op::v_lshrrev_b64 ? 1 : 2;
            auto& s0 = L(Opc::Shift64, r0, lo, hi, sh);
            s0.aux = kind, s0.imm = 0;
            auto& s1 = L(Opc::Shift64, r1, lo, hi, sh);
            s1.aux = kind, s1.imm = 1;
            L(Opc::Copy, Val::v(in->dst[0].enc - 256), r0);
            L(Opc::Copy, Val::v(in->dst[0].enc - 256 + 1), r1);
            return;
        }
        if (in->ndst != 1 || !in->dst[0].is_vgpr()) refuse(n);
        prepare_dpp(true);
        if (in->has_dpp) f.uses_lane = true;
        switch (in->op) {
            case Op::v_mov_b32: vec1(Opc::Copy); return;
            case Op::v_add_nc_u32: vec_unsigned_nc(Opc::Add); return;
            case Op::v_sub_nc_u32: vec_unsigned_nc(Opc::Sub); return;
            case Op::v_subrev_nc_u32: vec_unsigned_nc(Opc::Sub, true); return;
            case Op::v_mul_lo_u32: vec2(Opc::Mul); return;
            case Op::v_mul_hi_u32: vec2(Opc::MulHiU); return;
            case Op::v_mul_hi_i32: vec2(Opc::MulHiS); return;
            case Op::v_mul_lo_i32: vec2(Opc::Mul); return;
            case Op::v_interp_p1ll_f16: case Op::v_interp_p2_f16: interp16(); return;
            case Op::v_mul_hi_u32_u24: case Op::v_mul_hi_i32_i24: {  // the high 16 bits of the 48-bit product of 24-bit operands
                bool sg = in->op == Op::v_mul_hi_i32_i24;
                Val a = vsrc(0), b = vsrc(1), a24 = tmp(), b24 = tmp(), d = vdst_begin();
                if (sg) {
                    Val t1 = tmp(), t2 = tmp();
                    L(Opc::Shl, t1, a, Val::imm(8)), L(Opc::AShr, a24, t1, Val::imm(8));
                    L(Opc::Shl, t2, b, Val::imm(8)), L(Opc::AShr, b24, t2, Val::imm(8));
                } else {
                    L(Opc::And, a24, a, Val::imm(0xffffff)), L(Opc::And, b24, b, Val::imm(0xffffff));
                }
                L(sg ? Opc::MulHiS : Opc::MulHiU, d, a24, b24);
                vdst_end(d);
                return;
            }
            case Op::v_add_i32: case Op::v_sub_i32: {
                if (in->clamp) refuse(std::string(n) + " with clamp (saturation)");
                vec2(in->op == Op::v_add_i32 ? Opc::Add : Opc::Sub);
                return;
            }
            case Op::v_mad_u32_u16: case Op::v_mad_i32_i16: {  // 16-bit operands (op_sel picks the halves), 32-bit add
                bool sg = in->op == Op::v_mad_i32_i16;
                Val x[2];
                for (int k = 0; k < 2; k++) {
                    Val v = vsrc(k), h = tmp(), e = tmp();
                    if (in->vop3 && (in->opsel >> k & 1)) L(Opc::LShr, h, v, Val::imm(16));
                    else L(Opc::And, h, v, Val::imm(0xffff));
                    if (sg) {
                        Val s1 = tmp();
                        L(Opc::Shl, s1, h, Val::imm(16)), L(Opc::AShr, e, s1, Val::imm(16));
                    } else {
                        e = h;
                    }
                    x[k] = e;
                }
                Val c = use32(in->src[2]), m = tmp(), d = vdst_begin();
                L(Opc::Mul, m, x[0], x[1]);
                L(Opc::Add, d, m, c);
                vdst_end(d);
                return;
            }
            case Op::v_cvt_flr_i32_f32: case Op::v_cvt_rpi_i32_f32: {  // floor(x) / floor(x + 0.5) to int
                Val a = vsrc(0), t = tmp(), d = vdst_begin();
                if (in->op == Op::v_cvt_rpi_i32_f32) {
                    Val h = tmp();
                    L(Opc::FAdd, h, a, Val::imm(0x3f000000));
                    L(Opc::FFloor, t, h);
                } else {
                    L(Opc::FFloor, t, a);
                }
                L(Opc::FToS, d, t);
                vdst_end(d);
                return;
            }
            case Op::v_ldexp_f32: {  // a * 2^b (b as a signed integer): exact
                Val a = vsrc(0), b = vsrc(1), d = vdst_begin();
                L(Opc::Ldexp, d, a, b);
                vdst_end(d);
                return;
            }
            case Op::v_fma_legacy_f32: case Op::v_fmac_legacy_f32: {  // fused, with 0 * anything = 0
                Val a = vsrc(0), b = vsrc(1);
                Val c = in->op == Op::v_fmac_legacy_f32 ? Val::v(in->dst[0].enc - 256) : use32(in->src[2]);
                Val z = btmp(), z2 = btmp(), zz = btmp(), p = tmp(), d = vdst_begin();
                L(Opc::FMa, p, a, b, c);
                L(Opc::FCmpEq, z, a, Val::imm(0));
                L(Opc::FCmpEq, z2, b, Val::imm(0));
                L(Opc::BOr, zz, z, z2);
                Val cz = tmp();  // 0 * b + c = c + 0 (modifiers of c applied)
                L(Opc::FAdd, cz, c, Val::imm(0));
                L(Opc::Select, d, cz, p, zz);
                vdst_end(d);
                return;
            }
            case Op::v_cvt_pk_u8_f32: {  // the byte src1[1:0] of src2 replaced by u8(src0) (rounded to nearest even, saturated)
                Val a = vsrc(0), sel = vsrc(1), c = use32(in->src[2]);
                Val r = tmp(), u = tmp(), sat = tmp(), sh = tmp(), b3 = tmp(), m = tmp(), nm = tmp(), keep = tmp(), part = tmp(), d = vdst_begin();
                L(Opc::FRoundEven, r, a);
                L(Opc::FToU, u, r);
                L(Opc::UMin, sat, u, Val::imm(255));
                L(Opc::And, b3, sel, Val::imm(3));
                L(Opc::Shl, sh, b3, Val::imm(3));
                L(Opc::Shl, m, Val::imm(0xff), sh);
                L(Opc::Not, nm, m);
                L(Opc::And, keep, c, nm);
                Val ps = tmp();
                L(Opc::Shl, ps, sat, sh);
                L(Opc::Or, d, keep, ps);
                (void)part;
                vdst_end(d);
                return;
            }
            case Op::v_sad_u32: {  // |a - b| + c
                Val a = vsrc(0), b = vsrc(1), c = use32(in->src[2]);
                Val d1 = tmp(), d2 = tmp(), mx = tmp(), mn = tmp(), d = vdst_begin();
                L(Opc::UMax, mx, a, b);
                L(Opc::UMin, mn, a, b);
                L(Opc::Sub, d1, mx, mn);
                (void)d2;
                L(Opc::Add, d, d1, c);
                vdst_end(d);
                return;
            }
            case Op::v_and_b32: vec2(Opc::And); return;
            case Op::v_or_b32: vec2(Opc::Or); return;
            case Op::v_xor_b32: vec2(Opc::Xor); return;
            case Op::v_not_b32: vec1(Opc::Not); return;
            case Op::v_lshlrev_b32: vec2(Opc::Shl, true); return;
            case Op::v_lshrrev_b32: vec2(Opc::LShr, true); return;
            case Op::v_ashrrev_i32: vec2(Opc::AShr, true); return;
            case Op::v_min_u32: vec2(Opc::UMin); return;
            case Op::v_max_u32: vec2(Opc::UMax); return;
            case Op::v_min_i32: vec2(Opc::SMin); return;
            case Op::v_max_i32: vec2(Opc::SMax); return;
            case Op::v_add_f32: vec2(Opc::FAdd); return;
            case Op::v_sub_f32: vec2(Opc::FSub); return;
            case Op::v_subrev_f32: vec2(Opc::FSub, true); return;
            case Op::v_mul_f32: vec2(Opc::FMul); return;
            case Op::v_mul_legacy_f32: vec2(Opc::FMulLegacy); return;
            case Op::v_min_f32: vec2(Opc::FMin); return;
            case Op::v_max_f32: vec2(Opc::FMax); return;
            case Op::v_fmac_f32: {  // dst = src0 * src1 + dst, fused
                Val a = vsrc(0), b = vsrc(1);
                Val acc = Val::v(in->dst[0].enc - 256);
                Val d = vdst_begin();
                L(Opc::FMa, d, a, b, acc);
                vdst_end(d);
                return;
            }
            case Op::v_cndmask_b32: {  // dst = mask ? src1 : src0
                // a mask known to be empty (built from constants): src0, and src1 is not read at all
                if (!wave && in->src[2].enc <= 104 && st.s[in->src[2].enc].v == View::MaskLo && st.s[in->src[2].enc].known &&
                    st.s[in->src[2].enc].value == 0 && !in->has_dpp && !in->has_sdwa) {
                    if (in->src[0].enc == in->dst[0].enc && !in->src[0].neg && !in->src[0].abs && !in->clamp && !in->omod) return;  // itself
                    if (g.stage == HwStage::PS && in->src[0].is_vgpr() && bary.count(bary_of(in->src[0].enc - 256)) | bary.count(bary_of(in->src[0].enc - 256) - 1)) {
                        // a copy of a barycentric register: an alias, no host value (only interpolation reads it)
                        vgpr_alias[in->dst[0].enc - 256] = bary_of(in->src[0].enc - 256);
                        alias_now = true;
                        return;
                    }
                    Val a = vsrc(0), d = vdst_begin();
                    L(Opc::Copy, d, a);
                    vdst_end(d);
                    return;
                }
                // three-operand form: abs/neg of an operand are sign-bit operations on its bits (the select itself is
                // not float arithmetic; the emitter applies modifiers only to float reads, so they are made explicit
                // here: before translator 14 they were dropped; tests/gfx/umask)
                Val a = sign_mods(vsrc(0)), b = sign_mods(vsrc(1)), m = mask_bit(in->src[2]);
                Val d = vdst_begin();
                L(Opc::Select, d, b, a, m);
                vdst_end(d);
                return;
            }
            case Op::v_cvt_f32_u32: vec1(Opc::UToF); return;
            case Op::v_cvt_f32_i32: vec1(Opc::SToF); return;
            case Op::v_cvt_u32_f32: vec1(Opc::FToU); return;
            case Op::v_cvt_i32_f32: vec1(Opc::FToS); return;
            case Op::v_sqrt_f32: vec1(Opc::FSqrt); return;
            case Op::v_rsq_f32: vec1(Opc::FRsq); return;
            case Op::v_rcp_f32: case Op::v_rcp_iflag_f32: vec1(Opc::FRcp); return;
            case Op::v_floor_f32: vec1(Opc::FFloor); return;
            case Op::v_ceil_f32: vec1(Opc::FCeil); return;
            case Op::v_trunc_f32: vec1(Opc::FTrunc); return;
            case Op::v_rndne_f32: vec1(Opc::FRoundEven); return;
            case Op::v_fract_f32: vec1(Opc::FFract); return;
            case Op::v_fma_f32: vec3(Opc::FMa); return;
            case Op::v_pk_fmac_f16: pk_fmac(); return;
            case Op::v_bfe_u32: case Op::v_bfe_i32: {  // offset and width are 5 bits each
                Val a = vsrc(0), b = vsrc(1), c = use32(in->src[2]);
                Val w = tmp(), d = vdst_begin();
                L(Opc::And, w, c, Val::imm(31));
                L(in->op == Op::v_bfe_u32 ? Opc::BfeU : Opc::BfeS, d, a, b, w);
                vdst_end(d);
                return;
            }
            case Op::v_perm_b32: vec3(Opc::PermB); return;
            // legacy multiply-add: product and sum rounded separately (not fused)
            case Op::v_mac_f32: {
                Val a = vsrc(0), b = vsrc(1);
                Val acc = Val::v(in->dst[0].enc - 256);
                Val t = tmp(), d = vdst_begin();
                L(Opc::FMul, t, a, b);
                L(Opc::FAdd, d, t, acc);
                vdst_end(d);
                return;
            }
            case Op::v_mad_f32: vec3x(Opc::FMul, Opc::FAdd); return;
            // the literal K is the third operand: fmamk d = a * K + b, fmaak d = a * b + K (madmk/madak: not fused)
            case Op::v_fmamk_f32: case Op::v_madmk_f32: {
                Val a = vsrc(0), b = vsrc(1), k = use32(in->src[2]);
                Val d = vdst_begin();
                if (in->op == Op::v_fmamk_f32) {
                    L(Opc::FMa, d, a, k, b);
                } else {
                    Val t = tmp();
                    L(Opc::FMul, t, a, k);
                    L(Opc::FAdd, d, t, b);
                }
                vdst_end(d);
                return;
            }
            case Op::v_fmaak_f32: vec3(Opc::FMa); return;
            case Op::v_madak_f32: vec3x(Opc::FMul, Opc::FAdd); return;
            case Op::v_log_f32: vec1(Opc::FLog2); return;
            case Op::v_exp_f32: vec1(Opc::FExp2); return;
            // cube-map projection of the direction (S0, S1, S2) = (x, y, z), the instruction set's definitions (README 10.6)
            case Op::v_cubeid_f32: case Op::v_cubesc_f32: case Op::v_cubetc_f32: case Op::v_cubema_f32:
                // (the wave model since translator 54: the same per-lane functions, tests/cubealu in both models)
                if (!g.paired_derivatives) images_wave_gate(gfx10::name(in->op), true);
                if (in->omod) {
                    // CubeID is 0..5, so scaling it in an explicitly non-IEEE packet cannot
                    // produce a denormal or negative zero. Projected coordinates have no such bound.
                    if (g.ieee_mode || (g.float_mode & 0x20)) omod_done = true;
                    else if (!g.offline || in->op != Op::v_cubeid_f32)
                        refuse(std::string(n) + " with a mode-dependent cube output modifier");
                }
                vec3(in->op == Op::v_cubeid_f32 ? Opc::CubeId : in->op == Op::v_cubesc_f32 ? Opc::CubeSc : in->op == Op::v_cubetc_f32 ? Opc::CubeTc : Opc::CubeMa);
                return;
            case Op::v_sin_f32: vec1(Opc::FSinRev); return;
            case Op::v_cos_f32: vec1(Opc::FCosRev); return;
            case Op::v_cvt_f32_f16: {
                if (in->vop3 && in->opsel) refuse("v_cvt_f32_f16 of the high half");
                vec1(Opc::F16ToF32);
                return;
            }
            case Op::v_cvt_f16_f32: {
                if (in->vop3 && in->opsel) refuse("v_cvt_f16_f32 into the high half");
                vec1(f16_round());
                return;
            }
            case Op::v_cvt_pkrtz_f16_f32: vec2(Opc::PackF16Rtz); return;
            case Op::v_fma_mix_f32: case Op::v_fma_mixlo_f16: case Op::v_fma_mixhi_f16: {
                // fused a * b + c where each operand is f32 or the f16 half op_sel picks (op_sel_hi says which);
                // neg_lo negates, neg_hi takes the absolute value; mixlo/mixhi round to f16 into one half of the result
                uint32_t w = in->raw[0], w1 = in->raw[1];
                uint32_t opsel = w >> 11 & 7, opsel_hi = (w1 >> 27 & 3) | (w >> 14 & 1) << 2, neg = w1 >> 29 & 7, absm = w >> 8 & 7;
                bool clamp = w >> 15 & 1;
                Val v3[3];
                for (int k = 0; k < 3; k++) {
                    const Operand& o = in->src[k];
                    Val x = use32(o);
                    x.neg = x.abs = false;
                    Val v = x;
                    if (opsel_hi >> k & 1) {
                        Val h = tmp(), f = tmp();
                        if (o.is_const() && o.enc != reg::literal) {
                            // an inline constant read as a half: floats as their half encoding, integers as the bits
                            static const uint16_t f16[9] = {0x3800, 0xb800, 0x3c00, 0xbc00, 0x4000, 0xc000, 0x4400, 0xc400, 0x3118};
                            h = Val::imm(o.enc >= reg::f_0_5 && o.enc <= reg::inv_2pi ? f16[o.enc - reg::f_0_5] : o.const_bits() & 0xffff);
                        } else if (opsel >> k & 1) {
                            L(Opc::LShr, h, x, Val::imm(16));
                        } else {
                            L(Opc::And, h, x, Val::imm(0xffff));
                        }
                        L(Opc::F16ToF32, f, h);
                        v = f;
                    }
                    v.abs = absm >> k & 1, v.neg = neg >> k & 1;
                    v3[k] = v;
                }
                Val r = tmp();
                L(Opc::FMa, r, v3[0], v3[1], v3[2]);
                if (clamp) {
                    Val c = tmp();
                    L(Opc::FSat, c, r);
                    r = c;
                }
                Val d = def32(in->dst[0]);
                if (in->op == Op::v_fma_mix_f32) {
                    L(Opc::Copy, d, r);
                } else {
                    Val h = tmp(), keep = tmp(), part = tmp(), out = tmp();
                    L(f16_round(), h, r);
                    bool hi = in->op == Op::v_fma_mixhi_f16;
                    L(Opc::And, keep, d, Val::imm(hi ? 0xffffu : 0xffff0000u)).aux = 0x80;  // 0x80: reads the old value only to keep its other half
                    if (hi) L(Opc::Shl, part, h, Val::imm(16));
                    else L(Opc::And, part, h, Val::imm(0xffff));
                    L(Opc::Or, out, keep, part);
                    L(Opc::Copy, d, out);
                }
                return;
            }
            case Op::v_bfm_b32: {  // ((1 << a[4:0]) - 1) << b[4:0]
                Val a = vsrc(0), b = vsrc(1);
                Val c = tmp(), one = tmp(), m = tmp(), s5 = tmp(), d = vdst_begin();
                L(Opc::And, c, a, Val::imm(31));
                L(Opc::Shl, one, Val::imm(1), c);
                L(Opc::Sub, m, one, Val::imm(1));
                L(Opc::And, s5, b, Val::imm(31));
                L(Opc::Shl, d, m, s5);
                vdst_end(d);
                return;
            }
            // two 32-bit values packed into 16-bit halves: integers saturated, floats normalised (round to nearest even)
            case Op::v_cvt_pk_u16_u32: case Op::v_cvt_pk_i16_i32: case Op::v_cvt_pknorm_u16_f32: case Op::v_cvt_pknorm_i16_f32: {
                if (in->clamp || in->omod) refuse(std::string(n) + " with clamp or an output modifier");
                Val a = vsrc(0), b = vsrc(1);
                Val h[2];
                for (int k = 0; k < 2; k++) {
                    Val x = k ? b : a, r = tmp();
                    if (in->op == Op::v_cvt_pk_u16_u32) {
                        L(Opc::UMin, r, x, Val::imm(0xffff));
                    } else if (in->op == Op::v_cvt_pk_i16_i32) {
                        Val t = tmp();
                        L(Opc::SMin, t, x, Val::imm(32767));
                        L(Opc::SMax, r, t, Val::imm(0xffff8000u));
                    } else {
                        L(in->op == Op::v_cvt_pknorm_u16_f32 ? Opc::NormU16 : Opc::NormS16, r, x);
                    }
                    h[k] = r;
                }
                Val l16 = tmp(), h16 = tmp(), d = vdst_begin();
                L(Opc::And, l16, h[0], Val::imm(0xffff));
                L(Opc::Shl, h16, h[1], Val::imm(16));
                L(Opc::Or, d, l16, h16);
                vdst_end(d);
                return;
            }
            case Op::v_pack_b32_f16: {
                // the low halves of two operands (op_sel: the high half of src0 / src1) into one dword
                if (in->opsel & 8) refuse("v_pack_b32_f16 with op_sel on the result");
                if (in->src[0].neg || in->src[0].abs || in->src[1].neg || in->src[1].abs || in->clamp) refuse("v_pack_b32_f16 with modifiers on the halves");
                Val a = vsrc(0), b = vsrc(1);
                Val l16 = tmp(), h16 = tmp(), ta = tmp(), tb = tmp(), d = vdst_begin();
                L(Opc::LShr, ta, a, Val::imm(in->opsel & 1 ? 16 : 0));
                L(Opc::LShr, tb, b, Val::imm(in->opsel & 2 ? 16 : 0));
                L(Opc::And, l16, ta, Val::imm(0xffff));
                L(Opc::Shl, h16, tb, Val::imm(16));
                L(Opc::Or, d, l16, h16);
                vdst_end(d);
                return;
            }
            case Op::v_cvt_f32_ubyte0: case Op::v_cvt_f32_ubyte1: case Op::v_cvt_f32_ubyte2: case Op::v_cvt_f32_ubyte3: {
                uint32_t sh = 8 * (uint32_t)((int)in->op - (int)Op::v_cvt_f32_ubyte0);
                Val a = vsrc(0);
                Val t1 = tmp(), t2 = tmp(), d = vdst_begin();
                L(Opc::LShr, t1, a, Val::imm(sh));
                L(Opc::And, t2, t1, Val::imm(0xff));
                L(Opc::UToF, d, t2);
                vdst_end(d);
                return;
            }
            case Op::v_bfi_b32: vec3(Opc::Bfi); return;
            case Op::v_xor3_b32: vec3x(Opc::Xor, Opc::Xor); return;
            case Op::v_xnor_b32: {
                Val a = vsrc(0), b = vsrc(1);
                Val t = tmp(), d = vdst_begin();
                L(Opc::Xor, t, a, b);
                L(Opc::Not, d, t);
                vdst_end(d);
                return;
            }
            case Op::v_alignbit_b32: vec3(Opc::AlignBit); return;
            case Op::v_alignbyte_b32: {
                Val a = vsrc(0), b = vsrc(1), c = use32(in->src[2]);
                Val t1 = tmp(), t2 = tmp(), d = vdst_begin();
                L(Opc::And, t1, c, Val::imm(3));
                L(Opc::Shl, t2, t1, Val::imm(3));
                L(Opc::AlignBit, d, a, b, t2);
                vdst_end(d);
                return;
            }
            case Op::v_ffbh_u32: vec1(Opc::Ffbh); return;
            case Op::v_ffbh_i32: vec1(Opc::FfbhS); return;
            case Op::v_ffbl_b32: vec1(Opc::FindLsb); return;
            case Op::v_bfrev_b32: vec1(Opc::BitRev); return;
            case Op::v_bcnt_u32_b32: vec3x_from2(Opc::PopCnt, Opc::Add); return;
            case Op::v_mul_u32_u24: case Op::v_mad_u32_u24: case Op::v_mul_i32_i24: case Op::v_mad_i32_i24: {
                bool sgn = in->op == Op::v_mul_i32_i24 || in->op == Op::v_mad_i32_i24;
                bool mad = in->op == Op::v_mad_u32_u24 || in->op == Op::v_mad_i32_i24;
                Val a = vsrc(0), b = vsrc(1), c = mad ? use32(in->src[2]) : Val{};
                Val ta = tmp(), tb = tmp(), d = vdst_begin();
                if (sgn) {
                    Val a1 = tmp(), b1 = tmp();
                    L(Opc::Shl, a1, a, Val::imm(8));
                    L(Opc::AShr, ta, a1, Val::imm(8));
                    L(Opc::Shl, b1, b, Val::imm(8));
                    L(Opc::AShr, tb, b1, Val::imm(8));
                } else {
                    L(Opc::And, ta, a, Val::imm(0xffffff));
                    L(Opc::And, tb, b, Val::imm(0xffffff));
                }
                if (mad) {
                    Val t = tmp();
                    L(Opc::Mul, t, ta, tb);
                    L(Opc::Add, d, t, c);
                } else {
                    L(Opc::Mul, d, ta, tb);
                }
                vdst_end(d);
                return;
            }
            case Op::v_med3_u32: case Op::v_med3_i32: {
                bool sgn = in->op == Op::v_med3_i32;
                Val a = vsrc(0), b = vsrc(1), c = use32(in->src[2]);
                Val lo = tmp(), hi = tmp(), m = tmp(), d = vdst_begin();
                L(sgn ? Opc::SMin : Opc::UMin, lo, a, b);
                L(sgn ? Opc::SMax : Opc::UMax, hi, a, b);
                L(sgn ? Opc::SMin : Opc::UMin, m, hi, c);
                L(sgn ? Opc::SMax : Opc::UMax, d, lo, m);
                vdst_end(d);
                return;
            }
            case Op::v_add3_u32: vec3x(Opc::Add, Opc::Add); return;       // a + b + c
            case Op::v_lshl_add_u32: vec3x(Opc::Shl, Opc::Add); return;   // (a << b) + c
            case Op::v_add_lshl_u32: vec3x(Opc::Add, Opc::Shl); return;   // (a + b) << c
            case Op::v_lshl_or_b32: vec3x(Opc::Shl, Opc::Or); return;     // (a << b) | c
            case Op::v_or3_b32: vec3x(Opc::Or, Opc::Or); return;          // a | b | c
            case Op::v_and_or_b32: vec3x(Opc::And, Opc::Or); return;      // (a & b) | c
            case Op::v_xad_u32: vec3x(Opc::Xor, Opc::Add); return;        // (a ^ b) + c
            case Op::v_min3_f32: vec3x(Opc::FMin, Opc::FMin); return;
            case Op::v_min3_f16: case Op::v_max3_f16: case Op::v_med3_f16: extrema3_half(); return;
            case Op::v_max3_f32: vec3x(Opc::FMax, Opc::FMax); return;
            case Op::v_min3_u32: vec3x(Opc::UMin, Opc::UMin); return;
            case Op::v_max3_u32: vec3x(Opc::UMax, Opc::UMax); return;
            case Op::v_min3_i32: vec3x(Opc::SMin, Opc::SMin); return;
            case Op::v_max3_i32: vec3x(Opc::SMax, Opc::SMax); return;
            case Op::v_med3_f32: {  // the middle one: max(min(a, b), min(max(a, b), c))
                Val a = vsrc(0), b = vsrc(1), c = use32(in->src[2]);
                Val lo = tmp(), hi = tmp(), m = tmp(), d = vdst_begin();
                L(Opc::FMin, lo, a, b);
                L(Opc::FMax, hi, a, b);
                L(Opc::FMin, m, hi, c);
                L(Opc::FMax, d, lo, m);
                vdst_end(d);
                return;
            }
            default: refuse(n);
        }
    }

    // ---- 10.1: must-facts between lane masks and validity windows (translator 21; lane and quad model only) ----
    // Invariant at every program point, for every execution and every lane i (README.md 10.1, "Invariants"):
    //  (1) every pair a <= b of State::sub holds for the console's values of a and b;
    //  (2) a register p without an entry in State::win holds the console's value (lane mask: the lane's bit; data:
    //      the number); with entries, it does in lane i whenever some window (r, q) of p has i in r and not in q;
    //  (3) nothing else differs from the console (as before translator 21).
    // A register p with windows is "partial". Only the instructions of facts_listed() may read a partial register (or a
    // partial SCC); their result's windows are computed by facts_rule from the operands' windows before the instruction;
    // every other reader is refused (facts_precheck). Writes first drop every pair and window that names a written
    // register (facts_after), then the rule adds. EXEC and VCC never become partial.
    struct Valid {
        bool full = true;
        std::vector<uint16_t> w;  // r << 8 | q, sorted
    };
    static Valid valid_common(const Valid& a, const Valid& b) {
        if (a.full) return b;
        if (b.full) return a;
        Valid r;
        r.full = false;
        std::set_intersection(a.w.begin(), a.w.end(), b.w.begin(), b.w.end(), std::back_inserter(r.w));
        return r;
    }
    static Valid valid_reg(const State& s, uint32_t p) {
        Valid v;
        auto lo = std::lower_bound(s.win.begin(), s.win.end(), p << 16);
        for (auto it = lo; it != s.win.end() && (*it >> 16) == p; ++it) v.full = false, v.w.push_back((uint16_t)(*it & 0xffff));
        return v;
    }
    static bool partial_reg(const State& s, uint32_t p) {
        auto lo = std::lower_bound(s.win.begin(), s.win.end(), p << 16);
        return lo != s.win.end() && (*lo >> 16) == p;
    }
    // A final retry for compute/mesh lanes (not pixel wave projections).
    // The exactness windows are facts about native mask bits.
    bool local_vcc_validity() const {
        return copied_exclusion && !wave && W == 64 && (g.stage == HwStage::CS || g.stage == HwStage::MS);
    }
    static bool valid_in_exec(const State& s, uint32_t r) {
        Valid v = valid_reg(s, r);
        if (v.full) return true;
        for (uint16_t x : v.w)
            if ((x & 0xff) == kNo && le(s, reg::exec_lo, x >> 8)) return true;
        return false;
    }
    // the scalar registers an operand reads
    int op_regs(const Operand& o, uint32_t r[16]) const {
        if (o.is_const() || o.enc > reg::exec_hi) return 0;
        uint32_t n = std::max<uint32_t>(o.width, 1);
        int k = 0;
        for (uint32_t i = 0; i < n && i < 16 && o.enc + i <= reg::exec_hi; i++) r[k++] = o.enc + i;
        return k;
    }
    // as_mask: the reading of the lowering's lane path (mask_bit): a uniform mask is read through its lane bit m<r>,
    // whose windows are kept apart from those of its number (kLb)
    Valid valid_op(const State& s, const Operand& o, bool as_mask = false) const {
        if (as_mask && numeric_or_mask(s,o)) return {};
        if (as_mask && o.enc <= 105 && umask_in(s, o.enc)) return valid_reg(s, kLb + o.enc);
        uint32_t r[16];
        Valid v;
        int n = op_regs(o, r);
        for (int i = 0; i < n; i++) v = valid_common(v, valid_reg(s, r[i]));
        // the high register of a lane mask pair (wave64): the pair's windows are on its low register
        if (W == 64 && o.width == 1 && o.enc > 0 && o.enc <= 105 && s.s[o.enc].v == View::MaskHi) v = valid_common(v, valid_reg(s, o.enc - 1));
        return v;
    }
    // The fact name of a mask operand, -1 for none (a number, a constant other than 0)
    int fname(const State& s, const Operand& o) const {
        if (o.enc == reg::exec_lo) return reg::exec_lo;
        if (o.enc == reg::vcc_lo) return (s.s[reg::vcc_lo].v == View::MaskLo) ? reg::vcc_lo : -1;
        if (o.enc == reg::vcc_hi && W == 32) return s.s[reg::vcc_hi].v == View::MaskLo ? reg::vcc_hi : -1;
        if (o.enc == reg::zero || (o.enc == reg::literal && o.lit == 0)) return kZ;
        if (o.enc <= 105 && (W == 32 || o.enc <= 104) && (s.s[o.enc].v == View::MaskLo || umask_in(s, o.enc))) return o.enc;
        return -1;
    }
    static bool has_pair(const State& s, int a, int b) {
        return std::binary_search(s.sub.begin(), s.sub.end(), (uint16_t)(a << 8 | b));
    }
    // a <= b known (the empty mask is in everything; everything is in itself)
    static bool le(const State& s, int a, int b) {
        if (a < 0 || b < 0) return false;
        return a == b || a == kZ || has_pair(s, a, kZ) || has_pair(s, a, b);
    }
    // What a rule adds after the kill. Every name is marked as the value AFTER the instruction (a result: the
    // destination, EXEC when written) or BEFORE it (an operand, a name copied from the pre-state facts): a name of the
    // second kind that the instruction writes refers to a value that no longer exists, and the fact is dropped.
    struct NewPair {
        uint8_t a, b;
        bool a_new, b_new;
    };
    struct NewWin {
        uint32_t p;
        uint8_t r, q;
        bool r_new, q_new = false;
    };
    struct FactAdds {
        std::vector<NewPair> sub;
        std::vector<std::pair<uint32_t, Valid>> valid;  // result register -> validity (operand names: pre-state)
        std::vector<NewWin> xwin;                       // windows of other registers re-stated for the result's name
    };
    FactAdds fadd;
    bool scc_partial_ok = false;  // the instruction being lowered may read a partial SCC (s_cselect)
    std::vector<std::pair<uint32_t, RegView>> fact_snap;  // views of the named registers before the instruction
    bool rows_lb = false;  // facts_rule: computing the lane-bit windows of a uniform-mask result (no facts added)
    void add_pair(int a, int b, bool a_new, bool b_new) {
        if (rows_lb) return;
        if (a < 0 || b < 0 || a == b || a == kZ) return;
        fadd.sub.push_back({(uint8_t)a, (uint8_t)b, a_new, b_new});
    }
    // result d <= operand x, and d <= everything above x (pre-state)
    void add_le(const State& s, int d, int x) {
        if (d < 0 || x < 0) return;
        add_pair(d, x, true, false);
        for (uint16_t e : s.sub)
            if ((e >> 8) == x) add_pair(d, e & 0xff, true, false);
    }
    // operand x <= result d, and everything below x (pre-state)
    void add_ge(const State& s, int d, int x) {
        if (d < 0 || x < 0) return;
        add_pair(x, d, false, true);
        if (x == kZ) return;
        for (uint16_t e : s.sub)
            if ((e & 0xff) == x) add_pair(e >> 8, d, false, true);
    }
    // result d is the old value of x (a copy): every pair of x holds for d (not d = x: x is about to change)
    void add_copy(const State& s, int d, int x) {
        if (rows_lb) return;
        if (d < 0 || x < 0) return;
        for (uint16_t e : s.sub) {
            if ((e >> 8) == x) add_pair(d, e & 0xff, true, false);
            if ((e & 0xff) == x) add_pair(e >> 8, d, false, true);
        }
        // and every window that names x holds with d in its place
        for (uint32_t e : s.win) {
            if ((e >> 8 & 0xff) == (uint32_t)x) fadd.xwin.push_back({e >> 16, (uint8_t)d, (uint8_t)(e & 0xff), true});
            // An exact copy of an exclusion mask preserves the difference
            // r \ q as r \ d too. q_new distinguishes the post-copy name
            // from one the copy writes away; only the final retry uses it.
            if (copied_exclusion && (e & 0xff) == (uint32_t)x && (e >> 8 & 0xff) != (uint32_t)x)
                fadd.xwin.push_back({e >> 16, (uint8_t)(e >> 8), (uint8_t)d, false, true});
        }
    }
    // result n is a subset of its old value (EXEC narrowed, s_and n, n, x): windows (r = n, q) of other registers stay
    void keep_narrowed(const State& s, int n) {
        if (rows_lb) return;
        for (uint32_t e : s.win)
            if ((e >> 8 & 0xff) == (uint32_t)n) fadd.xwin.push_back({e >> 16, (uint8_t)n, (uint8_t)(e & 0xff), true});
    }
    static bool facts_listed(Op op) {
        switch (op) {
            case Op::s_mov_b32: case Op::s_mov_b64: case Op::s_not_b32: case Op::s_not_b64:
            case Op::s_and_b32: case Op::s_and_b64: case Op::s_or_b32: case Op::s_or_b64: case Op::s_xor_b32: case Op::s_xor_b64:
            case Op::s_andn2_b32: case Op::s_andn2_b64: case Op::s_orn2_b32: case Op::s_orn2_b64: case Op::s_nand_b32: case Op::s_nand_b64:
            case Op::s_nor_b32: case Op::s_nor_b64: case Op::s_xnor_b32: case Op::s_xnor_b64:
            case Op::s_and_saveexec_b64: case Op::s_and_saveexec_b32: case Op::s_or_saveexec_b64: case Op::s_or_saveexec_b32:
            case Op::s_andn2_saveexec_b64: case Op::s_andn2_saveexec_b32: case Op::s_andn1_saveexec_b64: case Op::s_andn1_saveexec_b32:
            case Op::s_xor_saveexec_b64: case Op::s_xor_saveexec_b32: case Op::s_orn2_saveexec_b64: case Op::s_orn2_saveexec_b32:
            case Op::s_nand_saveexec_b64: case Op::s_nand_saveexec_b32: case Op::s_nor_saveexec_b64: case Op::s_nor_saveexec_b32:
            case Op::s_xnor_saveexec_b64: case Op::s_xnor_saveexec_b32: case Op::s_orn1_saveexec_b64: case Op::s_orn1_saveexec_b32:
            case Op::s_andn2_wrexec_b64: case Op::s_andn2_wrexec_b32: case Op::s_andn1_wrexec_b64: case Op::s_andn1_wrexec_b32:
            case Op::s_cmp_eq_i32: case Op::s_cmp_lg_i32: case Op::s_cmp_gt_i32: case Op::s_cmp_ge_i32: case Op::s_cmp_lt_i32: case Op::s_cmp_le_i32:
            case Op::s_cmp_eq_u32: case Op::s_cmp_lg_u32: case Op::s_cmp_gt_u32: case Op::s_cmp_ge_u32: case Op::s_cmp_lt_u32: case Op::s_cmp_le_u32:
            case Op::s_cmpk_eq_u32: case Op::s_cmpk_lg_u32: case Op::s_cmpk_gt_u32: case Op::s_cmpk_ge_u32: case Op::s_cmpk_lt_u32: case Op::s_cmpk_le_u32:
            case Op::s_cmpk_eq_i32: case Op::s_cmpk_lg_i32: case Op::s_cmpk_gt_i32: case Op::s_cmpk_ge_i32: case Op::s_cmpk_lt_i32: case Op::s_cmpk_le_i32:
            case Op::s_bitcmp0_b32: case Op::s_bitcmp1_b32:
            case Op::s_cselect_b32: case Op::s_cselect_b64:
                return true;
            default: return false;
        }
    }
    static bool reads_dst(const Inst& i) {
        // SOPK reads its destination (s_addk, s_mulk, s_cmovk, s_cmpk); so do conditional moves and bit sets
        return (i.fmt == gfx10::Fmt::SOPK && i.op != Op::s_movk_i32 && i.op != Op::s_getreg_b32 && i.op != Op::s_setreg_b32 &&
                i.op != Op::s_setreg_imm32_b32 && i.op != Op::s_call_b64) || i.op == Op::s_cmov_b32 || i.op == Op::s_cmov_b64 || i.op == Op::s_bitset0_b32 ||
               i.op == Op::s_bitset0_b64 || i.op == Op::s_bitset1_b32 || i.op == Op::s_bitset1_b64;
    }
    [[noreturn]] void refuse_partial(const char* what) {
        // (lane model only: the wave model, where a mask is its dwords, is tried next for a compute program)
        cross_lane(sfmt("%s that is undefined on some paths is read where that matters", what));
    }
    // Edge proofs select a view and its validity windows at the join. A read here still needs a valid value.
    // Before the instruction: refuse a reader of a partial value that no rule covers; note the named registers' views.
    // Native mesh output indices are group-thread indices (SDK mesh
    // shader contract). A later primitive-count broadcast can be proved
    // no larger than the count used to initialize primitive indices.
    // This is a compile-only guard implication, not a replacement of
    // LDS loads, barriers, or any native instruction. P-const is the
    // existing lane-model premise for memory this shader never writes.
    bool prove_mesh_primitive_guard() {
        if(wave||W!=64||g.stage!=HwStage::MS||g.threads[0]!=128||g.threads[1]!=1||g.threads[2]!=1)return false;
        auto fail=[&](const char* why){if(getenv("XS_FACTS"))fprintf(stderr,"mesh primitive guard proof: %s\n",why);return false;};
        size_t N=insts.size();
        for(size_t k=0;k<N;++k)if(insts[k].op==Op::s_endpgm){N=k+1;break;}
        auto op=[&](size_t k,Op x){return k<N&&insts[k].op==x;};
        auto con=[](const Operand& o,uint32_t x){return !o.neg&&!o.abs&&o.is_const()&&o.const_bits()==x;};
        auto wr=[&](size_t k,unsigned r,unsigned w=1){
            for(unsigned j=0;j<insts[k].ndst;++j){const auto& d=insts[k].dst[j];if(ranges_overlap(r,w,d.enc,std::max<unsigned>(d.width,1)))return true;}
            return false;
        };
        auto last=[&](unsigned r,size_t k,size_t lo){while(k>lo){--k;if(wr(k,r))return k;}return SIZE_MAX;};
        auto dst=[&](size_t k,unsigned r){return k<N&&insts[k].ndst==1&&insts[k].dst[0].enc==r;};
        auto src=[&](size_t k,unsigned j,unsigned r){return k<N&&j<insts[k].nsrc&&insts[k].src[j].enc==r;};
        auto mov=[&](size_t k,unsigned d,unsigned s){return op(k,Op::s_mov_b64)&&dst(k,d)&&src(k,0,s)&&insts[k].dst[0].width==2&&insts[k].src[0].width==2;};
        auto exec_const=[&](size_t k,uint32_t v){return op(k,Op::s_mov_b64)&&dst(k,reg::exec_lo)&&insts[k].src[0].enc==(v==1?reg::int_first:reg::neg_first);};
        auto vmov=[&](size_t k,unsigned d,unsigned s){return op(k,Op::v_mov_b32)&&dst(k,d)&&src(k,0,s)&&
            !insts[k].has_sdwa&&!insts[k].has_dpp&&!insts[k].has_dpp8&&!insts[k].vop3&&!insts[k].omod&&!insts[k].opsel&&!insts[k].clamp;};
        auto vzero=[&](size_t k,unsigned d){return op(k,Op::v_mov_b32)&&dst(k,d)&&con(insts[k].src[0],0)&&
            !insts[k].has_sdwa&&!insts[k].has_dpp&&!insts[k].has_dpp8&&!insts[k].vop3&&!insts[k].omod&&!insts[k].opsel&&!insts[k].clamp;};
        auto branch_to=[&](size_t k,Op x,size_t dest){return op(k,x)&&dest<N&&insts[k].target==insts[dest].offset;};
        auto exact_ds=[&](size_t k,Op x){return op(k,x)&&!insts[k].gds;};
        auto scalar=[&](unsigned r){return r<=105;};
        auto ordinary=[&](const Operand& r){return scalar(r.enc)&&r.width==1;};
        // Find the canonical wave-zero lane-zero LDS publication of the
        // per-group input. Neither the other wave nor another lane may
        // write/read that value in advance of the shared barrier.
        size_t a=0;
        while(a<std::min<size_t>(N,16)&&!exec_const(a,1)){
            const char* name=gfx10::name(insts[a].op);
            if(!(starts(name,"v_nop")||insts[a].op==Op::s_inst_prefetch||insts[a].op==Op::s_nop))return fail("prefix before group publication");
            ++a;
        }
        if(a+13>=N||!exec_const(a,1)||!op(a+1,Op::s_mov_b64)||!src(a+1,0,reg::exec_lo)||
            !op(a+2,Op::s_and_b32)||!src(a+2,0,3)||!con(insts[a+2].src[1],0x0f000000u)||
            !branch_to(a+3,Op::s_cbranch_scc1,a+10)||!op(a+4,Op::v_lshrrev_b32)||
            !exact_ds(a+6,Op::ds_write_b32)||!op(a+7,Op::s_waitcnt_depctr)||!op(a+8,Op::s_barrier)||
            !branch_to(a+9,Op::s_branch,a+13)||!op(a+10,Op::s_barrier)||!exact_ds(a+12,Op::ds_read_b32))return fail("initial LDS shape");
        unsigned saved=insts[a+1].dst[0].enc, vInput=insts[a+4].dst[0].enc;
        unsigned wa=insts[a+6].src[0].enc,ra=insts[a+12].src[0].enc;
        if(saved>104||insts[a+1].dst[0].width!=2||!insts[a+4].dst[0].is_vgpr()||!src(a+4,1,vInput)||
            insts[a+4].has_sdwa||insts[a+4].has_dpp||insts[a+4].has_dpp8||insts[a+4].opsel||insts[a+4].omod||insts[a+4].clamp||insts[a+4].src[1].neg||insts[a+4].src[1].abs||!con(insts[a+4].src[0],7)||!vzero(a+5,wa)||!src(a+6,1,vInput)||!vzero(a+11,ra)||
            !dst(a+12,vInput)||wa==vInput||ra==vInput||insts[a+6].imm!=insts[a+12].imm||insts[a+6].imm<0||(insts[a+6].imm&3))return fail("initial LDS operands");
        for(size_t k=0;k<N;++k)if(insts[k].is_branch()){
            size_t d=index_of(insts[k].target);
            if(d>a&&d<a+13&&k!=a+3)return fail("entry to group publication");
        }
        auto plain=[&](size_t k){const Inst& i=insts[k];for(unsigned j=0;j<i.nsrc;++j)if(i.src[j].neg||i.src[j].abs)return false;return !i.has_sdwa&&!i.has_dpp&&!i.has_dpp8&&!i.opsel&&!i.omod&&!i.clamp;};
        // The two native mask sites must have the same unchanged
        // group-index operand and full EXEC at each comparison.
        size_t ex=SIZE_MAX;
        for(size_t k=in_index+1;k<N;++k)if(op(k,Op::v_cmpx_gt_i32)&&plain(k)&&k&&!leaders.count(insts[k].offset)&&exec_const(k-1,0xffffffffu)&&
            ordinary(insts[k].src[0])&&insts[k].src[1].is_vgpr()){
            bool prim=false;for(size_t j=k+1;j<std::min(N,k+16);++j)if(op(j,Op::exp)&&insts[j].exp_target==20)prim=true;
            if(prim){if(ex!=SIZE_MAX)return fail("multiple primitive export bounds");ex=k;}
        }
        if(ex==SIZE_MAX)return fail("primitive export bound");
        unsigned bc=insts[ex].src[0].enc, vi=insts[ex].src[1].enc, ac=reg::none;size_t sel=SIZE_MAX;
        for(size_t k=a+13;k<in_index;++k)if(op(k,Op::s_cselect_b32)&&dst(k,bc)){
            const Operand& x=insts[k].src[0],&y=insts[k].src[1];
            const Operand& c=con(x,0)?y:x;
            if(!(con(x,0)||con(y,0))||!ordinary(c)||c.enc==bc||sel!=SIZE_MAX)return fail("count select");
            sel=k;ac=c.enc;
        }
        if(sel==SIZE_MAX)return fail("no initial export count");
        size_t add=last(ac,sel,a+13), ext=add==SIZE_MAX?SIZE_MAX:last(ac,add,a+13);
        if(add==SIZE_MAX||ext==SIZE_MAX||!op(add,Op::s_add_u32)||!src(add,0,ac)||!con(insts[add].src[1],1)||
            !op(ext,Op::s_bfe_u32)||!insts[ext].src[1].is_const())return fail("bounded primitive count");
        uint32_t field=insts[ext].src[1].const_bits(),width=field>>16&0x7f,shift=field&31;
        if(!width||width>30||shift+width>32)return fail("signed primitive bound");
        for(size_t k=ext;k<sel;++k)if(insts[k].is_branch())return fail("branch between count definitions");
        size_t ov=SIZE_MAX;
        for(size_t k=in_index+1;k<ex;++k)if(op(k,Op::v_cmpx_gt_u32)&&plain(k)&&src(k,0,ac)&&src(k,1,vi)&&
            !leaders.count(insts[k].offset)&&exec_const(k-1,0xffffffffu)){
            if(ov!=SIZE_MAX)return fail("multiple overwrite bounds");ov=k;
        }
        if(ov==SIZE_MAX)return fail("primitive overwrite bound");
        // Native group index = wave number * 64 + native lane index.
        size_t hi=last(vi,ext,a+13);
        if(hi==SIZE_MAX||hi==0||!op(hi,Op::v_mbcnt_hi_u32_b32)||!op(hi-1,Op::v_mbcnt_lo_u32_b32)||
            !plain(hi)||!plain(hi-1)||!dst(hi-1,vi)||!con(insts[hi-1].src[0],0xffffffffu)||!con(insts[hi].src[0],0xffffffffu)||!src(hi,1,vi)||
            !ordinary(insts[hi-1].src[1]))return fail("group index shape");
        size_t lo=hi-1, sh=last(insts[lo].src[1].enc,lo,a+13);
        if(sh==SIZE_MAX||!op(sh,Op::s_lshl_b32)||!con(insts[sh].src[1],6)||!ordinary(insts[sh].src[0]))return fail("group index wave offset");
        unsigned wn=insts[sh].src[0].enc;size_t wn_def=last(wn,sh,a+13);
        if(wn_def==SIZE_MAX||!op(wn_def,Op::s_bfe_u32)||!src(wn_def,0,3)||!con(insts[wn_def].src[1],0x00040018))return fail("group wave field");
        for(size_t k=0;k<wn_def;++k)if(wr(k,3))return fail("wave system dword changed");
        for(size_t k=hi+1;k<=ex;++k)if(wr(k,vi))return fail("group index changed");
        for(size_t k=a+13;k<=hi;++k)if(insts[k].is_branch())return fail("group index is not unconditional");
        // Bounded forward must-analysis. Only uniform scalar control may
        // split the prefix. A lane-zero vector load from a group-uniform
        // address has the same wave-lane number in both waves.
        struct U {std::bitset<128> s,pending_s;std::bitset<256> v,pending_v;bool reach=false,scc=false,full=false,lane0=false;};
        const size_t begin=a+13;
        // The sibling wave's initial DS read must complete before the
        // first lane-zero observer. No intervening branch or write of
        // this input is used as a proof of its identity.
        bool input_waited=false;
        for(size_t k=begin;k<=ext&&!input_waited;++k){
            if(insts[k].is_branch()||wr(k,vInput))return fail("initial LDS use before wait");
            for(unsigned j=0;j<insts[k].nsrc;++j)if(insts[k].src[j].enc==vInput){
                if(!op(k,Op::v_readfirstlane_b32)||k==begin||!op(k-1,Op::s_waitcnt)||((uint32_t(insts[k-1].imm)>>8)&63)!=0)return fail("initial LDS wait");
                input_waited=true;
            }
        }
        if(!input_waited)return fail("initial LDS input is not observed");
        if(add-begin>256)return fail("count prefix budget");
        std::vector<U> at(add-begin+2);U init;init.reach=true;init.lane0=true;init.v.set(vInput-256);init.s.set(saved);init.s.set(saved+1);
        for(const auto& r:g.root_layout)for(unsigned j=0;j<r.num_user_regs&&r.user_dword+j<g.top_user_dword&&r.user_dword+j<=105;++j)
            if(r.user_dword+j!=3)init.s.set(r.user_dword+j);
        at[0]=init;
        auto merge=[&](size_t k,const U& u){if(k<begin||k>add+1)return false;auto& z=at[k-begin];
            if(!z.reach)z=u;else {z.s&=u.s;z.v&=u.v;z.pending_s|=u.pending_s;z.pending_v|=u.pending_v;z.scc&=u.scc;z.full&=u.full;z.lane0&=u.lane0;}return true;};
        for(size_t k=begin;k<=add;++k){
            U u=at[k-begin];if(!u.reach)continue;const Inst& i=insts[k];const char* nm=gfx10::name(i.op);
            if(opaque_sgpr_use(i)||ends_program(i)||starts(nm,"s_setreg"))return fail("opaque count prefix");
            if((k==lo||k==hi)&&!u.full)return fail("group index EXEC");
            if(i.is_branch()){
                size_t target=index_of(i.target);
                if(target<=k||target>add+1)return fail("count prefix nonforward edge");
                if(i.op==Op::s_branch){if(!merge(target,u))return false;continue;}
                if((i.op!=Op::s_cbranch_scc0&&i.op!=Op::s_cbranch_scc1)||!u.scc)return fail("nonuniform count branch");
                if(!merge(target,u)||!merge(k+1,u))return false;continue;
            }
            auto uniform=[&](const Operand& o){
                if(o.enc==reg::none||o.enc==reg::null||o.is_const())return true;
                if(o.enc==reg::scc)return u.scc;
                for(unsigned j=0;j<std::max<unsigned>(o.width,1);++j){
                    unsigned r=o.enc+j;
                    if(r<=105){if(!u.s.test(r)||u.pending_s.test(r))return false;}
                    else if(r>=256&&r<512){if(!u.v.test(r-256)||u.pending_v.test(r-256))return false;}else return false;
                }return true;
            };
            if(i.op==Op::s_waitcnt){
                uint32_t v=uint16_t(i.imm),vm=(v&15u)|((v>>14&3u)<<4),lgkm=v>>8&63u;
                if(!vm)u.pending_v.reset();if(!lgkm)u.pending_s.reset();
            }else if(i.op==Op::s_waitcnt_vmcnt&&i.imm==0)u.pending_v.reset();
            else if(i.op==Op::s_waitcnt_lgkmcnt&&i.imm==0)u.pending_s.reset();
            bool inputs=true;for(unsigned j=0;j<i.nsrc;++j)inputs&=uniform(i.src[j]);
            for(unsigned j=0;j<i.naddr;++j)inputs&=uniform(i.addr[j]);
            inputs&=uniform(i.rsrc)&&uniform(i.samp)&&uniform(i.soffset);
            if(reads_dst(i))for(unsigned j=0;j<i.ndst;++j)inputs&=uniform(i.dst[j]);
            const bool salu=starts(nm,"s_mov_b")||starts(nm,"s_and_b")||starts(nm,"s_or_b")||starts(nm,"s_xor_b")||
                starts(nm,"s_lshl_b")||starts(nm,"s_lshr_b")||starts(nm,"s_pack_")||starts(nm,"s_bfe_")||
                starts(nm,"s_add_")||starts(nm,"s_mul_")||starts(nm,"s_cmp")||starts(nm,"s_bitcmp")||starts(nm,"s_cselect_")||
                starts(nm,"s_min_")||starts(nm,"s_max_");
            const bool scalar_read=starts(nm,"s_load_")||starts(nm,"s_buffer_load_");
            const bool lane0_read=i.op==Op::v_readfirstlane_b32&&u.lane0;
            const bool lane0_write=u.lane0&&(i.op==Op::v_mov_b32||i.op==Op::buffer_load_format_x)&&
                !i.has_sdwa&&!i.has_dpp&&!i.has_dpp8&&!i.tfe&&!i.lds;
            if(strchr(gfx10::info(i.op).uses,'c'))inputs&=u.scc;
            for(unsigned j=0;j<i.ndst;++j)for(unsigned m=0;m<std::max<unsigned>(i.dst[j].width,1);++m){
                unsigned r=i.dst[j].enc+m;
                if(r<=105){
                    if(u.pending_s.test(r))return fail("scalar load overwritten before wait");
                    u.s.set(r,inputs&&(salu||scalar_read||lane0_read));u.pending_s.set(r,scalar_read);
                }else if(r>=256&&r<512){
                    if(u.pending_v.test(r-256))return fail("vector load overwritten before wait");
                    u.v.set(r-256,inputs&&lane0_write);u.pending_v.set(r-256,i.op==Op::buffer_load_format_x);
                }
            }
            if(strchr(gfx10::info(i.op).defs,'c'))u.scc=inputs&&salu;
            if(writes_exec(i)){u.full=exec_const(k,0xffffffffu);u.lane0=u.full||exec_const(k,1);}
            if(!merge(k+1,u))return false;
        }
        if(!at.back().reach||!at.back().s.test(ac)||at.back().pending_s.test(ac)||at.back().pending_s.test(bc))return fail("primitive count is not group uniform");
        for(size_t k=add+1;k<sel;++k)if(wr(k,bc))return fail("pending export-count writer");
        // Final shared count publication: wave 0 writes both words in
        // its lane 0; the other wave reads them after the same barrier,
        // with its own lane 0 selected. No other LDS operations allowed.
        size_t rd=SIZE_MAX;
        for(size_t k=sel+1;k<ex;++k)if(wr(k,bc)){
            if(!op(k,Op::v_readfirstlane_b32)||rd!=SIZE_MAX)return fail("export count changed");rd=k;
        }
        if(rd==SIZE_MAX||rd<7||rd+4>=N||!plain(rd))return fail("count readfirstlane shape");
        size_t alt=rd-7;
        if(!op(alt,Op::s_barrier)||!mov(alt+1,reg::exec_lo,saved)||!branch_to(alt+2,Op::s_cbranch_execz,alt+10)||
            !exact_ds(alt+4,Op::ds_read_b32)||!exact_ds(alt+5,Op::ds_read_b32)||!op(alt+6,Op::s_waitcnt)||
            !op(alt+8,Op::s_waitcnt)||((uint32_t(insts[alt+6].imm)>>8)&63)>1||((uint32_t(insts[alt+8].imm)>>8)&63)!=0||!op(alt+9,Op::v_readfirstlane_b32)||!plain(alt+9)||!exec_const(alt+10,0xffffffffu)||
            !branch_to(alt-1,Op::s_branch,alt+11))return fail("final LDS reader shape");
        const auto& dr=insts[alt+4];const auto& dr2=insts[alt+5];
        unsigned addr=dr.src[0].enc,other=insts[alt+9].dst[0].enc;
        if(!vzero(alt+3,addr)||dr.dst[0].enc==addr||!src(rd,0,dr.dst[0].enc)||!src(alt+5,0,addr)||!dst(alt+5,addr)||!src(alt+9,0,addr)||
            dr.imm==dr2.imm||(dr.imm&3)||(dr2.imm&3)||dr.imm==insts[a+6].imm||dr2.imm==insts[a+6].imm||other==ac||other==bc)return fail("final LDS reader operands");
        size_t dw=SIZE_MAX;
        for(size_t k=ov+1;k<alt-1;++k)if(exact_ds(k,Op::ds_write_b32)&&insts[k].imm==dr.imm){if(dw!=SIZE_MAX)return fail("count written twice");dw=k;}
        if(dw==SIZE_MAX||dw<8||dw+4>=alt-1)return fail("final LDS writer");
        unsigned wd=insts[dw].src[0].enc,wv=insts[dw].src[1].enc;
        if(!op(dw-8,Op::s_barrier)||!op(dw-7,Op::s_cmp_eq_i32)||!src(dw-7,0,wn)||!con(insts[dw-7].src[1],0)||
            !branch_to(dw-6,Op::s_cbranch_scc0,alt)||!mov(dw-5,reg::exec_lo,saved)||!branch_to(dw-4,Op::s_cbranch_execz,dw+2)||
            !vmov(dw-3,wv,bc)||!vzero(dw-2,wd)||!exact_ds(dw+1,Op::ds_write_b32)||!src(dw+1,0,wd)||
            !vmov(dw-1,insts[dw+1].src[1].enc,other)||wv==wd||wv==insts[dw+1].src[1].enc||wd==insts[dw+1].src[1].enc||insts[dw+1].imm!=dr2.imm||!exec_const(dw+2,0xffffffffu)||
            !op(dw+3,Op::s_waitcnt_depctr)||!op(dw+4,Op::s_barrier))return fail("final LDS writer shape");
        for(size_t k=a+2;k<dw-5;++k)if(wr(k,saved,2))return fail("saved lane-zero EXEC changed");
        // The compiler may save the wave number in a different
        // ordinary dword, reuse its old register, then restore it.
        // Follow this exact native value through all control paths;
        // only a full scalar copy or the same documented field can
        // establish it, and a join keeps the intersection.
        for(size_t k=wn_def+1;k<dw-7;++k)if(wr(k,3))return fail("wave field source changed");
        using WaveNames=std::bitset<106>;
        const size_t stop=dw-7, first=wn_def+1;
        std::vector<WaveNames> names(stop-first+1);std::vector<bool> reached(names.size(),false);
        std::vector<size_t> work;WaveNames seed;seed.set(wn);
        auto queue=[&](size_t k,const WaveNames& x){
            if(k>stop)return true;if(k<first)return false;size_t slot=k-first;
            if(!reached[slot]){reached[slot]=true;names[slot]=x;work.push_back(k);}
            else {WaveNames y=names[slot]&x;if(y!=names[slot]){names[slot]=y;work.push_back(k);}}
            return true;
        };
        if(!queue(first,seed))return false;unsigned visits=0;
        while(!work.empty()){
            size_t k=work.back();work.pop_back();if(++visits>8192)return fail("wave alias proof budget");
            if(k==stop)continue;const Inst& i=insts[k];if(opaque_sgpr_use(i))return fail("wave alias opaque");
            WaveNames old=names[k-first],next=old;
            for(unsigned d=0;d<i.ndst;++d)for(unsigned m=0;m<std::max<unsigned>(1,i.dst[d].width)&&i.dst[d].enc+m<=105;++m)
                next.reset(i.dst[d].enc+m);
            if((i.op==Op::s_mov_b32||i.op==Op::s_mov_b64)&&i.ndst==1&&i.nsrc==1&&i.dst[0].enc<=105&&i.src[0].enc<=105){
                for(unsigned m=0;m<i.dst[0].width&&i.dst[0].enc+m<=105&&i.src[0].enc+m<=105;++m)
                    if(old.test(i.src[0].enc+m))next.set(i.dst[0].enc+m);
            }
            if(i.op==Op::s_bfe_u32&&i.ndst==1&&i.dst[0].enc<=105&&src(k,0,3)&&con(i.src[1],0x00040018u))next.set(i.dst[0].enc);
            if(ends_program(i))continue;
            if(i.is_branch()&&!queue(index_of(i.target),next))return fail("wave alias prefix reentry");
            if(i.op!=Op::s_branch&&!queue(k+1,next))return false;
        }
        if(!reached.back()||!names.back().test(wn))return fail("group wave number not restored on every path");
        for(size_t k=stop+1;k<N;++k)if(insts[k].is_branch()&&index_of(insts[k].target)<=stop)return fail("wave publication reentry");
        for(size_t k=add+1;k<=ex;++k)if(wr(k,ac))return fail("original count changed");
        for(size_t k=0;k<N;++k){
            const Inst& i=insts[k];const char* nm=gfx10::name(i.op);
            if(starts(nm,"buffer_store")||starts(nm,"tbuffer_store")||starts(nm,"image_store")||starts(nm,"global_store")||starts(nm,"flat_store")||
                starts(nm,"scratch_store")||starts(nm,"s_store")||starts(nm,"s_buffer_store")||has(nm,"atomic"))return fail("shader writes source memory");
            if(i.op==Op::s_barrier&&k!=a+8&&k!=a+10&&k!=dw-8&&k!=dw+4&&k!=alt)return fail("additional group barrier");
            if(i.fmt==gfx10::Fmt::DS&&k!=a+6&&k!=a+12&&k!=dw&&k!=dw+1&&k!=alt+4&&k!=alt+5)return fail("other LDS operation");
            if(opaque_sgpr_use(i))return fail("opaque native flow");
            if(i.is_branch()){
                size_t target=index_of(i.target);
                if(target>=N)return fail("branch outside native code");
                if(target>ext&&target<=sel)return fail("count definition entry");
                if(k>sel&&target<=sel)return fail("count prefix re-entry");
                if(target>dw-8&&target<=alt+10&&k!=dw-6&&k!=dw-4&&k!=alt+2)return fail("publication alternate entry");
                if(target>=alt+11&&k<dw-8)return fail("publication bypass");
                if(k>ex&&target<=ex)return fail("primitive export re-entry");
            }
        }
        mesh_guard_overwrite=ov;mesh_guard_export=ex;
        if(getenv("XS_FACTS"))fprintf(stderr,"mesh primitive guard subset proved +%x <= +%x (group-uniform s%u, broadcast s%u)\n",
            insts[ex].offset,insts[ov].offset,ac,bc);
        return true;
    }
    bool prove_masked_scalar_alu(unsigned target,unsigned validity_mask){
        if(!mesh_guard_checked){mesh_guard_checked=true;prove_mesh_primitive_guard();}
        constexpr unsigned kPrimRegion=120; // not an SGPR mask name
        using Bits=std::bitset<128>;
        struct D{
            Bits cover,disjoint,same;
            std::map<unsigned,Bits> tags; // dword -> names known clean
            bool reached=false;
        };
        auto maskreg=[](unsigned r){return r<=104||r==reg::vcc_lo||r==reg::exec_lo;};
        std::vector<D> at(insts.size());std::vector<size_t> work;
        auto push=[&](size_t k,const D& v){
            if(v.tags.empty())return true;
            if(v.tags.size()>8||k>=insts.size()||k==in_index)return false;
            auto& x=at[k];
            if(!x.reached){x=v;x.reached=true;work.push_back(k);}
            else{
                D y=x;y.cover&=v.cover;y.disjoint&=v.disjoint;y.same&=v.same;
                for(const auto& [r,b]:v.tags){
                    auto [it,added]=y.tags.emplace(r,b);if(!added)it->second&=b;
                }
                if(y.tags.size()>8)return false;
                if(y.cover!=x.cover||y.disjoint!=x.disjoint||y.same!=x.same||y.tags!=x.tags){x=std::move(y);work.push_back(k);}
            }
            return true;
        };
        D start;start.cover.set(reg::exec_lo);start.same.set(reg::exec_lo);
        Bits clean;clean.set(validity_mask);
        for(unsigned r=0;r<127;++r)if(maskreg(r)&&name_ok(st,r)&&!partial_reg(st,r)&&!partial_reg(st,r+1)&&!partial_reg(st,kLb+r)){
            if(le(st,reg::exec_lo,r))start.cover.set(r);
            if(le(st,r,kZ))start.disjoint.set(r);
            if(le(st,r,reg::exec_lo)&&le(st,reg::exec_lo,r))start.same.set(r);
            if(le(st,r,validity_mask))clean.set(r);
        }
        start.tags.emplace(target,clean|start.disjoint);
        if(!push(in_index+1,start))return false;
        size_t steps=0;
        auto full_op=[](const Inst&i){
            if(i.ndst!=1||!i.dst[0].is_vgpr()||i.dst[0].width!=1||i.has_sdwa||i.has_dpp||i.has_dpp8||i.opsel||i.tfe||i.lds||i.d16)return false;
            switch(i.op){
                case Op::v_fma_f32:case Op::v_fmac_f32:case Op::v_cndmask_b32:case Op::v_cvt_f16_f32:
                case Op::v_mov_b32:case Op::v_add_lshl_u32:case Op::v_add_nc_u32:case Op::v_bfe_u32:
                case Op::v_min_u32:case Op::v_and_b32:case Op::v_lshl_or_b32:case Op::buffer_load_dword:return true;
                default:return false;
            }
        };
        auto propagate=[](const Inst&i){
            switch(i.op){
                case Op::v_fma_f32:case Op::v_fmac_f32:case Op::v_cndmask_b32:case Op::v_cvt_f16_f32:
                case Op::v_mov_b32:return true;
                default:return false;
            }
        };
        while(!work.empty()){
            size_t k=work.back();work.pop_back();if(++steps>16384)return false;
            const Inst& i=insts[k];D old=at[k],next=old;
            if(opaque_sgpr_use(i)||i.op==Op::unknown||i.op==Op::data_word)return false;
            const char* nm=gfx10::name(i.op);
            std::set<unsigned> reads;
            auto note=[&](const Operand&o){
                if(!o.is_vgpr())return;
                for(unsigned r=o.enc;r<o.enc+std::max<unsigned>(1,o.width);++r)if(old.tags.count(r))reads.insert(r);
            };
            for(unsigned n=0;n<i.nsrc;++n)note(i.src[n]);
            for(unsigned n=0;n<i.naddr;++n)note(i.addr[n]);
            note(i.rsrc);note(i.samp);note(i.soffset);
            if(reads_dst(i)||i.op==Op::v_fmac_f32||i.op==Op::v_mac_f32||i.op==Op::v_fmac_legacy_f32||i.op==Op::v_fmac_f16||i.op==Op::v_dot2c_f32_f16)for(unsigned n=0;n<i.ndst;++n)note(i.dst[n]);
            bool any_bad=false;Bits same_clean;same_clean.set();
            for(unsigned r:reads){
                Bits b=old.tags.at(r)|old.disjoint;same_clean&=b;
                any_bad|=!b.test(reg::exec_lo);
            }
            const bool local=(i.fmt==gfx10::Fmt::VOP1||i.fmt==gfx10::Fmt::VOP2||i.fmt==gfx10::Fmt::VOP3||
                              i.fmt==gfx10::Fmt::VOP3P||i.fmt==gfx10::Fmt::VOPC||
                              i.fmt==gfx10::Fmt::MUBUF||i.fmt==gfx10::Fmt::MTBUF||i.fmt==gfx10::Fmt::EXP)&&
                !i.has_dpp&&!i.has_dpp8&&!starts(nm,"v_readlane")&&!starts(nm,"v_readfirstlane")&&
                !starts(nm,"v_writelane")&&!starts(nm,"v_perm")&&!starts(nm,"v_movrel");
            if(!reads.empty()&&!local){if(getenv("XS_FACTS"))fprintf(stderr,"masked ALU +%x nonlocal observer +%x %s\n",in->offset,i.offset,nm);return false;}
            // The selected operand is exact on every lane of this mask;
            // the other operand contains none of the candidate's value.
            if(any_bad&&i.op==Op::v_cndmask_b32&&full_op(i)&&i.nsrc==3&&i.src[1].is_vgpr()&&
               !old.tags.count(i.src[0].enc)&&old.tags.count(i.src[1].enc)&&
               i.src[2].width==2&&maskreg(i.src[2].enc)&&
               (old.tags.at(i.src[1].enc)|old.disjoint).test(i.src[2].enc))any_bad=false;
            if(any_bad&&(!full_op(i)||!propagate(i))){if(getenv("XS_FACTS"))fprintf(stderr,"masked ALU +%x unclean observer +%x %s\n",in->offset,i.offset,nm);return false;}
            if(full_op(i)){
                const unsigned d=i.dst[0].enc;
                // Be conservative about the unselected high half of
                // a scalar f16 conversion: it is never a whole-dword kill.
                const bool whole=i.op!=Op::v_cvt_f16_f32;
                auto prior=old.tags.find(d);
                if(any_bad){
                    if(!spill_base.empty()&&spill_base[d-256]>=0)return false;
                    if(prior!=old.tags.end()&&(!whole||!old.cover.test(reg::exec_lo)))same_clean&=prior->second;
                    next.tags[d]=same_clean|old.disjoint;
                }else if(prior!=old.tags.end()&&whole){
                    if(old.cover.test(reg::exec_lo))next.tags.erase(d);
                    else next.tags[d]|=old.same,next.tags[d].set(reg::exec_lo);
                }
            }
            if(ends_program(i))continue;
            // Facts about native mask names; invalidation covers either
            // dword, and masks created by subsets keep only exact facts.
            auto kill=[&](unsigned r,unsigned n){
                for(unsigned x=0;x<127;++x)if(maskreg(x)&&ranges_overlap(r,n,x,2)){
                    next.cover.reset(x);next.disjoint.reset(x);next.same.reset(x);
                    for(auto&[v,b]:next.tags)b.reset(x);
                }
            };
            for(unsigned n=0;n<i.ndst;++n)if(i.dst[n].enc<=reg::exec_hi)kill(i.dst[n].enc,i.dst[n].width);
            const bool change_exec=writes_exec(i);
            if(change_exec){kill(reg::exec_lo,2);next.same.reset();next.same.set(reg::exec_lo);}
            auto c=[&](const Operand&o){return o.enc==reg::neg_first||(o.width==2&&maskreg(o.enc)&&old.cover.test(o.enc));};
            auto z=[&](const Operand&o){return o.enc==reg::zero||(o.width==2&&maskreg(o.enc)&&old.disjoint.test(o.enc));};
            auto set=[&](unsigned d,bool a,bool b){if(maskreg(d)){next.cover.set(d,a);next.disjoint.set(d,b);}};
            if(i.ndst==1&&i.dst[0].width==2&&maskreg(i.dst[0].enc)){
                const unsigned d=i.dst[0].enc;const auto&a=i.src[0];const auto&b=i.src[1];
                if(i.op==Op::s_mov_b64)set(d,c(a),z(a));
                if(i.op==Op::s_not_b64)set(d,z(a),c(a));
                if(i.op==Op::s_and_b64)set(d,c(a)&&c(b),z(a)||z(b));
                if(i.op==Op::s_or_b64)set(d,c(a)||c(b),z(a)&&z(b));
                if(i.op==Op::s_nor_b64)set(d,z(a)&&z(b),c(a)||c(b));
                if(i.op==Op::s_andn2_b64)set(d,c(a)&&z(b),z(a)||c(b));
                if(i.op==Op::s_orn2_b64)set(d,c(a)||z(b),z(a)&&c(b));
                if(i.op==Op::s_and_saveexec_b64||i.op==Op::s_or_saveexec_b64){
                    const bool ec=old.cover.test(reg::exec_lo),ez=old.disjoint.test(reg::exec_lo);
                    set(d,ec,ez);set(reg::exec_lo,i.op==Op::s_and_saveexec_b64?ec&&c(a):ec||c(a),
                                     i.op==Op::s_and_saveexec_b64?ez||z(a):ez&&z(a));
                }
                if(starts(nm,"v_cmp_")&&!i.has_sdwa&&!i.has_dpp&&!i.has_dpp8)set(d,false,old.disjoint.test(reg::exec_lo));
                for(auto&[r,bits]:next.tags){
                    auto prev=old.tags.find(r);if(prev==old.tags.end())continue;
                    auto good=[&](const Operand&o){return z(o)||(o.width==2&&maskreg(o.enc)&&prev->second.test(o.enc));};
                    const bool eg=old.disjoint.test(reg::exec_lo)||prev->second.test(reg::exec_lo);
                    bool g=false;
                    if(i.op==Op::s_mov_b64)g=good(a);
                    if(i.op==Op::s_and_b64)g=good(a)||good(b);
                    if(i.op==Op::s_andn2_b64)g=good(a);
                    if(i.op==Op::s_or_b64)g=good(a)&&good(b);
                    if(starts(nm,"v_cmp_")&&!i.has_sdwa&&!i.has_dpp&&!i.has_dpp8)g=eg;
                    if(i.op==Op::s_and_saveexec_b64||i.op==Op::s_or_saveexec_b64){
                        g=eg;bits.set(reg::exec_lo,i.op==Op::s_and_saveexec_b64?eg||good(a):eg&&good(a));
                    }
                    bits.set(d,g);
                }
                if(i.op==Op::s_mov_b64&&a.width==2&&maskreg(a.enc)){
                    if(d==reg::exec_lo){if(old.same.test(a.enc))next.same=old.same;next.same.set(a.enc);next.same.set(reg::exec_lo);}
                    else if(old.same.test(a.enc))next.same.set(d);
                }
            }
            if(starts(nm,"v_cmpx_")&&!i.has_sdwa&&!i.has_dpp&&!i.has_dpp8){
                set(reg::exec_lo,false,old.disjoint.test(reg::exec_lo));
                for(auto&[r,b]:next.tags){auto p=old.tags.find(r);if(p!=old.tags.end())b.set(reg::exec_lo,
                    old.disjoint.test(reg::exec_lo)||p->second.test(reg::exec_lo)||(k==mesh_guard_export&&p->second.test(kPrimRegion)));}
                if(k==mesh_guard_overwrite)next.same.set(kPrimRegion);
            }
            if(i.is_branch()){
                D taken=next;if(i.op==Op::s_cbranch_execz){taken.cover.reset(reg::exec_lo);taken.disjoint.set(reg::exec_lo);if(old.same.test(kPrimRegion))for(auto& [r,b]:taken.tags)b.set(kPrimRegion);}
                if(!push(index_of(i.target),taken))return false;
            }
            if(i.op!=Op::s_branch){
                if(i.op==Op::s_cbranch_execnz){next.cover.reset(reg::exec_lo);next.disjoint.set(reg::exec_lo);if(old.same.test(kPrimRegion))for(auto& [r,b]:next.tags)b.set(kPrimRegion);}
                if(!push(k+1,next))return false;
            }
        }
        return true;
    }
    void find_masked_scalar_alu(){
        masked_scalar_inputs.reset();
        if(!masked_scalar_alu||wave||W!=64||g.stage!=HwStage::MS||
           (in->op!=Op::v_fma_f32&&in->op!=Op::v_fmac_f32)||in->ndst!=1||!in->dst[0].is_vgpr()||
           in->dst[0].width!=1||in->has_sdwa||in->has_dpp||in->has_dpp8||in->omod||in->clamp||in->opsel)return;
        std::bitset<106> wanted;
        std::bitset<128> common;common.set();
        auto full_mask=[&](unsigned r){
            return (r<=104||r==reg::vcc_lo||r==reg::exec_lo)&&name_ok(st,r)&&
                !partial_reg(st,r)&&!partial_reg(st,r+1)&&!partial_reg(st,kLb+r)&&
                (r==reg::exec_lo||umask_in(st,r)||(st.s[r].v==View::MaskLo&&st.s[r+1].v==View::MaskHi));
        };
        for(unsigned q=0;q<in->nsrc;++q){
            const auto&o=in->src[q];if(o.enc>105||o.width!=1||!partial_reg(st,o.enc)||valid_in_exec(st,o.enc))continue;
            const auto& x=st.s[o.enc];const Valid v=valid_reg(st,o.enc);
            std::bitset<128> names;
            for(uint16_t e:v.w)if((e&0xff)==kNo&&(e>>8)<128&&full_mask(e>>8))names.set(e>>8);
            if(getenv("XS_FACTS"))fprintf(stderr,"masked ALU input +%x s%u %s valid full names %zu\n",in->offset,o.enc,view_name(x.v),names.count());
            if(x.v!=View::Data||x.umask||names.none())return;
            common&=names;wanted.set(o.enc);
        }
        if(wanted.none()||common.none())return;
        const unsigned d=in->dst[0].enc;
        if(!spill_base.empty()&&spill_base[d-256]>=0)return;
        for(unsigned r=0;r<128;++r)if(common.test(r)&&prove_masked_scalar_alu(d,r)){
            masked_scalar_inputs=wanted;++masked_scalar_alu_sites;
            if(getenv("XS_FACTS"))fprintf(stderr,"exact masked scalar FMA +%x (inputs %zu, mask s%u)\n",in->offset,wanted.count(),r);
            return;
        }
    }
    void facts_precheck() {
        scc_partial_ok = false;
        spill_extra_fact_write=-1;
        fadd = FactAdds{};
        fact_snap.clear();
        if (wave) return;
        facts_rule(st);
        dead_vec_proven=prove_dead_descriptor_vector_copy();
        find_masked_scalar_alu();
        if (st.win.empty() && st.sub.empty()) return;
        if ((in->op == Op::s_swappc_b64 || in->op == Op::s_setpc_b64) && !st.win.empty()) refuse_partial("a value");
        const bool numeric_shift = in->op == Op::s_lshl_b32 && in->dst[0].enc <= 105;
        bool listed = facts_listed(in->op) || numeric_shift || dead_vec_proven;
        // (v_interp_*: the scalar-looking operand fields name the attribute, not a register: nothing is read)
        if (!st.win.empty() && !starts(gfx10::name(in->op), "v_interp_")) {
            if (partial_reg(st, kScc) && (in->op == Op::s_cselect_b32 || in->op == Op::s_cselect_b64)) scc_partial_ok = true;
            auto check = [&](const Operand& o, bool exec_guarded, bool as_mask) {
                if (o.enc == reg::none) return;
                // (both readings where the kind does not say which one the lowering takes)
                Valid v = valid_common(valid_op(st, o, false), as_mask ? valid_op(st, o, true) : Valid{});
                if (v.full || listed) return;
                if(o.enc<=105&&o.width==1&&!as_mask&&masked_scalar_inputs.test(o.enc))return;
                // a vector select by a mask p: exact where EXEC is inside a window (r, none) of p (the lanes that write)
                if (exec_guarded)
                    for (uint16_t x : v.w)
                        if ((x & 0xff) == kNo && le(st, reg::exec_lo, x >> 8)) return;
                const char* what = o.enc <= 105 && st.s[o.enc].v != View::Data ? "lane mask" : "scalar value";
                if (getenv("XS_FACTS"))
                    fprintf(stderr, "partial read refused at +%#x %s: %s\n",
                            in->offset, gfx10::operand_to_string(o).c_str(), facts_text(st).c_str());
                cross_lane(sfmt("a %s that is undefined on some paths is read where that matters (%s in %s)",
                                what, gfx10::operand_to_string(o).c_str(), gfx10::name(in->op)));
            };
            for (int k = 0; k < in->nsrc; k++) {
                char kind = src_kind(*in, k);
                // (s_wqm_b32 is lowered on the lane bit m<r>; v_writelane_b32 copies m<r> into a spill slot, which keeps
                // no windows: both readings are checked for them too, audit of shader8 F2 / F5)
                check(in->src[k], (in->op == Op::v_cndmask_b32 && k == 2) || in->op == Op::v_fma_f32 ||
                      (masked_scalar_alu&&in->op==Op::v_fmac_f32),
                      kind == 'M' || kind == 'q' || kind == 'X' || in->op == Op::s_wqm_b32 ||
                      (in->op == Op::v_writelane_b32 && !(k==0 && numeric_spill_dwords())));
            }
            if (reads_dst(*in))
                for (int k = 0; k < in->ndst; k++) check(in->dst[k], false, true);
            for (int k = 0; k < in->naddr; k++) check(in->addr[k], false, false);
            check(in->rsrc, false, false);
            check(in->samp, false, false);
            check(in->soffset, false, false);
        }
        // views of the named registers (a write that changes a view kills the name even if no operand shows it)
        auto snap = [&](uint32_t x) {
            if (x > reg::exec_hi) return;
            for (uint32_t k = x; k <= x + 1 && k <= reg::exec_hi; k++) fact_snap.push_back({k, st.s[k]});
        };
        for (uint16_t e : st.sub) snap(e >> 8), snap(e & 0xff);
        for (uint32_t e : st.win) snap(e >> 16), snap(e >> 8 & 0xff), snap(e & 0xff);
    }
    // The rule of a listed instruction (and the pairs of every mask writer), from the state before it (pre).
    void facts_rule(const State& pre) {
        if (wave) return;
        const Op op = in->op;
        const char* nm = gfx10::name(op);
        // the lowering reads the operands as lane masks (not as numbers) when one of them is a lane mask, the result goes
        // to EXEC or VCC, or EXEC is an operand (saveexec, wrexec)
        bool lane = strstr(nm, "_saveexec_") || strstr(nm, "_wrexec_");
        for (int k = 0; k < in->nsrc; k++) {
            const Operand& o = in->src[k];
            if (o.enc == reg::exec_lo || (o.enc == reg::vcc_lo && pre.s[reg::vcc_lo].v == View::MaskLo) || (o.enc <= 105 && pre.s[o.enc].v == View::MaskLo)) lane = true;
            // the same operands is_mask lowers as lane masks: vcc_hi holding one in a 32-lane program (audit of shader8 F4)
            if (W == 32 && o.enc == reg::vcc_hi && pre.s[reg::vcc_hi].v == View::MaskLo) lane = true;
        }
        if (in->ndst && (in->dst[0].enc == reg::exec_lo || in->dst[0].enc == reg::vcc_lo)) lane = true;
        auto vop = [&](int k) { return valid_op(pre, in->src[k], lane || rows_lb); };
        // On the number path a name stands for a lane set only if the register is 0 or -1 in every lane: a uniform mask
        // whose lane bit has windows (a uniform mask on one path, another number on the other) is no name there
        // (audit of shader8 F1)
        auto name_on_path = [&](const Operand& o) {
            int n = fname(pre, o);
            if (!lane && !rows_lb && n >= 0 && n <= 105 && umask_in(pre, (uint32_t)n) && partial_reg(pre, kLb + (uint32_t)n)) return -1;
            return n;
        };
        auto nop = [&](int k) { return name_on_path(in->src[k]); };
        // (a result of the number path that is a uniform mask gets its lane bit from its number, set_umask: exact where
        // the number is; facts_after gives the lane bit the number's windows)
        const bool have_d = in->ndst > 0;
        const Operand d = have_d ? in->dst[0] : Operand{};
        auto set_valid = [&](const Operand& o, const Valid& v) {
            uint32_t r[16];
            int n = op_regs(o, r);
            // on every register of the result (a wave64 lane mask: both)
            for (int i = 0; i < n; i++) fadd.valid.push_back({rows_lb ? kLb + r[i] : r[i], v});
        };
        // the result's name: a scalar register, VCC or EXEC (a register that is a mask after the instruction)
        const int dn = have_d && (d.enc <= 105 || d.enc == reg::vcc_lo || d.enc == reg::exec_lo || (W == 32 && d.enc == reg::vcc_hi)) ? (int)d.enc : -1;
        const char* defs = gfx10::info(op).defs;
        if (wave32_mask_pair_move(pre)) {
            for (unsigned i = 0; i < 2; ++i) {
                Operand src = in->src[0];
                src.enc += i;
                src.width = 1;
                const unsigned dst = d.enc + i;
                const int a = name_on_path(src);
                add_le(pre, dst, a);
                add_ge(pre, dst, a);
                add_copy(pre, dst, a);
                fadd.valid.push_back({dst, valid_reg(pre, src.enc)});
                if (umask_in(pre, src.enc)) {
                    Valid bit = valid_reg(pre, kLb + src.enc);
                    // Readers of VCC do not track a separate validity window for its lane bit.
                    if (dst >= reg::vcc_lo && !bit.full)
                        refuse_partial("a uniform mask (moved into VCC)");
                    fadd.valid.push_back({kLb + dst, std::move(bit)});
                }
            }
            return;
        }
        if (starts(nm, "v_cmp")) {
            // compares: d <= EXEC; v_cmpx (and a compare into EXEC) narrows EXEC: what was above EXEC stays above it
            bool to_exec = starts(nm, "v_cmpx_") || (have_d && d.enc == reg::exec_lo);
            if (to_exec) {
                for (uint16_t e : pre.sub)
                    if ((e >> 8) == reg::exec_lo) add_pair(reg::exec_lo, e & 0xff, true, false);
                keep_narrowed(pre, reg::exec_lo);
            } else {
                add_le(pre, dn, reg::exec_lo);
            }
            return;
        }
        if (op == Op::s_lshl_b32 && dn >= 0 && dn <= 105) {
            // The left shift has no side effect except its SGPR and SCC writes.
            // Both results are usable only in the common windows of the original operands.
            const Valid v = valid_common(valid_op(pre, in->src[0]), valid_op(pre, in->src[1]));
            set_valid(d, v);
            fadd.valid.push_back({kScc, v});
            return;
        }
        (void)defs;
        // the rows of mask logic and moves; run a second time for the lane bit m<d> of a uniform-mask result of the
        // number path (rows_lb: operands read through their lane bits, no pairs)
        auto rows = [&]() -> bool {
        switch (op) {
            case Op::s_mov_b32: case Op::s_mov_b64: {
                int a = nop(0);
                if (a == kZ) add_pair(dn, kZ, true, false);
                else if (a >= 0) add_le(pre, dn, a), add_ge(pre, dn, a), add_copy(pre, dn, a);
                set_valid(d, vop(0));
                return true;
            }
            case Op::s_not_b32: case Op::s_not_b64: set_valid(d, vop(0)); return true;
            case Op::s_and_b32: case Op::s_and_b64: {
                int a = nop(0), b = nop(1);
                add_le(pre, dn, a), add_le(pre, dn, b);
                if (a == kZ || b == kZ) add_pair(dn, kZ, true, false);
                if (dn >= 0 && (dn == a || dn == b)) keep_narrowed(pre, dn);
                Valid va = vop(0), vb = vop(1), r;
                if (va.full && vb.full) r = Valid{};
                else if (!va.full && vb.full) {
                    r = va;
                    for (uint16_t x : va.w)
                        if ((x & 0xff) == kNo && le(pre, b, x >> 8)) r = Valid{};
                } else if (va.full && !vb.full) {
                    r = vb;
                    for (uint16_t x : vb.w)
                        if ((x & 0xff) == kNo && le(pre, a, x >> 8)) r = Valid{};
                } else r = valid_common(va, vb);
                set_valid(d, r);
                return true;
            }
            case Op::s_andn2_b32: case Op::s_andn2_b64: {
                // a & ~b
                int a = nop(0), b = nop(1);
                add_le(pre, dn, a);
                if (a == kZ) add_pair(dn, kZ, true, false);
                if (dn >= 0 && dn == a) keep_narrowed(pre, dn);
                Valid va = vop(0), vb = vop(1), r;
                if (va.full && vb.full) r = Valid{};
                else if (!va.full && vb.full) {
                    r = va;
                    for (uint16_t x : va.w) {
                        int q = x & 0xff;
                        if (q != kNo && le(pre, q, b)) r.w.push_back((uint16_t)((x & 0xff00) | kNo));
                    }
                    if (b >= 0 && b != kZ) r.w.push_back((uint16_t)(b << 8 | kNo));  // in the lanes of b the result is 0
                    std::sort(r.w.begin(), r.w.end());
                    r.w.erase(std::unique(r.w.begin(), r.w.end()), r.w.end());
                } else if (va.full && !vb.full) {
                    r = vb;
                    for (uint16_t x : vb.w)
                        if ((x & 0xff) == kNo && le(pre, a, x >> 8)) r = Valid{};
                } else r = valid_common(va, vb);
                set_valid(d, r);
                return true;
            }
            case Op::s_or_b32: case Op::s_or_b64: {
                int a = nop(0), b = nop(1);
                add_ge(pre, dn, a), add_ge(pre, dn, b);
                if (le(pre, b, a) && a >= 0 && a != kZ) add_le(pre, dn, a);
                if (le(pre, a, b) && b >= 0 && b != kZ) add_le(pre, dn, b);
                if (a == kZ && b == kZ) add_pair(dn, kZ, true, false);
                set_valid(d, valid_common(vop(0), vop(1)));
                return true;
            }
            case Op::s_orn2_b32: case Op::s_orn2_b64: {
                // a | ~b: in the lanes outside b the result is 1 whatever a holds
                int a = nop(0), b = nop(1);
                add_ge(pre, dn, a);
                Valid va = vop(0), vb = vop(1), r;
                if (!va.full && vb.full) {
                    r = va;
                    for (uint16_t x : va.w)
                        if ((x & 0xff) == kNo && le(pre, b, x >> 8)) r = Valid{};
                } else r = valid_common(va, vb);
                set_valid(d, r);
                return true;
            }
            case Op::s_xor_b32: case Op::s_xor_b64: case Op::s_nand_b32: case Op::s_nand_b64: case Op::s_nor_b32: case Op::s_nor_b64:
            case Op::s_xnor_b32: case Op::s_xnor_b64:
                set_valid(d, valid_common(vop(0), vop(1)));
                return true;
            case Op::s_cselect_b32: case Op::s_cselect_b64:
                set_valid(d, valid_common(valid_reg(pre, kScc), valid_common(vop(0), vop(1))));
                return true;
            case Op::s_wqm_b64: case Op::s_wqm_b32: add_ge(pre, dn, nop(0)); return true;
            default: return false;
        }
        };
        if (rows()) {
            if (!lane && in->ndst == 1 && in->dst[0].enc <= 105 && op != Op::s_wqm_b64 && op != Op::s_wqm_b32) {
                rows_lb = true;
                rows();
                rows_lb = false;
            }
            return;
        }
        if (strstr(nm, "_saveexec_")) {
            // d = old EXEC; EXEC = a OP old EXEC (must be exact everywhere)
            const int E = reg::exec_lo, a = nop(0);
            add_copy(pre, dn, E);  // d = the old EXEC
            Valid va = vop(0);
            bool full = va.full;
            if (starts(nm, "s_and_saveexec")) {
                // a & old EXEC: inside both
                add_pair(E, dn, true, true);
                for (uint16_t e : pre.sub)
                    if ((e >> 8) == E) add_pair(E, e & 0xff, true, false);
                if (a != dn) add_le(pre, E, a);
                keep_narrowed(pre, E);
                for (uint16_t x : va.w)
                    if ((x & 0xff) == kNo && le(pre, E, x >> 8)) full = true;
            } else if (starts(nm, "s_or_saveexec")) {
                if (a != dn) add_ge(pre, E, a);
                add_pair(dn, E, true, true);
                for (uint16_t e : pre.sub)
                    if ((e & 0xff) == E) add_pair(e >> 8, E, false, true);
            } else if (starts(nm, "s_andn2_saveexec")) {
                if (a != dn) add_le(pre, E, a);
            } else if (starts(nm, "s_andn1_saveexec")) {
                // ~a & old EXEC
                add_pair(E, dn, true, true);
                for (uint16_t e : pre.sub)
                    if ((e >> 8) == E) add_pair(E, e & 0xff, true, false);
                keep_narrowed(pre, E);
                for (uint16_t x : va.w)
                    if ((x & 0xff) == kNo && le(pre, E, x >> 8)) full = true;
            }
            if (!full) refuse_partial("a lane mask (moved into EXEC)");
            return;
        }
        if (strstr(nm, "_wrexec_")) {
            // andn2: D = a & ~EXEC; andn1: D = ~a & EXEC; EXEC = D
            const int E = reg::exec_lo, a = nop(0);
            Valid va = vop(0);
            bool full = va.full;
            if (starts(nm, "s_andn2_wrexec")) {
                if (a != dn) add_le(pre, dn, a), add_le(pre, E, a);
            } else {
                for (uint16_t e : pre.sub)
                    if ((e >> 8) == E) add_pair(dn, e & 0xff, true, false), add_pair(E, e & 0xff, true, false);
                keep_narrowed(pre, E);
                for (uint16_t x : va.w)
                    if ((x & 0xff) == kNo && le(pre, E, x >> 8)) full = true;
            }
            add_pair(dn, E, true, true), add_pair(E, dn, true, true);
            if (!full) refuse_partial("a lane mask (moved into EXEC)");
            return;
        }
        if (starts(nm, "s_cmp") || starts(nm, "s_bitcmp")) {
            // SCC from numbers: exact where they are
            Valid v;
            for (int k = 0; k < in->nsrc; k++) v = valid_common(v, vop(k));
            if (in->fmt == gfx10::Fmt::SOPK && have_d) v = valid_common(v, valid_op(pre, d));
            fadd.valid.push_back({kScc, v});
            return;
        }
    }
    // After the instruction: kill what the write names, add the rule's facts, check EXEC and VCC.
    void facts_after() {
        if (wave) return;
        bool any = !st.sub.empty() || !st.win.empty();
        bool have_rule = !fadd.sub.empty() || !fadd.valid.empty();
        if (!any && !have_rule) return;
        // what the instruction writes
        bool w[kRegs] = {};  // (per call: translations run on many threads)
        const char* defs = gfx10::info(in->op).defs;
        bool wscc = strchr(defs, 'c') != nullptr;
        for (int k = 0; k < in->ndst; k++) {
            const Operand& o = in->dst[k];
            if (o.is_vgpr() || o.enc > reg::exec_hi) continue;
            uint32_t n = std::max<uint32_t>(o.width, 1);
            if (W == 64 && (o.enc == reg::vcc_lo || o.enc == reg::exec_lo ||
                            (k < (int)strlen(defs) && (defs[k] == 'M' || defs[k] == 'X' || defs[k] == 'q'))))
                n = std::max<uint32_t>(n, 2);
            for (uint32_t i = 0; i < n && o.enc + i <= reg::exec_hi; i++) w[o.enc + i] = true;
        }
        if (strchr(defs, 'e') || strchr(defs, 'E') || strchr(defs, 'X')) w[reg::exec_lo] = w[reg::exec_hi] = true;
        for (auto& [r, v] : fact_snap)
            if (!(st.s[r] == v)) w[r] = true;
        if(spill_extra_fact_write>=0)w[spill_extra_fact_write]=true;
        // a name is killed by a write of its register, or of the high register of its pair
        auto killed = [&](uint32_t x) {
            if (x == kZ || x == kNo) return false;
            if (x == kScc) return wscc;
            return w[x] || (W == 64 && x < reg::exec_hi && w[x + 1]);
        };
        // a register's own windows go only when it is written itself (else it would turn exact)
        auto written_p = [&](uint32_t p) {
            if (p == kScc) return wscc;
            if (p >= kLb) return w[p - kLb];
            if (w[p]) return true;
            return false;
        };
        std::vector<uint16_t> sub;
        for (uint16_t e : st.sub)
            if (!killed(e >> 8) && !killed(e & 0xff)) sub.push_back(e);
        std::vector<uint32_t> win;
        std::vector<uint32_t> lost;  // registers that lost a window without being written
        for (uint32_t e : st.win) {
            uint32_t p = e >> 16;
            if (written_p(p)) continue;
            if (killed(e >> 8 & 0xff) || killed(e & 0xff)) {
                lost.push_back(p);
                continue;
            }
            win.push_back(e);
        }
        for (const NewPair& e : fadd.sub)
            if ((e.a_new || !killed(e.a)) && (e.b_new || !killed(e.b))) sub.push_back((uint16_t)(e.a << 8 | e.b));
        for (const NewWin& e : fadd.xwin)
            if (!written_p(e.p) && (e.r_new || !killed(e.r)) && (e.q_new || e.q == kNo || !killed(e.q))) win.push_back(e.p << 16 | e.r << 8 | e.q);
        // a uniform mask's lane bit m<r> is computed from its number (set_umask): it is exact at most where the number is
        for (size_t k = 0, n = fadd.valid.size(); k < n; k++) {
            if (fadd.valid[k].first >= kLb || fadd.valid[k].first == kScc || fadd.valid[k].second.full) continue;
            uint32_t lb = kLb + fadd.valid[k].first;
            bool found = false;
            for (auto& e : fadd.valid)
                if (e.first == lb) e.second = valid_common(e.second, fadd.valid[k].second), found = true;
            if (!found) fadd.valid.push_back({lb, fadd.valid[k].second});
        }
        for (auto& [p, v] : fadd.valid) {
            if (v.full) continue;
            // a partial value only in a scalar register (s0..s105), VCC as a number, or SCC; M0, EXEC and the rest exact
            uint32_t reg_of = p >= kLb ? p - kLb : p;
            if (p != kScc && reg_of > 105 && !(reg_of == reg::vcc_lo || reg_of == reg::vcc_hi))
                refuse_partial("a value (moved into a special register)");
            // windows name operand values (before the instruction): those whose names it writes are gone
            bool any_left = false;
            for (uint16_t x : v.w)
                if (!killed(x >> 8) && ((x & 0xff) == kNo || !killed(x & 0xff))) win.push_back(p << 16 | x), any_left = true;
            // no window left: valid nowhere (the register ends as a conflict: any later read is refused)
            if (!any_left) lost.push_back(p);
        }
        std::sort(sub.begin(), sub.end());
        sub.erase(std::unique(sub.begin(), sub.end()), sub.end());
        std::sort(win.begin(), win.end());
        win.erase(std::unique(win.begin(), win.end()), win.end());
        st.sub = std::move(sub);
        st.win = std::move(win);
        for (uint32_t p : lost)
            if (!partial_reg(st, p)) facts_conflict(p);
        // EXEC and VCC are exact everywhere
        // (VCC may hold a partial NUMBER: every lane-mask reading of VCC goes through vcc_bit, which refuses it)
        if (partial_reg(st, reg::exec_lo) || partial_reg(st, reg::exec_hi))
            refuse_partial("a lane mask (moved into EXEC or VCC)");
        if ((partial_reg(st, reg::vcc_lo) || partial_reg(st, reg::vcc_hi)) &&
            (st.s[reg::vcc_lo].v == View::MaskLo || st.s[reg::vcc_hi].v == View::MaskLo)) {
            const bool written = w[reg::vcc_lo] || w[reg::vcc_hi];
            if (!local_vcc_validity() || (written &&
                (in->op != Op::s_andn2_b64 || in->dst[0].enc != reg::vcc_lo ||
                 !valid_in_exec(st, reg::vcc_lo) || !valid_in_exec(st, reg::vcc_hi))))
                refuse_partial("a lane mask (moved into EXEC or VCC)");
            if (written) {
                // SCC is the whole native wave's nonzero test, not
                // its value within EXEC. No partial SCC window is valid.
                std::erase_if(st.win, [](uint32_t v) { return (v >> 16) == kScc; });
                st.scc_known = false;
                st.scc_val = -1;
            }
        }
        // a partial result of mask logic leaves SCC unknown (SCC is its "any lane": in the quad model other lanes')
        bool partial_result = false;
        for (auto& [p, v] : fadd.valid)
            if (!v.full && p != kScc) partial_result = true;
        if (partial_result && wscc && !partial_reg(st, kScc)) st.scc_known = false, st.scc_val = -1;
        scc_partial_ok = false;
        if (in->op == Op::s_swappc_b64) st.sub.clear();  // the fetch routine's instructions were lowered inside it
        static const bool dbg = getenv("XS_FACTS") != nullptr;
        if (dbg && (!st.sub.empty() || !st.win.empty())) fprintf(stderr, "facts +%#x %s: %s\n", in->offset, gfx10::name(in->op), facts_text(st).c_str());
    }
    // a register valid nowhere: a conflict (any read is refused, as before translator 21)
    void facts_conflict(uint32_t p) {
        if (p == kScc) {
            st.scc_known = false;
            return;
        }
        if (p >= kLb) {
            // the number stays; it is no uniform mask any more (a lane-mask reading is refused)
            p -= kLb;
            st.s[p].umask = 0;
            if (p + 1 < kRegs && st.s[p + 1].umask == 2) st.s[p + 1].umask = 0;
            return;
        }
        if (p > reg::exec_hi) return;
        if (st.s[p].v == View::MaskLo && W == 64 && p + 1 < kRegs && st.s[p + 1].v == View::MaskHi) st.s[p + 1] = {View::Conflict, -1};
        st.s[p] = {View::Conflict, -1};
    }
    static std::string fact_name(uint32_t x) {
        if (x == kZ) return "0";
        if (x == kScc) return "scc";
        if (x >= kLb) return sfmt("bit(s%u)", x - kLb);
        if (x == reg::exec_lo) return "exec";
        if (x == reg::vcc_lo) return "vcc";
        return sfmt("s%u", x);
    }
    static std::string facts_text(const State& s) {
        std::string t;
        for (uint16_t e : s.sub) t += fact_name(e >> 8) + "<=" + fact_name(e & 0xff) + " ";
        for (uint32_t e : s.win) t += fact_name(e >> 16) + ":(" + fact_name(e >> 8 & 0xff) + "," + ((e & 0xff) == kNo ? std::string("-") : fact_name(e & 0xff)) + ") ";
        return t;
    }
    // A skip edge (the wave goes there only when EXEC is empty): EXEC <= 0, and so is everything inside EXEC
    State skip_edge_state(const State& s) const {
        State e = s;
        if (wave) {
            if (W == 32) e.wave_exec_zero = true;
            return e;
        }
        e.sub.push_back((uint16_t)(reg::exec_lo << 8 | kZ));
        for (uint16_t x : s.sub)
            if ((x & 0xff) == reg::exec_lo) e.sub.push_back((uint16_t)((x & 0xff00) | kZ));
        std::sort(e.sub.begin(), e.sub.end());
        e.sub.erase(std::unique(e.sub.begin(), e.sub.end()), e.sub.end());
        return e;
    }
    // The register is a fact name in this state (a lane mask, a uniform mask, VCC, EXEC)
    bool name_ok(const State& s, uint32_t x) const {
        if (x == kZ || x == kNo || x == reg::exec_lo) return true;
        if (x == reg::vcc_lo) return s.s[x].v == View::MaskLo;
        if (x == reg::vcc_hi) return W == 32 && s.s[x].v == View::MaskLo;
        return x <= 105 && (W == 32 || x <= 104) && (s.s[x].v == View::MaskLo || umask_in(s, x));
    }
    // vacuous on a path: no lane of r outside q there
    static bool vacuous(const State& s, uint16_t wq) {
        int r = wq >> 8, q = wq & 0xff;
        if (q == kNo) return le(s, r, kZ);
        return le(s, r, q);
    }
    // The windows a value has after a join where the other path holds something else: those of the valid side (all
    // pairs of the other side if it is exact) that name no lane on the other path, among names both paths share.
    Valid vacuous_windows(const State& valid_side, uint32_t p, const State& other) const {
        Valid v = valid_reg(valid_side, p), r;
        r.full = false;
        if (v.full) {
            for (uint16_t e : other.sub) r.w.push_back((e & 0xff) == kZ ? (uint16_t)((e & 0xff00) | kNo) : e);
        } else {
            for (uint16_t x : v.w)
                if (vacuous(other, x)) r.w.push_back(x);
        }
        std::vector<uint16_t> keep;
        for (uint16_t x : r.w)
            if ((x >> 8) != (x & 0xff) && name_ok(valid_side, x >> 8) && name_ok(other, x >> 8) && ((x & 0xff) == kNo || (name_ok(valid_side, x & 0xff) && name_ok(other, x & 0xff))))
                keep.push_back(x);
        std::sort(keep.begin(), keep.end());
        keep.erase(std::unique(keep.begin(), keep.end()), keep.end());
        r.w = keep;
        return r;
    }

    // skip: the edge a wave takes only when no lane is active (s_cbranch_execz taken, s_cbranch_execnz not taken).
    // The compiler skips code that way only where running it with EXEC = 0 would change nothing that matters
    // afterwards, so a register the skipped code writes keeps the view the code gives it at the join where the skip
    // path carries a different kind of thing (a mask against data, or a descriptor word, pointer or nothing known
    // against data or a mask): that value is not used as what the code makes. Data against data merges as usual.
    static bool mask_view(View v) { return v == View::MaskLo || v == View::MaskHi; }
    static bool gives_way(View skip_side, View other) {
        if (skip_side == other) return false;
        if (mask_view(skip_side) != mask_view(other) && (skip_side == View::Data || other == View::Data)) return true;
        return (other == View::Data || mask_view(other)) && skip_side != View::Data && !mask_view(skip_side);
    }
    // A uniform mask is a lane mask too: data on the skip path gives way to it as it gave way to a lane mask before
    // translator 14 (its number is the register's real value on both paths, so that reading stays exact).
    static bool gives_way(const RegView& skip_side, const RegView& other) {
        if (skip_side.v == View::Data && other.v == View::Data && other.umask && !skip_side.umask) return true;
        return gives_way(skip_side.v, other.v);
    }
   // Two loads of the same register from a heap whose kind each load's first use decided (decide_heap): two resource
   // records, one descriptor where the paths join. A heap descriptor is the heap's entry named by the index variable
   // keyed by the destination register (Val::d, s_load lowering), which each load sets, so equal decided records with
   // the same word, width and index variable read the same entry on either path and lower to the same host code
   // (translator 55; the title's pixel programs reload a sampler into s[60:63] before a waterfall loop).
   bool same_heap_desc(const RegView& a, const RegView& b) const {
       if (a.v != View::Desc || b.v != View::Desc || a.res < 0 || b.res < 0 || a.word != b.word || a.dwords != b.dwords ||
           a.idx != b.idx || a.idx < 0 || a.fmask != b.fmask || a.umask || b.umask)
           return false;
       const ir::Resource& x = f.resources[a.res];
       const ir::Resource& y = f.resources[b.res];
       return (x.root_type == 5 || x.root_type == 6) && x.root_type == y.root_type && x.cls == y.cls &&
              x.root_param == y.root_param && x.table_index == y.table_index && x.heap_shift == y.heap_shift &&
              x.kind == y.kind && x.heap_shift != 0;
   }
    // edge_target >= 0: the registers the arriving edge never reads (unread_on_edge from edge_target with the SCC the
    // edge implies) count as marked, as if its state said so; computed only where a join needs them
    void join(State& into, const State& from, bool skip = false, int64_t edge_target = -1, int edge_scc = -1) {
        Demand unread;
        bool have_unread = false;
        auto marked = [&](int i) {
            if (i == kSccDemand ? from.scc_unread : from.s[i].dc) return true;
            if (edge_target < 0) return false;
            if (!have_unread) unread = unread_on_edge(from, (uint32_t)edge_target, edge_scc), have_unread = true;
            return (bool)unread[i];
        };
        static const bool jdbg = getenv("XS_FACTS") && getenv("XS_FACTS")[0] == '2';
        if (jdbg && !wave) fprintf(stderr, "join from +%#x%s: into %s| from %s\n", in ? in->offset : 0, skip ? " (skip)" : "", into.reached ? facts_text(into).c_str() : "-", facts_text(from).c_str());
        if (!into.reached) {
            into = from;
            for (int i = 0; i <= 105; i++) into.s[i].dc = marked(i);
            if (guarded_validity) into.scc_unread = marked(kSccDemand);
            into.reached = true;
            into.soft = skip;
            return;
        }
        const bool empty_exec_edge = skip || into.soft;
        into.vacant_zero.intersect(from.vacant_zero);
        if (into.soft && !skip) {
            for (int i = 0; i < nregs; i++)
                if (gives_way(into.s[i], from.s[i]) || (i <= reg::exec_hi && skip_partial(into, from, (uint32_t)i))) {
                    into.s[i] = from.s[i];
                    // (its windows: those of the arriving path)
                    if (i <= reg::exec_hi) win_replace(into, (uint32_t)i, from), win_replace(into, kLb + (uint32_t)i, from);
                }
            into.soft = false;
        }
        // 5.1b: what both sides know
        if (into.exec_known != from.exec_known || into.exec_bits != from.exec_bits) into.exec_known = false, into.exec_bits = 0;
        std::erase_if(into.mask_consts, [&](const std::pair<uint32_t, uint64_t>& m) {
            return std::find(from.mask_consts.begin(), from.mask_consts.end(), m) == from.mask_consts.end();
        });
        for (int i = 0; i < 4; i++) into.lane0_valid[i] &= from.lane0_valid[i], into.lane0_partial[i] |= from.lane0_partial[i];
        into.scc_lane = into.scc_lane || from.scc_lane;
        const State old = into;
        into.wave_exec_zero = old.wave_exec_zero && from.wave_exec_zero;
        if (correlated_validity) {
            merge_scalar_alternatives(into, old, from, empty_exec_edge);
            if (into.scc_comparison != from.scc_comparison) into.scc_comparison = {};
            if (into.predicate != from.predicate) into.predicate = {};
        }
        // 10.1: per register, where its windows come from after the join: 0 both sides (common), 1 the old side only, 2
        // the arriving side only, 3 computed here (vacuity: jwin)
        uint8_t src[reg::exec_hi + 1] = {};
        std::map<uint32_t, Valid> jwin;
        for (int i = 0; i < nregs; i++) {
            // The pair carries one W64 mask view, while two loaded
            // numeric dwords are independent. If BOTH mask words have
            // no native observer on their edge, keep the numeric pair
            // atomically. The word-by-word merge could otherwise take
            // a dead low mask and overwrite the high numeric view,
            // even though an observed high dword exists only on the
            // other, valid edge. No mask bit becomes a number.
            if(dead_mask_pair_join&&!wave&&W==64&&i<=104&&!src[i]&&!src[i+1]){
                auto mask_pair=[&](const State& x){
                    return x.s[i].v==View::MaskLo&&x.s[i+1].v==View::MaskHi&&
                           !partial_reg(x,i)&&!partial_reg(x,i+1);
                };
                auto data_pair=[&](const State& x){
                    return x.s[i].v==View::Data&&x.s[i+1].v==View::Data&&!x.s[i].umask&&!x.s[i+1].umask&&
                           !partial_reg(x,i)&&!partial_reg(x,i+1);
                };
                const State* data=nullptr;
                bool dead0=false,dead1=false;uint8_t side=0;
                if(mask_pair(from)&&data_pair(old)&&marked(i)&&marked(i+1)&&(!old.s[i].dc||!old.s[i+1].dc)){
                    data=&old;dead0=old.s[i].dc;dead1=old.s[i+1].dc;side=1;
                }else if(mask_pair(old)&&data_pair(from)&&old.s[i].dc&&old.s[i+1].dc&&(!marked(i)||!marked(i+1))){
                    data=&from;dead0=marked(i);dead1=marked(i+1);side=2;
                }
                if(data){
                    into.s[i]=data->s[i];into.s[i+1]=data->s[i+1];
                    into.s[i].known=into.s[i+1].known=false;
                    into.s[i].dc=dead0;into.s[i+1].dc=dead1;
                    into.vacant_zero.set(i,0);into.vacant_zero.set(i+1,0);
                    src[i]=src[i+1]=side;
                    ++dead_mask_pair_joins;++i;continue;
                }
            }
            if (i <= reg::exec_hi && src[i] == 3) {  // the high register of a pair, decided with its low one
                if (i <= 105) into.s[i].dc = false;
                continue;
            }
            if (skip && i <= reg::exec_hi && skip_partial(from, into, (uint32_t)i)) {
                src[i] = 1;
                if (i <= 105) into.s[i].dc = false;
                continue;
            }
            // a register one side never reads (translator 52, unread_on_edge): the view of the other side, with its
            // windows (not for lane masks and uniform masks, whose two halves and lane bits go together: they merge
            // as before). The same view on both sides stays marked only if both sides are marked.
            if (i <= 105) {
                RegView a = into.s[i], b = from.s[i];
                a.dc = b.dc = false;
                if (a == b && (!guarded_validity || (!partial_reg(old, i) && !partial_reg(from, i)))) {
                    if (into.s[i].dc) into.s[i].dc = marked(i);
                    continue;
                }
            }
            if (i <= 105 && (into.s[i].dc || marked(i))) {
                const bool fd = marked(i);
                if (into.s[i].dc != fd) {
                    const RegView& kept = into.s[i].dc ? from.s[i] : into.s[i];
                    if (!mask_view(kept.v) && !kept.umask) {
                        if (into.s[i].dc) into.s[i] = from.s[i], into.s[i].dc = false, src[i] = 2;
                        else src[i] = 1;
                        if (guarded_validity) into.s[i].known = false;
                        continue;
                    }
                }
                into.s[i].dc = false;  // (merged as before: the result is not marked)
            }
            if (into.s[i] == from.s[i]) continue;
            if (same_heap_desc(into.s[i], from.s[i])) continue;
            if (into.s[i].v == View::Ptr && from.s[i].v == View::Ptr) {
                // (translator 132) one pointer on both paths that differs only in its marks: still that pointer, as
                // before the marks existed; the marks merge to the weaker claim (note_root_far then keeps the direct path)
                RegView a = into.s[i], b = from.s[i];
                a.ptr_half = b.ptr_half = 0xff, a.ptr_edited = b.ptr_edited = false;
                if (a == b) {
                    if (into.s[i].ptr_half != from.s[i].ptr_half) into.s[i].ptr_half = 0xff;
                    into.s[i].ptr_edited = into.s[i].ptr_edited || from.s[i].ptr_edited;
                    continue;
                }
            }
            // In wave32 a skipped region may leave an opaque descriptor
            // word (or an earlier conflict between views) in a register
            // that the nonempty path turned into a mask. At the very first
            // instruction of this join, r |= ~EXEC or r = ~(r & EXEC)
            // overwrites all 32 bits on every empty arrival, including SCC.
            // No unknown bit is observed. The numeric
            // SGPR on that edge can contain anything; it is initialized by
            // the emitter and the operation destroys its entire value.
            // Do not generalize to a later use or to any EXEC write.
            if (wave && W == 32 && i <= 105 && edge_target >= 0 &&
                ((old.wave_exec_zero && (old.s[i].v == View::Desc || old.s[i].v == View::Conflict) && from.s[i].v == View::Data) ||
                 (from.wave_exec_zero && (from.s[i].v == View::Desc || from.s[i].v == View::Conflict) && old.s[i].v == View::Data))) {
                const size_t at = index_of(uint32_t(edge_target));
                if (at < insts.size()) {
                    const auto& first = insts[at];
                    if ((first.op == Op::s_orn2_b32 || first.op == Op::s_nand_b32) &&
                        first.ndst == 1 && first.nsrc == 2 &&
                        first.dst[0].enc == i && first.dst[0].width == 1 &&
                        first.src[0].enc == i && first.src[0].width == 1 &&
                        first.src[1].enc == reg::exec_lo && first.src[1].width == 1) {
                        into.s[i] = {View::Data, -1};
                        continue;
                    }
                }
            }
            if (skip && gives_way(from.s[i], into.s[i])) {
                if (i <= reg::exec_hi) src[i] = 1;
                continue;
            }
            if (into.s[i].v == View::Data && from.s[i].v == View::Data) {  // data either way
                uint8_t um = into.s[i].umask == from.s[i].umask ? into.s[i].umask : 0;  // a uniform mask either way (m<r> too)
                // 10.1: a uniform mask on one path, another number on the other: the number stays exact, the lane bit
                // m<r> keeps the windows in which the other path has no lane (no window: a number only, as before)
                if (!wave && !facts_strict && um == 0 && i <= 105 && (into.s[i].umask == 0) != (from.s[i].umask == 0)) {
                    const State& S = into.s[i].umask ? old : from;
                    const State& O = into.s[i].umask ? from : old;
                    um = S.s[i].umask;
                    if (um == 1) {
                        Valid v = vacuous_windows(S, kLb + (uint32_t)i, O);
                        if (v.w.empty()) um = 0;
                        else jwin[kLb + (uint32_t)i] = v;
                    } else if (um == 2) {
                        // the high dword of a 64-lane uniform mask: the pair's lane bit m<i-1> must be vacuous on the other
                        // path too, and the low dword must still be a uniform mask (audit of shader8 F3)
                        if (i == 0 || into.s[i - 1].v != View::Data || into.s[i - 1].umask != 1) {
                            um = 0;
                        } else {
                            Valid v = vacuous_windows(S, kLb + (uint32_t)i - 1, O);
                            auto it = jwin.find(kLb + (uint32_t)i - 1);
                            if (it != jwin.end()) v = valid_common(v, it->second);
                            if (v.w.empty()) um = 0;
                            else jwin[kLb + (uint32_t)i - 1] = v;
                        }
                    }
                }
                into.s[i] = {View::Data, -1};
                into.s[i].umask = um;
            } else if (into.s[i].v == View::MaskLo && umask_in(from, i)) {
                // a lane mask here, a uniform mask there: the lane bit is in m<r> on both paths (set_umask), so the
                // register stays a lane mask (no longer a number)
            } else if (into.s[i].v == View::MaskHi && i > 0 && umask_in(from, i - 1)) {
            } else if (from.s[i].v == View::MaskLo && umask_in(old, i)) {
                into.s[i] = from.s[i];
            } else if (from.s[i].v == View::MaskHi && i > 0 && umask_in(old, i - 1)) {
                into.s[i] = from.s[i];
            } else if (!wave && i <= 105 && vacuity_join(into, old, from, (uint32_t)i, src, jwin)) {
                // a lane mask or a number on one path, something else on the other, where no lane that uses it comes
                // from the other path (README.md 10.1)
            } else {
                into.s[i] = {View::Conflict, -1};
            }
        }
        for (int k = 0; k < 4; k++) into.spill_dirty[k] |= from.spill_dirty[k];
        const State* scc_side = nullptr;
        if (guarded_validity) {
            const bool ignored = marked(kSccDemand);
            if (into.scc_unread != ignored) scc_side = ignored ? &old : &from;
            into.scc_unread = into.scc_unread && ignored;
        }
        into.scc_known = scc_side ? scc_side->scc_known : into.scc_known && from.scc_known;
        if (scc_side || into.scc_val != from.scc_val) into.scc_val = -1;
        if (into.round != from.round) into.round = 0xff;
        if (wave) return;
        // facts: the pairs both paths have; windows per register
        std::vector<uint16_t> sub;
        std::set_intersection(old.sub.begin(), old.sub.end(), from.sub.begin(), from.sub.end(), std::back_inserter(sub));
        std::vector<uint32_t> regs;
        for (uint32_t e : old.win) regs.push_back(e >> 16), regs.push_back((e >> 16) >= kLb ? (e >> 16) - kLb : (e >> 16));
        for (uint32_t e : from.win) regs.push_back(e >> 16), regs.push_back((e >> 16) >= kLb ? (e >> 16) - kLb : (e >> 16));
        for (auto& [p, v] : jwin) regs.push_back(p);
        std::sort(regs.begin(), regs.end());
        regs.erase(std::unique(regs.begin(), regs.end()), regs.end());
        std::vector<uint32_t> win;
        std::vector<uint32_t> lost;
        for (uint32_t p : regs) {
            Valid v;
            if (p == kScc) {
                if (!into.scc_known) continue;
                v = scc_side ? valid_reg(*scc_side, p) : valid_common(valid_reg(old, p), valid_reg(from, p));
            } else if (p >= kLb) {
                uint32_t r = p - kLb;
                if (into.s[r].v != View::Data || !into.s[r].umask) continue;
                auto it = jwin.find(p);
                v = it != jwin.end() ? it->second : valid_common(valid_reg(old, p), valid_reg(from, p));
            } else {
                View rv = into.s[p].v;
                if (rv != View::MaskLo && rv != View::MaskHi && rv != View::Data) continue;  // a conflict now: refused anyway
                uint8_t k = src[p];
                // a side where p held a uniform mask, now a lane mask: its lane bit's windows too
                auto side = [&](const State& sd) {
                    Valid x = valid_reg(sd, p);
                    if ((rv == View::MaskLo || rv == View::MaskHi) && sd.s[p].v == View::Data && sd.s[p].umask) x = valid_common(x, valid_reg(sd, kLb + p));
                    if (rv == View::MaskHi && p > 0 && sd.s[p - 1].v == View::Data && sd.s[p - 1].umask) x = valid_common(x, valid_reg(sd, kLb + p - 1));
                    return x;
                };
                v = k == 3 ? jwin[p] : k == 1 ? side(old) : k == 2 ? side(from) : valid_common(side(old), side(from));
                // A number can hold a stale partial value on one arm
                // even though both arms' RegView is Data. A full-number
                // arm has the same exact vacuity proof as a view change:
                // a native mask empty on the partial arm excludes that
                // arm's stale bits from the named validity region.
                if(masked_scalar_alu&&k==0&&!v.full&&p<=105&&rv==View::Data&&
                    old.s[p].v==View::Data&&from.s[p].v==View::Data&&!old.s[p].umask&&!from.s[p].umask&&
                    !old.s[p].dc&&!from.s[p].dc){
                    // Keep a window already known on either arm if
                    // its selected lanes are empty on the other arm.
                    // This also handles a fixed-point revisit where the
                    // accumulated predecessor state is no longer full.
                    Valid extra_a=vacuous_windows(old,p,from);
                    Valid extra_b=vacuous_windows(from,p,old);
                    size_t n=v.w.size();
                    v.w.insert(v.w.end(),extra_a.w.begin(),extra_a.w.end());
                    v.w.insert(v.w.end(),extra_b.w.begin(),extra_b.w.end());
                    std::sort(v.w.begin(),v.w.end());v.w.erase(std::unique(v.w.begin(),v.w.end()),v.w.end());
                    if(v.w.size()>n)++masked_data_join_sites;
                }
            }
            if (v.full) continue;
            if (v.w.empty()) {
                lost.push_back(p);
                continue;
            }
            for (uint16_t x : v.w) win.push_back(p << 16 | x);
        }
        std::sort(win.begin(), win.end());
        win.erase(std::unique(win.begin(), win.end()), win.end());
        into.sub = std::move(sub);
        into.win = std::move(win);
        // names that are no longer masks on the joined state go (with the windows that name them)
        facts_sanitize(into, lost);
    }
    // ---- registers an edge never reads (translator 52) ----
    // The title's pixel programs load a light record only when its index is valid: `if (i >= 0) { r = record(i); ok =
    // (r.z | r.x) != 0; } else ok = false; if (ok && r.y != 0) { ... s_load_dwordx8 through r.x ... }`. The record's
    // registers hold a descriptor word or nothing on the `else` arm, so the join after the `if` made them partial and
    // the descriptor load through r.x was refused, although the `else` arm (ok = 0) always skips it. The windows of
    // README.md 10.1 cannot see that: the guard's own register is rewritten in place (s_orn2 s24, s26, s24).
    // Proof used instead, per edge and register: follow the edge's single path from its target while its branches are
    // decided by values the edge's state knows exactly (the console's own values on that path: constants of the code),
    // evaluating the scalar logic with known bits (x & 0 = 0, x | ~0 = ~0 whatever x holds); stop at the first branch it
    // cannot decide, at the end of the program or after 256 instructions. The register is unread on the edge when the
    // path does not read it before writing it, and it is written on the path or not live where the path stops
    // (liveness over all paths of the program). Then every execution that takes the edge writes the register before
    // reading it, so its value there is never observed and the join may take the other paths' value. The mark changes
    // joins only: a register still marked where it is read (on a path the edge's known values rule out, which the
    // lowering still visits) is read as the view it has, as before.
    static constexpr unsigned kSccDemand = 106;
    using Demand = std::bitset<kSccDemand + 1>;
    std::vector<Demand> live_in;   // per instruction: values some path from it reads before writing
    std::map<uint32_t, size_t> inst_at;       // code offset -> instruction index
    std::unordered_map<std::string, Demand> unread_cache;  // unread_on_edge by target, SCC and known values
    static bool opaque_sgpr_use(const Inst& i) {
        const char* n = gfx10::name(i.op);
        return i.op == Op::unknown || i.op == Op::s_setpc_b64 || i.op == Op::s_swappc_b64 || i.op == Op::s_call_b64 ||
               starts(n, "s_movrel") || starts(n, "v_movrel") || starts(n, "s_rfe") || starts(n, "s_cbranch_g") ||
               starts(n, "s_cbranch_join");
    }
    static bool ends_program(const Inst& i) {
        return i.op == Op::s_endpgm || i.op == Op::s_endpgm_saved || i.op == Op::s_code_end || i.op == Op::data_word;
    }
    static ScalarComparison scalar_comparison(const Inst& i) {
        switch (i.op) {
            case Op::s_cmp_eq_u32: case Op::s_cmp_lg_u32:
            case Op::s_cmp_eq_i32: case Op::s_cmp_lg_i32:
            case Op::s_cmp_lt_u32: case Op::s_cmp_le_u32: case Op::s_cmp_gt_u32: case Op::s_cmp_ge_u32:
            case Op::s_cmp_lt_i32: case Op::s_cmp_le_i32: case Op::s_cmp_gt_i32: case Op::s_cmp_ge_i32:
            case Op::s_bitcmp0_b32: case Op::s_bitcmp1_b32:
                break;
            default: return {};
        }
        auto value = [](const Operand& o) -> uint64_t {
            return o.is_sgpr() ? o.enc : o.is_const() ? (1ull << 32) | o.const_bits() : UINT64_MAX;
        };
        const uint64_t a = value(i.src[0]), b = value(i.src[1]);
        if (a == UINT64_MAX || b == UINT64_MAX) return {};
        return {i.op, a, b};
    }
    static bool comparison_clobbered(const ScalarComparison& c, const Inst& i) {
        if (c.op == Op::unknown) return false;
        if (opaque_sgpr_use(i)) return true;
        for (unsigned d = 0; d < i.ndst; ++d) {
            const auto& dst = i.dst[d];
            const uint32_t end = dst.enc + std::max<unsigned>(dst.width, 1);
            if ((dst.enc <= c.a && c.a < end) || (dst.enc <= c.b && c.b < end)) return true;
        }
        return false;
    }
    static bool scalar_split_view(const RegView& v) {
        // Heap indices can be overwritten independently of the register
        // holding the descriptor. Keep only views with self-contained data.
        return (v.v == View::Data && !v.umask) || v.v == View::PcLow || v.v == View::PcHigh ||
               (v.v == View::Desc && v.res >= 0 && v.idx == -1);
    }
    static void merge_scalar_alternatives(State& into, const State& a, const State& b, bool empty_exec_edge) {
        auto comparison = [](const State& s) {
            return s.split_views.empty() ? s.predicate.comparison : s.split_comparison;
        };
        const ScalarComparison cmp = comparison(a);
        into.split_views.clear();
        into.split_comparison = {};
        if (empty_exec_edge || cmp.op == Op::unknown || comparison(b) != cmp) return;
        if (a.split_views.empty() && b.split_views.empty() && a.predicate.value == b.predicate.value) return;

        auto reaches = [](const State& s, int value) {
            return !s.split_views.empty() || s.predicate.value == value;
        };
        auto view = [](const State& s, int value, unsigned r) -> RegView {
            if (s.split_views.empty()) {
                if (partial_reg(s, r) || partial_reg(s, kLb + r) || !scalar_split_view(s.s[r])) return {};
                RegView result = s.s[r];
                result.dc = false;
                return result;
            }
            auto it = std::lower_bound(s.split_views.begin(), s.split_views.end(), r,
                [](const ScalarAlternatives& split, unsigned reg) { return split.reg < reg; });
            return it != s.split_views.end() && it->reg == r ? it->by_value[value] : RegView{};
        };
        for (unsigned r = 0; r <= 105; ++r) {
            ScalarAlternatives split{(uint8_t)r, {}};
            for (int value : {0, 1}) {
                if (reaches(a, value)) split.by_value[value] = view(a, value, r);
                if (reaches(b, value)) {
                    const RegView alt = view(b, value, r);
                    if (!reaches(a, value)) split.by_value[value] = alt;
                    else if (alt != split.by_value[value]) split.by_value[value] = {};
                }
            }
            if (scalar_split_view(split.by_value[0]) && scalar_split_view(split.by_value[1]) &&
                split.by_value[0] != split.by_value[1])
                into.split_views.push_back(split);
        }
        if (!into.split_views.empty()) into.split_comparison = cmp;
    }
    void update_scalar_predicate() {
        if (comparison_clobbered(st.predicate.comparison, *in)) st.predicate = {};
        if (comparison_clobbered(st.scc_comparison, *in)) st.scc_comparison = {};
        if (comparison_clobbered(st.split_comparison, *in)) st.split_views.clear();
        else if (!st.split_views.empty())
            std::erase_if(st.split_views, [&](const ScalarAlternatives& split) {
                for (unsigned d = 0; d < in->ndst; ++d) {
                    const Operand& dst = in->dst[d];
                    if (!dst.is_sgpr()) continue;
                    const unsigned first = dst.enc > 0 ? dst.enc - 1 : 0;
                    const unsigned end = dst.enc + std::max<unsigned>(dst.width, 1) + 1;
                    if (first <= split.reg && split.reg < end) return true;
                }
                return false;
            });
        if (st.split_views.empty()) st.split_comparison = {};
        if (!strchr(gfx10::info(in->op).defs, 'c')) return;
        st.scc_comparison = {};
        if (!st.scc_known || partial_reg(st, kScc)) return;
        const ScalarComparison comparison = scalar_comparison(*in);
        if (comparison.op == Op::unknown) return;
        for (uint64_t r : {comparison.a, comparison.b})
            if (r <= 105 && (st.s[r].v != View::Data || partial_reg(st, (uint32_t)r))) return;
        st.scc_comparison = comparison;
    }
    void assume_scc(State& edge, int value) const {
        edge.scc_val = (int8_t)value;
        if (correlated_validity && edge.scc_comparison.op != Op::unknown) {
            edge.predicate = {edge.scc_comparison, (int8_t)value};
            if (!edge.split_views.empty() && edge.split_comparison == edge.scc_comparison) {
                for (const auto& split : edge.split_views) edge.s[split.reg] = split.by_value[value];
                std::erase_if(edge.win, [&](uint32_t win) {
                    const uint32_t reg = win >> 16;
                    return std::any_of(edge.split_views.begin(), edge.split_views.end(),
                        [&](const ScalarAlternatives& split) { return reg == split.reg || reg == kLb + split.reg; });
                });
                edge.split_views.clear();
                edge.split_comparison = {};
            }
        }
    }
    // SGPRs (s0..s105) the instruction reads, and those it always writes whole (scalar ALU, scalar loads, vector
    // compares and lane reads; a conditional move, a scalar compare and other vector writes count as no write)
    static void sgpr_use(const Inst& i, Demand& rd, Demand& wr) {
        auto add = [](Demand& b, const Operand& o) {
            if (o.enc == reg::scc) b.set(kSccDemand);
            if (o.enc > 105) return;
            for (uint32_t k = 0; k < o.width && o.enc + k <= 105; k++) b.set(o.enc + k);
        };
        // VINTRP and the packed f16 interpolation forms encode an
        // attribute/channel in fields that decode into Operand. It is
        // not an SGPR read (the same distinction in facts_precheck).
        if (!starts(gfx10::name(i.op), "v_interp_"))
            for (int k = 0; k < i.nsrc; k++) add(rd, i.src[k]);
        add(rd, i.rsrc), add(rd, i.samp), add(rd, i.soffset);
        for (int k = 0; k < i.naddr; k++) add(rd, i.addr[k]);
        if (reads_dst(i))
            for (int k = 0; k < i.ndst; k++) add(rd, i.dst[k]);
        bool writes = (i.fmt == gfx10::Fmt::SOP1 || i.fmt == gfx10::Fmt::SOP2 || i.fmt == gfx10::Fmt::SMEM) &&
                      i.op != Op::s_cmov_b32 && i.op != Op::s_cmov_b64;
        // (SOPK: s_cmpk only compares, s_cmovk is conditional, s_setreg writes MODE)
        if (i.fmt == gfx10::Fmt::SOPK) writes = i.op == Op::s_movk_i32 || i.op == Op::s_addk_i32 || i.op == Op::s_mulk_i32 || i.op == Op::s_getreg_b32;
        // vector writes of a scalar register that always write all of it: a compare's mask (a bit per lane, 0 for an
        // inactive lane) and a lane read (LLVM AMDGPU and ACO model both as whole definitions); not v_cmpx (EXEC)
        const char* n = gfx10::name(i.op);
        if ((i.fmt == gfx10::Fmt::VOPC && !starts(n, "v_cmpx")) || i.op == Op::v_readlane_b32 || i.op == Op::v_readfirstlane_b32) writes = true;
        if (writes)
            for (int k = 0; k < i.ndst; k++) add(wr, i.dst[k]);
        if (strchr(gfx10::info(i.op).uses, 'c') || i.op == Op::s_cbranch_scc0 || i.op == Op::s_cbranch_scc1)
            rd.set(kSccDemand);
        if (strchr(gfx10::info(i.op).defs, 'c')) wr.set(kSccDemand);
    }
    size_t index_of(uint32_t offset) const {
        auto it = inst_at.find(offset);
        return it == inst_at.end() ? insts.size() : it->second;
    }
    bool has_guard_loop_shape() const {
        if(wave||g.stage!=HwStage::PS)return false;
        return std::any_of(insts.begin(),insts.end(),[](const Inst& i){return i.is_branch()&&i.target<=i.offset;});
    }
    void compute_live_in() {
        live_in.assign(insts.size() + 1, {});
        inst_at.clear();
        for (size_t k = 0; k < insts.size(); k++) inst_at[insts[k].offset] = k;
        if(guard_loop_validity){
            guard_loop_heads.clear();
            for(size_t k=0;k<insts.size();++k)if(insts[k].is_branch()&&insts[k].target<=insts[k].offset){
                size_t at=index_of(insts[k].target);
                if(at<insts.size())guard_loop_heads.push_back(at);
            }
            std::sort(guard_loop_heads.begin(),guard_loop_heads.end());
            guard_loop_heads.erase(std::unique(guard_loop_heads.begin(),guard_loop_heads.end()),guard_loop_heads.end());
        }
        std::vector<Demand> rd(insts.size()), wr(insts.size());
        std::vector<char> opaque(insts.size());
        for (size_t k = 0; k < insts.size(); k++) opaque[k] = opaque_sgpr_use(insts[k]), sgpr_use(insts[k], rd[k], wr[k]);
        Demand all;
        all.set();
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t k = insts.size(); k-- > 0;) {
                const Inst& i = insts[k];
                Demand out;
                if (!opaque[k] && !ends_program(i)) {
                    if (i.is_branch()) {
                        const size_t t = index_of(i.target);
                        out |= t < insts.size() ? live_in[t] : all;
                    }
                    if (i.op != Op::s_branch && k + 1 < insts.size()) out |= live_in[k + 1];
                }
                const Demand in = opaque[k] ? all : rd[k] | (out & ~wr[k]);
                if (in != live_in[k]) live_in[k] = in, changed = true;
            }
        }
    }
    // edge_scc: SCC as the edge implies it (the taken and the not-taken edge of s_cbranch_scc0/1), -1 not implied
    struct GuardState {
        uint32_t mask[128] = {}, bits[128] = {};
        Demand taint[kSccDemand + 1];
        Demand vcc_taint[2];
        int scc = -1;
        ScalarPredicate predicate;
        bool operator==(const GuardState&) const = default;

        void merge(const GuardState& other) {
            for (unsigned r = 0; r < 128; ++r) {
                mask[r] &= other.mask[r] & ~(bits[r] ^ other.bits[r]);
                bits[r] &= mask[r];
            }
            for (unsigned r = 0; r <= kSccDemand; ++r) taint[r] |= other.taint[r];
            for (unsigned w = 0; w < 2; ++w) vcc_taint[w] |= other.vcc_taint[w];
            if (scc != other.scc) scc = -1;
            if (predicate != other.predicate) predicate = {};
        }
    };
    Demand unread_on_edge(const State& s, uint32_t target, int edge_scc = -1) {
        if (live_in.empty()) compute_live_in();
        // Known bits of each register on the edge's path (exact console values), and per register the set of
        // candidate registers whose unknown edge value it may depend on (taint). Candidates: the registers whose value
        // the edge does not know. A candidate is observed when a value depending on it reaches anything but scalar
        // logic whose result the known bits fix (x | ~0, x & 0, a select between equal constants), or is live where
        // the path stops.
        GuardState proof;
        Demand cand;
        for (uint32_t r = 0; r < 106; r++) {
            const bool known = s.s[r].v == View::Data && s.s[r].known &&
                               (!guarded_validity || (!partial_reg(s, r) && !partial_reg(s, kLb + r)));
            if (known) proof.mask[r] = ~0u, proof.bits[r] = s.s[r].value;
            else cand.set(r), proof.taint[r].set(r);
        }
        const bool exact_scc = s.scc_known && (!guarded_validity || !partial_reg(s, kScc));
        proof.scc = edge_scc >= 0 ? edge_scc : exact_scc ? s.scc_val : -1;
        if (correlated_validity) proof.predicate = s.predicate;
        if (guarded_validity) {
            if (proof.scc < 0) cand.set(kSccDemand), proof.taint[kSccDemand].set(kSccDemand);
            if (!wave) {
                for (unsigned r : {reg::vcc_lo, reg::exec_lo})
                    if (name_ok(s, r) && le(s, r, kZ)) {
                        proof.mask[r] = ~0u;
                        if (W == 64) proof.mask[r + 1] = ~0u;
                    }
            }
        }
        // the result depends only on the target, SCC and the known values: computed once per lowering for each
        std::string key;
        auto append = [&](const auto& v) { key.append(reinterpret_cast<const char*>(&v), sizeof v); };
        append(target);
        append(proof.scc);
        append(proof.mask);
        append(proof.bits);
        if (correlated_validity) {
            append(proof.predicate.comparison.op);
            append(proof.predicate.comparison.a);
            append(proof.predicate.comparison.b);
            append(proof.predicate.value);
        }
        // An isolated retry only revisits missing proofs for words with a
        // partial value or an incompatible view. The eligibility set must
        // also distinguish cache entries for this stronger proof.
        Demand eligible;
        if (isolated_validity) {
            for (unsigned r = 0; r <= 105; ++r) {
                const View v = s.s[r].v;
                if (partial_reg(s, r) || v == View::Desc || v == View::Conflict || mask_view(v) || (guard_loop_validity&&v==View::Undef))
                    eligible.set(r);
            }
            append(eligible);
        }
        auto cached = unread_cache.find(key);
        if (cached != unread_cache.end()) return cached->second;
        Demand result = unread_walk(target, proof, cand);
        if (isolated_validity) {
            eligible &= cand & ~result;
            // At most 106 independent bounded walks. This cannot change a
            // previously successful translation: it is a final retry only.
            for (unsigned r = 0; r <= 105; ++r) {
                if (!eligible[r]) continue;
                Demand one;
                one.set(r);
                GuardState isolated = proof;
                for (auto& t : isolated.taint) t &= one;
                for (auto& t : isolated.vcc_taint) t &= one;
                ++isolated_queries;
                result |= unread_walk(target, isolated, one);
            }
        }
        unread_cache.emplace(std::move(key), result);
        return result;
    }
    Demand unread_walk(uint32_t target, GuardState proof, const Demand& cand) {
        Demand observed;
        auto& km = proof.mask;
        auto& kv = proof.bits;
        auto& taint = proof.taint;
        auto& scc = proof.scc;
        auto& tscc = taint[kSccDemand];
        // On a guarded retry, visit each forward instruction once. All pending edges to the same instruction
        // agree only on the intersection of their known bits and can demand the union of their inputs.
        std::map<size_t, GuardState> pending;
        size_t k = index_of(target);
        auto observe_live = [&](size_t at, const GuardState& edge) {
            Demand demand = at < insts.size() ? live_in[at] : Demand{}.set();
            if (!guarded_validity) demand.set(kSccDemand);
            for (unsigned r = 0; r <= kSccDemand; ++r)
                if (demand[r]) observed |= edge.taint[r];
            // The ordinary liveness table has no VCC words.
            if (correlated_validity) observed |= edge.vcc_taint[0] | edge.vcc_taint[1];
        };
        // A path that has destroyed/redefined every descendant of this
        // one candidate cannot subsequently observe its incoming value.
        // Do not merge that irrelevant path's unknown guard bits into the
        // path where the candidate is still live. Observe (refuse) rather
        // than prune any remaining dependency at a loop or the walk limit.
        const bool singleton = isolated_validity && cand.count() == 1;
        // Only a final single-input proof may cross a native backedge.
        // Store one monotone abstract entry per bounded set of loop heads;
        // each revisit loses known bits / unions taint, or closes the loop.
        const bool loop_walk=guard_loop_validity&&singleton&&!guard_loop_heads.empty()&&guard_loop_heads.size()<=32;
        std::map<size_t,GuardState> loop_entries;
        bool closed_loop=false;
        auto loop_head=[&](size_t at){return std::binary_search(guard_loop_heads.begin(),guard_loop_heads.end(),at);};
        auto carries_unobserved = [&](const GuardState& edge) {
            const Demand wanted = cand & ~observed;
            for (const auto& t : edge.taint) if ((t & wanted).any()) return true;
            for (const auto& t : edge.vcc_taint) if ((t & wanted).any()) return true;
            return false;
        };
        auto queue_edge = [&](size_t at, const GuardState& edge) {
            if (singleton && !carries_unobserved(edge)) { ++isolated_pruned; return; }
            if (at >= insts.size() || (at <= k && !(loop_walk&&loop_head(at)))) {
                // Unproved loops and malformed targets retain ordinary liveness demand.
                observe_live(at, correlated_validity ? edge : proof);
                return;
            }
            auto [pos, inserted] = pending.try_emplace(at, edge);
            if (!inserted) pos->second.merge(edge);
        };
        const int limit = loop_walk ? 4096 : guarded_validity ? 1536 : 256;
        for (int steps = 0; observed != cand; ++steps) {
            if (k >= insts.size() || steps == limit) {
                observe_live(k, proof);
                if (!pending.empty() && !correlated_validity && g.stage != HwStage::PS) return {};
                // The budget is exhausted. Every outstanding path can still observe any input reaching a live
                // register at its own successor: demand everything still live on each pending edge, including
                // descendants of the original values copied to other registers. Each edge carries its own source
                // dependencies. Pixel shaders on every guarded retry (shader18, translator 80/98); every stage on the
                // correlated retry (pathsens, translator 99).
                for (const auto& [at, edge] : pending) observe_live(at, edge);
                break;
            }
            if (singleton && !carries_unobserved(proof)) {
                ++isolated_pruned;
                if (pending.empty()) break;
                auto next = pending.begin();
                k = next->first, proof = next->second;
                pending.erase(next);
                continue;
            }
            if (auto pos = pending.find(k); pos != pending.end()) {
                proof.merge(pos->second);
                pending.erase(pos);
            }
            if(loop_walk&&loop_head(k)){
                auto [pos,inserted]=loop_entries.try_emplace(k,proof);
                if(!inserted){
                    GuardState joined=pos->second;joined.merge(proof);
                    if(joined==pos->second){
                        // Already explored every possible successor of this
                        // abstract entry. No newly arriving information.
                        closed_loop=true;
                        if(pending.empty())break;
                        auto next=pending.begin();k=next->first;proof=next->second;pending.erase(next);continue;
                    }
                    pos->second=joined;proof=joined;
                }
            }
            const Inst& i = insts[k];
            if (opaque_sgpr_use(i)) {
                if (!correlated_validity) return {};
                observe_live(k, proof); // opaque instructions have all SGPRs live
                if (pending.empty()) break;
                auto next = pending.begin();
                k = next->first, proof = next->second;
                pending.erase(next);
                continue;
            }
            Demand rd, wr, depends;
            sgpr_use(i, rd, wr);
            for (uint32_t r = 0; r <= kSccDemand; r++)
                if (rd[r]) depends |= taint[r];
            if (correlated_validity) {
                auto read_vcc = [&](const Operand& o) {
                    const unsigned end = unsigned(o.enc) + o.width;
                    for (unsigned w = 0; w < 2; ++w)
                        if (o.enc <= reg::vcc_lo + w && reg::vcc_lo + w < end)
                            depends |= proof.vcc_taint[w];
                };
                if (!starts(gfx10::name(i.op), "v_interp_"))
                    for (unsigned r = 0; r < i.nsrc; ++r) read_vcc(i.src[r]);
                for (unsigned r = 0; r < i.naddr; ++r) read_vcc(i.addr[r]);
                read_vcc(i.rsrc);
                read_vcc(i.samp);
                read_vcc(i.soffset);
                if (reads_dst(i))
                    for (unsigned r = 0; r < i.ndst; ++r) read_vcc(i.dst[r]);
                if (i.op == Op::s_cbranch_vccz || i.op == Op::s_cbranch_vccnz)
                    depends |= proof.vcc_taint[0] | proof.vcc_taint[1];
            }
            if (ends_program(i)) {
                observed |= depends;
                if (!guarded_validity) observed |= tscc;
                if (pending.empty()) break;
                auto next = pending.begin();
                k = next->first, proof = next->second;
                pending.erase(next);
                continue;
            }
            if (i.is_branch()) {
                const size_t t = index_of(i.target);
                const bool scc_test = i.op == Op::s_cbranch_scc0 || i.op == Op::s_cbranch_scc1;
                const int taken_scc = i.op == Op::s_cbranch_scc1 ? 1 : 0;
                int take = i.op == Op::s_branch ? 1 : scc_test && scc >= 0 ? int(scc == taken_scc) : -1;
                if (guarded_validity) {
                    // Only prove an empty mask here. The lane/quad model may see an empty
                    // subset of a native nonempty wave, so nonzero does not choose an edge.
                    const bool exec_test = i.op == Op::s_cbranch_execz || i.op == Op::s_cbranch_execnz;
                    const bool vcc_test = i.op == Op::s_cbranch_vccz || i.op == Op::s_cbranch_vccnz;
                    const unsigned r = exec_test ? reg::exec_lo : reg::vcc_lo;
                    if ((exec_test || vcc_test) && km[r] == ~0u && kv[r] == 0 &&
                        (W == 32 || (km[r + 1] == ~0u && kv[r + 1] == 0)))
                        take = i.op == Op::s_cbranch_execz || i.op == Op::s_cbranch_vccz;
                }
                observed |= depends;
                if (!guarded_validity) {
                    if (take >= 0) { k = take ? t : k + 1; continue; }
                    observe_live(t, proof);
                    if (k + 1 < insts.size()) observe_live(k + 1, proof);
                    break;
                }
                if (take != 0) {
                    GuardState edge = proof;
                    if (scc_test) edge.scc = taken_scc, edge.taint[kSccDemand].reset();
                    queue_edge(t, edge);
                }
                if (take != 1) {
                    if (scc_test) scc = 1 - taken_scc, tscc.reset();
                    ++k;
                    continue;
                }
                if (pending.empty()) break;
                auto next = pending.begin();
                k = next->first, proof = next->second;
                pending.erase(next);
                continue;
            }
            if (correlated_validity && comparison_clobbered(proof.predicate.comparison, i)) proof.predicate = {};
            // known bits of an operand (part: which dword of a 64-bit operand); other registers (EXEC, VCC, M0): unknown
            auto opnd = [&](const Operand& o, unsigned part, uint32_t& m, uint32_t& v) {
                m = 0, v = 0;
                if (o.enc == reg::literal) {
                    if (!part) m = ~0u, v = o.lit;  // (the high dword of a 64-bit literal operand: not taken)
                    return;
                }
                if (o.enc >= reg::zero && o.enc <= reg::neg_last) {  // inline integers, sign-extended to 64 bits
                    const uint32_t b = o.const_bits();
                    m = ~0u, v = part ? ((int32_t)b < 0 ? ~0u : 0u) : b;
                    return;
                }
                if (o.enc == reg::scc && !part && scc >= 0) {  // (s_mov_b32 s, scc: SCC saved as a number)
                    m = ~0u, v = (uint32_t)scc;
                    return;
                }
                if (o.enc + part < (guarded_validity ? 128u : 106u)) m = km[o.enc + part], v = kv[o.enc + part];
            };
            const unsigned parts = i.ndst && i.dst[0].width == 2 ? 2u : 1u;
            bool done = false;
            uint32_t rm[2] = {0, 0}, rv[2] = {0, 0};
            const bool cmpk = correlated_validity && i.fmt == gfx10::Fmt::SOPK && starts(gfx10::name(i.op), "s_cmpk_");
            const bool compare_mask = correlated_validity && i.ndst == 1 && i.dst[0].enc == reg::vcc_lo &&
                                      (i.op == Op::v_cmp_eq_i32 || i.op == Op::v_cmp_eq_u32);
            // All ordinary VALU comparisons write every bit of their
            // destination mask (RDNA2: VCC[n] = EXEC[n] & comparison[n]).
            // Even a compare we conservatively treat as observing its own
            // scalar inputs cannot retain a PREVIOUS compare's VCC taint.
            const bool quad_overwrite = correlated_validity && !wave && W==64 && g.stage==HwStage::PS && full_quad_compare(i);
            if (quad_overwrite && (proof.vcc_taint[0].any() || proof.vcc_taint[1].any())) ++quad_taint_overwrites;
            const bool vcc_compare_overwrite = correlated_validity && i.fmt == gfx10::Fmt::VOPC &&
                ((!i.has_sdwa && !i.has_dpp && !i.has_dpp8 &&
                  !starts(gfx10::name(i.op), "v_cmpx") && i.ndst == 1 && i.dst[0].enc == reg::vcc_lo) ||
                 quad_overwrite);
            if (i.fmt == gfx10::Fmt::SOP1 || i.fmt == gfx10::Fmt::SOP2) {
                done = true;
                for (unsigned p = 0; p < parts && done; p++) {
                    uint32_t am, av, bm = 0, bv = 0;
                    opnd(i.src[0], p, am, av);
                    if (i.nsrc > 1) opnd(i.src[1], p, bm, bv);
                    const uint32_t a0 = am & ~av, a1 = am & av, b0 = bm & ~bv, b1 = bm & bv;  // known zeros and ones
                    uint32_t z = 0, o = 0;
                    if (i.op == Op::s_mov_b32 || i.op == Op::s_mov_b64) z = a0, o = a1;
                    else if (i.op == Op::s_not_b32 || i.op == Op::s_not_b64) z = a1, o = a0;
                    else if (i.op == Op::s_and_b32 || i.op == Op::s_and_b64) z = a0 | b0, o = a1 & b1;
                    else if (i.op == Op::s_or_b32 || i.op == Op::s_or_b64) z = a0 & b0, o = a1 | b1;
                    else if (i.op == Op::s_andn2_b32 || i.op == Op::s_andn2_b64) z = a0 | b1, o = a1 & b0;
                    else if (i.op == Op::s_orn2_b32 || i.op == Op::s_orn2_b64) z = a0 & b1, o = a1 | b0;
                    else if (i.op == Op::s_nand_b32 || i.op == Op::s_nand_b64) z = a1 & b1, o = a0 | b0;
                    else if (i.op == Op::s_nor_b32 || i.op == Op::s_nor_b64) z = a1 | b1, o = a0 & b0;
                    else if (i.op == Op::s_xor_b32 || i.op == Op::s_xor_b64) z = (a0 & b0) | (a1 & b1), o = (a0 & b1) | (a1 & b0);
                    else if (i.op == Op::s_xnor_b32 || i.op == Op::s_xnor_b64) z = (a0 & b1) | (a1 & b0), o = (a0 & b0) | (a1 & b1);
                    else if (correlated_validity && (i.op == Op::s_bfe_u32 || i.op == Op::s_bfe_i32 ||
                                                     i.op == Op::s_lshl_b32)) {
                        // Keep the dependency until a later guard kills it.
                        // There is no known-bit result for these transfers.
                    } else if (i.op == Op::s_cselect_b32 || i.op == Op::s_cselect_b64) {
                        // the chosen operand; with SCC unknown, the bits both operands agree on
                        if (scc == 1) z = a0, o = a1;
                        else if (scc == 0) z = b0, o = b1;
                        else z = a0 & b0, o = a1 & b1;
                    } else {
                        done = false;
                    }
                    rm[p] = z | o, rv[p] = o;
                }
                if (done && wr[kSccDemand]) {
                    // SCC of the logic operations: the result is not zero
                    bool any1 = false, all = true;
                    for (unsigned p = 0; p < parts; p++) any1 = any1 || (rv[p] & rm[p]), all = all && rm[p] == ~0u;
                    // A nonempty native mask can be empty in this host lane or quad.
                    // Only an all-ones lane mask is nonempty in every representation.
                    bool ones = true;
                    for (unsigned p = 0; p < parts; ++p) ones = ones && rv[p] == ~0u;
                    const bool nonzero = any1 && (!guarded_validity || wave || ones);
                    scc = nonzero ? 1 : all && !any1 ? 0 : -1;
                }
            } else if (cmpk) {
                scc = -1;
                done = true;
            } else if (compare_mask) {
                // A standard VALU compare writes all VCC bits. Inactive lanes
                // contribute zero. Its scalar inputs may affect the other bits.
                done = true;
            } else if (guarded_validity && i.op == Op::s_movk_i32) {
                rm[0] = ~0u;
                rv[0] = uint32_t((int32_t)i.imm);
                done = true;
            } else if (i.fmt == gfx10::Fmt::SOPC) {
                uint32_t am, av, bm, bv;
                opnd(i.src[0], 0, am, av), opnd(i.src[1], 0, bm, bv);
                scc = -1;
                if (am == ~0u && bm == ~0u) {
                    const int32_t sa = (int32_t)av, sb = (int32_t)bv;
                    if (i.op == Op::s_cmp_eq_u32 || i.op == Op::s_cmp_eq_i32) scc = av == bv;
                    else if (i.op == Op::s_cmp_lg_u32 || i.op == Op::s_cmp_lg_i32) scc = av != bv;
                    else if (i.op == Op::s_cmp_lt_i32) scc = sa < sb;
                    else if (i.op == Op::s_cmp_le_i32) scc = sa <= sb;
                    else if (i.op == Op::s_cmp_gt_i32) scc = sa > sb;
                    else if (i.op == Op::s_cmp_ge_i32) scc = sa >= sb;
                    else if (i.op == Op::s_cmp_lt_u32) scc = av < bv;
                    else if (i.op == Op::s_cmp_le_u32) scc = av <= bv;
                    else if (i.op == Op::s_cmp_gt_u32) scc = av > bv;
                    else if (i.op == Op::s_cmp_ge_u32) scc = av >= bv;
                }
                if (guarded_validity && (am & bm & (av ^ bv))) {
                    if (i.op == Op::s_cmp_eq_u32 || i.op == Op::s_cmp_eq_i32) scc = 0;
                    if (i.op == Op::s_cmp_lg_u32 || i.op == Op::s_cmp_lg_i32) scc = 1;
                }
                if ((i.op == Op::s_bitcmp0_b32 || i.op == Op::s_bitcmp1_b32) && bm == ~0u) {
                    const uint32_t bit = 1u << (bv & 31);
                    if (am & bit) scc = ((av & bit) != 0) == (i.op == Op::s_bitcmp1_b32);
                }
                if (correlated_validity && scc < 0 && proof.predicate.value >= 0 &&
                    scalar_comparison(i) == proof.predicate.comparison) {
                    // The comparison still reads these operands in emitted code.
                    // Its repetition only discharges demands on other registers.
                    observed |= depends;
                    scc = proof.predicate.value;
                }
                done = true;
            }
            if (!done) observed |= depends;  // anything else that reads a candidate's value observes it
            // what the instruction writes: the evaluated known bits (a value they fix depends on nothing), or nothing
            // known (a value computed from observed registers or from none: no taint)
            for (int d = 0; !cmpk && d < i.ndst; d++) {
                bool fixed = done && d == 0;
                for (uint32_t p = 0; p < i.dst[d].width; p++) fixed = fixed && p < 2 && rm[p] == ~0u;
                for (uint32_t p = 0; p < i.dst[d].width; p++) {
                    const uint32_t r = i.dst[d].enc + p;
                    const bool kept = done && d == 0 && p < 2;
                    if (r < (guarded_validity ? 128u : 106u)) {
                        km[r] = kept ? rm[p] : 0u, kv[r] = kept ? rv[p] : 0u;
                    }
                    if (r <= 105) {
                        const Demand t = done && !fixed ? depends : Demand{};
                        // a write that may leave bits of the old value (a vector carry-out, a conditional move) or
                        // that is no write (s_cmpk names its operand as a result) keeps the old value's taint
                        taint[r] = wr[r] ? t : taint[r] | t;
                    } else if (correlated_validity && (r == reg::vcc_lo || r == reg::vcc_hi)) {
                        const bool overwrite = compare_mask || vcc_compare_overwrite ||
                            ((i.fmt == gfx10::Fmt::SOP1 || i.fmt == gfx10::Fmt::SOP2) &&
                             i.op != Op::s_cmov_b32 && i.op != Op::s_cmov_b64);
                        Demand& bits = proof.vcc_taint[r - reg::vcc_lo];
                        if (overwrite) bits.reset();
                        if (done && !fixed) bits |= depends;
                    } else if (done && !fixed) {
                        observed |= depends;  // (EXEC, VCC or M0 from a candidate: not followed)
                    }
                }
            }
            if (guarded_validity && (strchr(gfx10::info(i.op).defs, 'E') || strchr(gfx10::info(i.op).defs, 'e') ||
                                     strchr(gfx10::info(i.op).defs, 'X'))) {
                km[reg::exec_lo] = km[reg::exec_hi] = kv[reg::exec_lo] = kv[reg::exec_hi] = 0;
            }
            if (wr[kSccDemand]) {
                if (!done) scc = -1;
                tscc = done && scc < 0 ? depends : Demand{};
            }
            k++;
        }
        if(loop_walk&&closed_loop&&(cand&~observed).any())++guard_loop_proofs;
        return cand & ~observed;
    }

    // On a skip edge, a register that is partial there and exact on the other path gives way as a conflict did before
    // translator 21 (the "EXEC empty" trust of gives_way, README.md 10.1: inherited, not proven by the windows)
    static bool skip_partial(const State& skip_side, const State& other, uint32_t i) {
        bool ps = partial_reg(skip_side, i) || partial_reg(skip_side, kLb + i);
        bool po = partial_reg(other, i) || partial_reg(other, kLb + i);
        // (only to a number or a mask, as gives_way: never to a descriptor word or a pointer; audit of shader8 F6)
        return ps && !po && (other.s[i].v == View::Data || mask_view(other.s[i].v));
    }
    // The windows of register p in s become those of p in from.
    static void win_replace(State& s, uint32_t p, const State& from) {
        std::vector<uint32_t> w;
        for (uint32_t e : s.win)
            if ((e >> 16) != p) w.push_back(e);
        for (uint32_t e : from.win)
            if ((e >> 16) == p) w.push_back(e);
        std::sort(w.begin(), w.end());
        s.win = std::move(w);
    }
    // 10.1, join of a register that is a lane mask (wave64: the pair) or a number on one path and something else on the
    // other: it stays what the valid path has, with the windows of that path (every pair of the other path, if exact
    // there) in which the other path has no lane. No window: a conflict, as before.
    bool facts_strict = false;  // run: no vacuity joins (they did not settle)
    bool vacuity_join(State& into, const State& old, const State& from, uint32_t i, uint8_t* src, std::map<uint32_t, Valid>& jwin) {
        if (facts_strict) return false;
        auto mask_at = [&](const State& s) {
            return s.s[i].v == View::MaskLo && (W == 32 || (i <= 104 && s.s[i + 1].v == View::MaskHi));
        };
        auto other_mask = [&](const State& s) {
            // nothing of a lane mask or a uniform mask in the register(s) on the other path
            for (uint32_t k = i; k < i + (W == 64 ? 2u : 1u); k++)
                if (s.s[k].v == View::MaskLo || s.s[k].v == View::MaskHi || (s.s[k].v == View::Data && s.s[k].umask)) return false;
            return true;
        };
        for (int side = 0; side < 2; side++) {
            const State& S = side ? from : old;
            const State& O = side ? old : from;
            if (mask_at(S) && other_mask(O)) {
                Valid v = vacuous_windows(S, i, O);
                if (v.w.empty()) return false;
                into.s[i] = S.s[i];
                src[i] = 3, jwin[i] = v;
                if (W == 64) into.s[i + 1] = S.s[i + 1], src[i + 1] = 3, jwin[i + 1] = v;
                return true;
            }
            if (S.s[i].v == View::Data && O.s[i].v != View::Data && O.s[i].v != View::MaskLo && O.s[i].v != View::MaskHi) {
                Valid v = vacuous_windows(S, i, O);
                if (v.w.empty()) return false;
                uint8_t um = S.s[i].umask;
                if (um == 1) {
                    // its lane bit m<r> is stale on the other path as well
                    Valid lb = vacuous_windows(S, kLb + i, O);
                    if (lb.w.empty()) um = 0;
                    else jwin[kLb + i] = lb;
                } else if (um == 2) {  // (the high dword: the pair's lane bit, audit of shader8 F3)
                    if (i == 0 || into.s[i - 1].v != View::Data || into.s[i - 1].umask != 1) {
                        um = 0;
                    } else {
                        Valid lb = vacuous_windows(S, kLb + i - 1, O);
                        auto it = jwin.find(kLb + i - 1);
                        if (it != jwin.end()) lb = valid_common(lb, it->second);
                        if (lb.w.empty()) um = 0;
                        else jwin[kLb + i - 1] = lb;
                    }
                }
                into.s[i] = {View::Data, -1};
                into.s[i].umask = um;
                src[i] = 3, jwin[i] = v;
                return true;
            }
        }
        return false;
    }
    // Pairs and windows may only name masks of this state; a register that loses its last window is a conflict.
    void facts_sanitize(State& s, std::vector<uint32_t>& lost) {
        std::vector<uint16_t> sub;
        for (uint16_t e : s.sub)
            if (name_ok(s, e >> 8) && name_ok(s, e & 0xff)) sub.push_back(e);
        s.sub = std::move(sub);
        std::vector<uint32_t> win;
        for (uint32_t e : s.win) {
            uint32_t r = e >> 8 & 0xff, q = e & 0xff;
            if (name_ok(s, r) && (q == kNo || name_ok(s, q))) win.push_back(e);
            else lost.push_back(e >> 16);
        }
        s.win = std::move(win);
        for (uint32_t p : lost) {
            if (partial_reg(s, p)) continue;
            if (p == kScc) {
                s.scc_known = false;
                continue;
            }
            if (p >= kLb) {
                s.s[p - kLb].umask = 0;
                if (p - kLb + 1 < kRegs && s.s[p - kLb + 1].umask == 2) s.s[p - kLb + 1].umask = 0;
                continue;
            }
            if (p > reg::exec_hi) continue;
            if (s.s[p].v == View::MaskLo && W == 64 && s.s[p + 1].v == View::MaskHi) s.s[p + 1] = {View::Conflict, -1};
            if (s.s[p].v == View::MaskHi && p > 0 && s.s[p - 1].v == View::MaskLo) s.s[p - 1] = {View::Conflict, -1};
            s.s[p] = {View::Conflict, -1};
        }
    }

    State entry_state() {
        // user data per the root layout, then the stage's system values
        State s0;
        s0.reached = true;
        s0.vacant_zero.set(reg::exec_lo, 1);
        s0.vacant_zero.set(reg::exec_hi, W == 32 ? 3 : 2);
        s0.round = (uint8_t)(g.float_mode & 0xf);
        if (g.float_mode & 3) refuse(sfmt("float mode %#x: f32 results rounded other than to nearest even", g.float_mode));
        // graphics: at most 32 user registers (a container record can say more: the root signature's whole user data)
        uint32_t r2 = g.pgm_rsrc2, user = g.stage == HwStage::CS ? (r2 >> 1 & 0x1f) : std::min<uint32_t>(g.top_user_dword, 32);
        f.root_consts.clear();
        bool spilled = false;
        for (auto& rl : g.root_layout) {
            if (rl.root_type == 0) {
                int res = resource(2, rl.root_slot, 0, 0);
                f.resources[res].kind = 13;
                f.resources[res].count = rl.num_user_regs;
            }
            if (rl.root_type != 4 && rl.num_user_regs && rl.user_dword + rl.num_user_regs > user && rl.user_dword >= g.spill_base) spilled = true;
            for (uint32_t k = 0; k < rl.num_user_regs && rl.user_dword + k < user; k++) {
                uint32_t r = rl.user_dword + k;
                if (rl.root_type == 0) {
                    s0.s[r] = {View::Data, (int16_t)(g.offline ? (int)r : -1), false, 0, g.offline ? -2 : -1};
                    int res = resource(2, rl.root_slot, 0, 0);
                    f.resources[res].kind = 13;
                    f.resources[res].count = rl.num_user_regs;
                    f.root_consts.push_back({r, (uint32_t)res, k});
                } else {
                    s0.s[r] = {View::Ptr, (int16_t)rl.user_dword};
                    s0.s[r].ptr_half = uint8_t(k < 2 ? k : 0xff);   // (translator 132: note_root_far)
                }
            }
        }
        if (spilled) {
            // More user data than user SGPRs: the root arguments from user dword 16 on are in memory, and s[0:1]
            // (40 bits: s1[7:0] high) points at the one for dword 16 (proven by own programs: README.md, "Entry ABI").
            // graphics (README.md, 2b): from user dword 32 on, in memory at s[0:1]; a vertex stage's vertex buffer
            // descriptors follow in the same table
            if (g.stage == HwStage::MS) refuse("spilled user data in a mesh stage");
            s0.s[0] = s0.s[1] = {View::Ptr, kSpillTable};
        }
        if (g.offline_gfx && g.stage == HwStage::MS) {
            s0.s[3] = {View::Ptr, kWaveInfo};
            for (int c = 0; c < 3; c++) f.threads[c] = g.threads[c];
        }
        if (g.offline_gfx && g.stage == HwStage::VS) {
            // the driver's entry registers of a vertex pipeline (README.md, 2b)
            if (!spilled) s0.s[0] = s0.s[1] = {View::Ptr, kVertexTable};
            s0.s[2] = {View::Ptr, kBaseVertex};
            s0.s[3] = {View::Ptr, kStartInstance};
            if (!g.fetch_code.empty()) s0.s[4] = s0.s[5] = {View::Ptr, kFetchReturn};
        }
        if (g.stage == HwStage::PS) {
            // the register after the user data: what the interpolation instructions reach the attributes through
            s0.s[user] = {View::Ptr, -1};
            // vector registers, in the order of the enable bits of SPI_PS_INPUT_ADDR (Mesa: ac_shader_args /
            // radv "ps_input_ena"): I,J pairs for each interpolation mode, then single values
            static const ir::StageInKind modes[7] = {ir::StageInKind::Sample, ir::StageInKind::Center, ir::StageInKind::Centroid,
                                                     ir::StageInKind::Plain /* pull model */, ir::StageInKind::LinearSample,
                                                     ir::StageInKind::LinearCenter, ir::StageInKind::LinearCentroid};
            uint32_t r = 0;
            for (int b = 0; b < 16; b++) {
                if (!(g.ps_input_addr >> b & 1)) continue;
                if (b == 3) {
                    r += 3;  // pull-model barycentrics: left unmodelled (a read is refused)
                } else if (b < 7) {
                    bary[r] = modes[b];
                    r += 2;
                } else {
                    // 8..11 position x, y, z, w; 12 front face; the rest (line stipple, ancillary, coverage,
                    // fixed-point position) stay unmodelled: a read of them is refused
                    if (b >= 8 && b <= 11) ps_sysval[r] = (uint32_t)(b - 8);
                    if (b == 12) ps_sysval[r] = 4;
                    if (b == 15) ps_sysval[r] = 5;  // POS_FIXED_PT: x | y << 16, the pixel's integer coordinates
                    r += 1;
                }
            }
            return s0;
        }
        if (g.stage != HwStage::CS) return s0;
        uint32_t next = user;
        for (int c = 0; c < 3; c++)
            if (r2 >> (7 + c) & 1) {
                f.gid_reg[c] = (int)next;
                s0.s[next++] = {View::Data, -1};
            }
        if (r2 >> 10 & 1) s0.s[next] = {View::TgSize, -1};
        for (uint32_t c = 0; c <= (r2 >> 11 & 3) && c < 3; c++) f.tid_reg[c] = (int)c;
        for (int c = 0; c < 3; c++) f.threads[c] = g.threads[c];
        return s0;
    }

    // Duplicate one short forward join. The original and copy each receive
    // exactly one predecessor, including when its edge was a fallthrough.
    // The bytecode is untouched. Relocation only changes the lowering's block
    // labels and instruction identities. s_getpc keeps its original address.
    bool split_scalar_block(uint32_t at) {
        std::map<uint32_t, size_t> boundaries{{0, 0}};
        std::set<uint32_t> targets;
        for (size_t k = 0; k < insts.size(); ++k) {
            const Inst& i = insts[k];
            if (i.is_branch()) targets.insert(i.target);
            if ((i.is_branch() || i.op == Op::s_endpgm) && k + 1 < insts.size())
                boundaries.emplace(insts[k + 1].offset, k + 1);
        }
        for (size_t k = 0; k < insts.size(); ++k)
            if (targets.erase(insts[k].offset)) boundaries.emplace(insts[k].offset, k);
        if (!targets.empty()) return false;

        struct BlockRange {
            size_t begin, end;
            std::vector<uint32_t> predecessors;
        };
        std::map<uint32_t, BlockRange> blocks;
        for (auto it = boundaries.begin(); it != boundaries.end(); ++it) {
            auto next = std::next(it);
            blocks.emplace(it->first, BlockRange{it->second, next == boundaries.end() ? insts.size() : next->second, {}});
        }
        auto fallthrough = [](const Inst& i) { return i.op != Op::s_branch && i.op != Op::s_endpgm; };
        for (auto it = blocks.begin(); it != blocks.end(); ++it) {
            const Inst& tail = insts[it->second.end - 1];
            auto next = std::next(it);
            if (fallthrough(tail) && next != blocks.end()) next->second.predecessors.push_back(it->first);
            if (tail.is_branch() && !(tail.is_cond_branch() && next != blocks.end() && tail.target == next->first))
                blocks.at(tail.target).predecessors.push_back(it->first);
        }
        auto block = blocks.upper_bound(at);
        if (block == blocks.begin()) return false;
        --block;
        // A read may be in the first arm of the guard immediately following
        // the join. Walk back over single-entry blocks to find the join.
        for (unsigned depth = 0; depth < 4 && block->second.predecessors.size() == 1; ++depth) {
            const auto pred = block->second.predecessors.front();
            if (pred >= block->first) return false;
            block = blocks.find(pred);
        }
        const auto& range = block->second;
        if (block->first == 0 || range.predecessors.size() != 2 || range.end - range.begin > 32 ||
            std::max(range.predecessors[0], range.predecessors[1]) >= block->first ||
            std::next(block) == blocks.end()) return false;
        const auto& tail = insts[range.end - 1];
        if (split_branches.count(tail.offset)) return false;
        for (size_t k = range.begin; k < range.end; ++k)
            if (opaque_sgpr_use(insts[k]) || insts[k].op == Op::s_barrier) return false;

        const uint32_t cloned = block->first;
        const uint32_t earlier = std::prev(block)->first;
        const uint32_t redirect = fallthrough(insts[std::prev(block)->second.end - 1]) ? earlier : range.predecessors[0];
        std::map<uint32_t, uint32_t> labels, pc;
        std::set<uint32_t> branches;
        std::vector<std::pair<size_t, bool>> fixups; // relocate to a copy of the split block
        std::vector<Inst> expanded;
        expanded.reserve(insts.size() + range.end - range.begin + 1);
        uint32_t offset = 0, clone_label = 0;
        auto append = [&](uint32_t label, const BlockRange& source, bool copy) {
            for (size_t k = source.begin; k < source.end; ++k) {
                Inst i = insts[k];
                if (i.op == Op::s_getpc_b64) {
                    const auto it = original_pc.find(i.offset);
                    pc.emplace(offset, it == original_pc.end() ? i.offset : it->second);
                }
                if (split_branches.count(i.offset) || (label == cloned && k + 1 == source.end && i.is_cond_branch()))
                    branches.insert(offset);
                i.offset = offset;
                offset += i.words * 4;
                if (i.is_branch()) fixups.emplace_back(expanded.size(), i.target == cloned && label == redirect);
                expanded.push_back(i);
            }
            if (copy && fallthrough(insts[source.end - 1])) {
                Inst jump;
                jump.op = Op::s_branch;
                jump.fmt = gfx10::Fmt::SOPP;
                jump.offset = offset;
                jump.target = insts[source.end].offset;
                offset += 4;
                fixups.emplace_back(expanded.size(), false);
                expanded.push_back(jump);
            }
        };
        for (auto& [label, source] : blocks) {
            if (label == cloned) {
                clone_label = offset;
                append(label, source, true);
            }
            labels.emplace(label, offset);
            append(label, source, false);
        }
        for (const auto& [index, copy] : fixups) {
            Inst& i = expanded[index];
            i.target = copy ? clone_label : labels.at(i.target);
        }
        insts = std::move(expanded);
        original_pc = std::move(pc);
        split_branches = std::move(branches);
        return true;
    }

    void run() {
        bool vs = g.stage == HwStage::VS && g.uses_fetch_shader && !g.vs_in.empty();
        // a vertex program without the fetch routine whose only input is SV_VertexID: the hardware leaves the
        // vertex index in v0 (proven by an own program, README.md section 4)
        vertex_id_row = -1;
        if (g.stage == HwStage::VS && g.offline_gfx) {
            vs = true;
            // v0 / v3 read other than by the fetch index arithmetic: the vertex / instance id as a value. Host:
            // SV_VertexID / SV_InstanceID, which exclude the base vertex / start instance as v0 / v3 do (the fetch adds
            // s2 / s3 itself; README.md, 2b). Found in program order, first access of the register.
            gfx10::Listing pre = gfx10::decode_all(g.code, g.wave32);
            for (int r : {0, 3}) {
                bool read = false;
                for (auto& i : pre.insts) {
                    bool idx_add = i.op == Op::v_add_nc_u32 && ((i.src[0].is_sgpr() && i.src[1].is_vgpr()) || (i.src[1].is_sgpr() && i.src[0].is_vgpr()));
                    bool cvt = r == 3 && i.op == Op::v_cvt_f32_u32;
                    bool reads = false, writes = false;
                    for (int q = 0; q < i.nsrc; q++)
                        if (i.src[q].is_vgpr() && i.src[q].enc - 256u <= (uint32_t)r && (uint32_t)r < i.src[q].enc - 256u + i.src[q].width) reads = true;
                    for (int q = 0; q < i.naddr; q++)
                        if (i.addr[q].enc == 256 + r) reads = true;
                    for (int q = 0; q < i.ndst; q++)
                        if (i.dst[q].is_vgpr() && i.dst[q].enc - 256u <= (uint32_t)r && (uint32_t)r < i.dst[q].enc - 256u + i.dst[q].width) writes = true;
                    if (reads && !idx_add && !cvt && i.fmt != gfx10::Fmt::EXP) read = true;
                    if (reads && i.fmt == gfx10::Fmt::EXP) read = true;
                    if (reads || writes) break;
                }
                if (!read) continue;
                ir::VertexInput v;
                v.semantic = r == 0 ? "SV_VertexID" : "SV_InstanceID", v.comp_type = 1;
                f.vertex_inputs.push_back(v);
                (r == 0 ? vid_input : iid_input) = (int)f.vertex_inputs.size() - 1;
            }
        }
        if (g.stage == HwStage::VS && !g.uses_fetch_shader && c_isg && !g.offline_gfx) {
            bool only_vid = !c_isg->empty();
            for (auto& el : *c_isg) {
                if (el.sysval == 6) vertex_id_row = (int)el.reg;
                else only_vid = false;
            }
            if (only_vid && vertex_id_row >= 0) vs = true;
        }
        bool ps = g.stage == HwStage::PS;
        bool ms = g.stage == HwStage::MS && g.offline_gfx;
        if (g.stage != HwStage::CS && !vs && !ps && !ms)
            refuse(std::string("stage ") + hw_stage_name(g.stage) + " (entry ABI and stage data of this kind of program not written yet)");
        if (g.stage != HwStage::CS && wave) refuse("a graphics stage in the wave model");
        std::string patch_error;
        code = translated_code(g, &patch_error);
        if (!patch_error.empty()) refuse(patch_error);
        f.stage = (uint8_t)g.stage;
        gfx10::Listing l = gfx10::decode_all(code, g.wave32);
        // unknown words are refused where they are reached (lower_inst): constant tables and padding are never run
        insts = std::move(l.insts);
        native_instructions = insts.size();
        for (uint32_t point : split_points)
            if (!split_scalar_block(point)) refuse("no bounded scalar join to duplicate");
        f.wave = wave;
        f.wave_size = W;
        if (g.stage == HwStage::PS) {
            // The quad model: a program that turns on whole quad mode or exchanges values inside pixel quads
            // (derivatives) runs with the pixel quad as its wave (README.md, "Quad model").
            for (auto& i : insts)
                if (i.op == Op::s_wqm_b64 || i.op == Op::s_wqm_b32 || (i.op == Op::ds_swizzle_b32 && (i.imm & 0x8000)) ||
                    (i.has_dpp && !i.has_dpp8 && i.dpp_ctrl < 0x100))
                    f.quad = f.helper_exec = true;
            const uint32_t db = g.db_shader_control;
            // Coverage-to-mask, alpha-to-mask disable, quad controls, POPS and
            // pre-shader depth coverage have no mapping here. Reject reserved bits too.
            if (db & ~0x7777u) refuse("DB_SHADER_CONTROL bit not modelled");
            f.kills = (db >> 6 & 1) != 0;
            if (pixel_depth_enabled()) {
                f.early_depth = (db & (1u << 12)) != 0;
                f.conservative_depth = (db >> 13) & 3;
                const uint32_t order = db >> 4 & 3;
                const bool exports_depth_stencil = (db & 7) != 0;
                const bool exec_on_hier_fail = (db & (1u << 9)) != 0;
                if (f.early_depth && (order != 1 || exports_depth_stencil || exec_on_hier_fail))
                    refuse("DEPTH_BEFORE_SHADER with conflicting Z_ORDER, hierarchy execution or depth/stencil export");
                if (f.conservative_depth == 3 || (f.conservative_depth && !(db & 1)))
                    refuse("invalid CONSERVATIVE_Z_EXPORT mode or disabled depth export");
                if (f.conservative_depth && (g.ps_input_addr & 0xf00) &&
                    g.pos_float_location != 1 && g.pos_float_location != 2)
                    refuse("conservative depth with unproved SV_Position interpolation");
            }
        }
        // blocks: leaders are branch targets and the instructions after branches and ends
        std::map<uint32_t, bool> leader;
        leader[0] = true;
        for (auto& i : insts) {
            if (i.is_branch()) {
                if (ps && i.op != Op::s_branch) common_prefix_end = std::min(common_prefix_end, i.offset);
                if (ps && i.target <= i.offset) common_prefix_end = std::min(common_prefix_end, i.target);
                leader[i.target] = true;
                leader[i.offset + i.words * 4] = true;
            }
            if (i.op == Op::s_endpgm) leader[i.offset + i.words * 4] = true;
        }
        for (auto& [o, b] : leader) leaders.insert(o);
        if (ps && g.offline_gfx && !wave && light_packing_enabled()) {
            for (size_t k = 0; k < insts.size(); ++k) find_light_section(k);
            if (!light_restores.empty()) f.quad = f.helper_exec = true;
        }
        if ((ms || test_min_waterfall) && W == 64 && !wave) for (size_t k=0;k<insts.size();++k) if(insts[k].op==Op::s_or_saveexec_b64) min_waterfall(k);
        find_spill_registers();
        State s0 = entry_state();
        entry[0] = s0;
        // Views flow forward; with loops a block's entry state can change after it was lowered, so everything
        // is lowered again until the entry states stand still (they only ever move towards "conflict").
        for (int pass = 0;; pass++) {
            // The vacuity joins of 10.1 can revive a register that an earlier join made a conflict, so the entry states are
            // not monotone with them: if they have not settled after 12 passes, lower again from the entry without them
            // (translator 20's joins, which only move towards conflict; 10 title pipelines need this)
            if (pass == 12 && !facts_strict) {
                facts_strict = true, pass = 0;
                entry.clear();
                entry[0] = s0;
                continue;
            }
            if (pass > 20) refuse("register views do not settle");
            std::map<uint32_t, State> before = entry;
            f.blocks.clear();
            f.ntemps = f.nbtemps = 0;
            f.statements = 0;
            f.lds_dwords = f.lds_sub_bytes = 0;
            f.uses_lane = false;
            f.runtime_samplers = false;
            f.vcc_table_pointer = false;
            f.pc_scalar_table = false;
            heap_sum_high = heap_sum_load = nullptr;
            descriptor_swap_middle = descriptor_swap_end = nullptr;
            mask_perm_end=SIZE_MAX; mask_perm_steps.clear(); mask_perm_native=false; mask_perm_applied=0; mask_perm_extended=false; extended_permutation_sites=0; orphan_neighbor_sites=mask_perm_orphan_neighbors=0; accum_restores=0;
            interleaved_spills=0; scalar_spill_gaps=logic_spill_gaps=0; exec_spill_gaps=0; read_spill_gaps=0; spill_pending=0; reverse_spill_sites=0;spill_extra_fact_write=-1; dead_vec_sites=0; dead_vec_proven=0;masked_scalar_alu_sites=masked_data_join_sites=0;masked_scalar_inputs.reset(); dead_vec_window_sites=0;dead_vec_byte_sites=dead_vec_mixpair_sites=0;dead_mask_pair_joins=0;
            half.clear();
            cur = nullptr;
            f.wave_sections = f.light_sections = 0;
            bool again = false;
            try {
            for (size_t k = 0; k < insts.size(); k++) {
                in = &insts[k];
                in_index = k;
                if (leader.count(in->offset)) {
                    // (translator 52) vector registers holding a program address do not outlive their block
                    if (in->offset != 0)
                        for (const auto& [v, tag] : vpc)
                            if (vgpr_read_from(in_index, v) && !(vpc_pairs[tag.first].scalar && pc_scalar_dead(in_index,v))) refuse("a vector register holding an s_getpc_b64 address is read after its block");
                    vpc.clear();
                    vpc_pairs.clear();
                    pc_scalar_offsets.clear();
                    pc_scalar_consumers.clear();
                    if (cur && cur->term == ir::TermK::Fall && cur->reachable) join(entry[in->offset], st, false, in->offset);
                    f.blocks.push_back({});
                    cur = &f.blocks.back();
                    cur->offset = in->offset;
                    full_restore = 0;
                    full_values.clear();
                    full_float_results.clear();
                    auto it = entry.find(in->offset);
                    if (it == entry.end() || !it->second.reached) {
                        // not reached (yet): padding after an s_endpgm, or a block only a later pass reaches
                        st = State{};
                        cur->reachable = false;
                        cur->term = ir::TermK::End;
                        while (k + 1 < insts.size() && !leader.count(insts[k + 1].offset)) k++;
                        continue;
                    }
                    st = it->second;
                    static const bool facts_dbg = getenv("XS_FACTS") != nullptr;
                    if (facts_dbg && !wave) fprintf(stderr, "facts at block +%#x: %s\n", in->offset, facts_text(st).c_str());
                    // the fetch indices live inside the entry block (README.md, 2b)
                    vtag.clear();
                    vgpr_alias.clear();
                    if (in->offset == 0 && g.offline_gfx && g.stage == HwStage::VS) {
                        vtag[0] = {VTag::VertexId, 0}, vtag[3] = {VTag::InstanceId, 0};
                        for (int r : {0, 3}) {
                            int k = r == 0 ? vid_input : iid_input;
                            if (k < 0) continue;
                            auto& s0 = L(Opc::StageIn, Val::v((uint32_t)r));
                            s0.imm = (uint32_t)k, s0.aux = (uint8_t)ir::StageInKind::Plain;
                        }
                    }
                    if (in->offset == 0 && g.stage == HwStage::PS) pixel_entry_values();
                    if (in->offset == 0 && g.stage == HwStage::MS) {
                        // v5: the group's number times its lanes (cooked: the code divides it by the lane count to get
                        // SV_GroupID.x; y and z it takes as 0)
                        auto& s5 = L(Opc::StageIn, Val::v(5));
                        s5.guard = Val{};
                        s5.aux = (uint8_t)ir::StageInKind::MeshGroupBase;
                        // the same number in every lane: lane 0's too (5.1b)
                        if (lane0_model()) {
                            L(Opc::Copy, Val::v(kLane0 + 5), Val::v(5)).guard = Val{};
                            reg_set(st.lane0_valid, 5, true);
                        }
                    }
                    if (in->offset == 0 && vertex_id_row >= 0) {
                        auto& s0 = L(Opc::StageIn, Val::v(0));
                        s0.imm = (uint32_t)vertex_id_row, s0.aux = (uint8_t)ir::StageInKind::Plain;
                    }
                }
                if (in->is_branch()) {
                    if (!half.empty()) refuse("branch between the halves of an interpolation");
                    cur->target = in->target;
                    cur->term_offset = in->offset;
                    switch (in->op) {
                        case Op::s_branch: cur->term = ir::TermK::Jump; break;
                        // "no lane left" / "VCC empty" are wave-wide tests. Wave model: exactly that. Lane model:
                        // the lane's own bit (README.md, "Lanes and waves": why that is exact).
                        // quad model: any lane of the quad
                        case Op::s_cbranch_execz: cur->term = ir::TermK::Branch, cur->cond = any_bit(Val::m(reg::exec_lo)), cur->sense = false; break;
                        case Op::s_cbranch_execnz: cur->term = ir::TermK::Branch, cur->cond = any_bit(Val::m(reg::exec_lo)), cur->sense = true; break;
                        case Op::s_cbranch_vccz: cur->term = ir::TermK::Branch, cur->cond = any_bit(vcc_bit()), cur->sense = false; break;
                        case Op::s_cbranch_vccnz: cur->term = ir::TermK::Branch, cur->cond = any_bit(vcc_bit()), cur->sense = true; break;
                        case Op::s_cbranch_scc0: cur->term = ir::TermK::Branch, cur->cond = use_scc(), cur->sense = false; break;
                        case Op::s_cbranch_scc1: cur->term = ir::TermK::Branch, cur->cond = use_scc(), cur->sense = true; break;
                        default: refuse(gfx10::name(in->op));
                    }
                    if (lane0_model()) {
                        const bool exec_test = in->op == Op::s_cbranch_execz || in->op == Op::s_cbranch_execnz;
                        // 5.1b: EXEC a known constant (not empty): the wave's test, decided here (not each lane's bit)
                        if (exec_test && st.exec_known && (st.exec_bits & all_lanes())) {
                            cur->target = in->op == Op::s_cbranch_execnz ? in->target : in->offset + in->words * 4;
                            cur->term = ir::TermK::Jump;
                            cur->cond = Val{};
                            join(entry[cur->target], st, false, cur->target);
                            continue;
                        }
                        // a test of each lane's own bit: the host threads of a wave may part here, so a lane-0 copy
                        // is no longer known to follow lane 0 after it
                        const bool scc_test = in->op == Op::s_cbranch_scc0 || in->op == Op::s_cbranch_scc1;
                        if (in->op != Op::s_branch && (!scc_test || st.scc_lane))
                            for (int i = 0; i < 4; i++) st.lane0_valid[i] = 0;
                    }
                    if (split_branches.count(in->offset)) {
                        const bool exec_branch = in->op == Op::s_cbranch_execz || in->op == Op::s_cbranch_execnz;
                        const bool scc_branch = in->op == Op::s_cbranch_scc0 || in->op == Op::s_cbranch_scc1;
                        int taken = -1;
                        if (exec_branch && name_ok(st, reg::exec_lo) && le(st, reg::exec_lo, kZ))
                            taken = in->op == Op::s_cbranch_execz;
                        if (scc_branch && st.predicate.value >= 0 && st.predicate.comparison == st.scc_comparison)
                            taken = st.predicate.value == (in->op == Op::s_cbranch_scc1);
                        if (taken >= 0) {
                            if (!taken) cur->target = in->offset + in->words * 4;
                            const State& edge = exec_branch ? skip_edge_state(st) : st;
                            cur->term = ir::TermK::Jump;
                            join(entry[cur->target], edge, exec_branch, cur->target);
                            continue;
                        }
                    }
                    // (a skip edge carries "EXEC is empty" as facts, README.md 10.1)
                    {
                        State skip_state;
                        const int implied = in->op == Op::s_cbranch_scc1 ? 1 : in->op == Op::s_cbranch_scc0 ? 0 : -1;
                        if (in->op == Op::s_cbranch_execz) skip_state = skip_edge_state(st);
                        else if (guarded_validity && implied >= 0) {
                            skip_state = st;
                            assume_scc(skip_state, implied);
                        }
                        const State& taken = in->op == Op::s_cbranch_execz || (guarded_validity && implied >= 0) ? skip_state : st;
                        join(entry[in->target], taken, in->op == Op::s_cbranch_execz, in->target, implied);
                    }
                    if (cur->term == ir::TermK::Branch) {
                        const uint32_t next = in->offset + in->words * 4;
                        State skip_state;
                        const int implied = in->op == Op::s_cbranch_scc1 ? 0 : in->op == Op::s_cbranch_scc0 ? 1 : -1;
                        if (in->op == Op::s_cbranch_execnz) skip_state = skip_edge_state(st);
                        else if (guarded_validity && implied >= 0) {
                            skip_state = st;
                            assume_scc(skip_state, implied);
                        }
                        const State& fall = in->op == Op::s_cbranch_execnz || (guarded_validity && implied >= 0) ? skip_state : st;
                        join(entry[next], fall, in->op == Op::s_cbranch_execnz, next, implied);
                    }
                    continue;
                }
                // a marker in front of the instruction's statements; it is a lane statement when all of them are,
                // so that it never splits a run of lane statements
                size_t mark = cur->stmts.size();
                cur->stmts.push_back({});
                cur->stmts[mark].op = Opc::Note;
                cur->stmts[mark].code_offset = in->offset;
                lane0_pre();
                lower_checked_move();
                if (!mask_perm_native) {
                    lane0_post();
                if (st.wave_exec_zero && writes_exec(*in)) st.wave_exec_zero = false;
                if (correlated_validity) update_scalar_predicate();
                if (st.scc_unread && strchr(gfx10::info(in->op).defs, 'c')) st.scc_unread = false;
                for (int d = 0; d < in->ndst; d++)  // every write ends the mark (also one that edits a view in place)
                    for (uint32_t p = 0; p < in->dst[d].width; p++)
                        if (in->dst[d].enc + p <= 105) st.s[in->dst[d].enc + p].dc = false;
                } else if (lane0_model()) {
                    // A folded native scalar mask copy is not an instruction
                    // establishing known constant lane masks in the 161 model.
                    st.mask_consts.clear();
                    st.scc_lane = false;
                }
                bool all_lane = cur->stmts.size() > mark + 1;
                for (size_t q = mark + 1; q < cur->stmts.size(); q++) all_lane = all_lane && cur->stmts[q].lane;
                cur->stmts[mark].lane = all_lane;
                if (in->op == Op::s_endpgm) cur->term = ir::TermK::End;
            }
            if(extra_read_spill_gap&&spill_pending)refuse("unconsumed interleaved scalar restore");
            } catch (const Again&) {
                // the entry states of this pass hold views of the old reading: start again from the entry
                again = true;
                entry.clear();
                entry[0] = s0;
            }
            if (before == entry && !again) break;
            row_kind.clear();
            // Resources are found again by their key (root parameter, index), so the indices the views hold
            // stay valid across passes; what a pass learned about them (kind, sizes) only grows.
        }
    }
};

}  // namespace

std::vector<uint8_t> translated_code(const Program& g, std::string* error) {
    std::vector<uint8_t> code(g.code.begin(), g.code.end());
    if (g.stage != HwStage::PS) return code;
    for (auto& p : g.patches) {
        if (p.offset_dwords < 0) continue;
        size_t at = (size_t)p.offset_dwords * 4, n = (size_t)g.patch_dwords * 4;
        if (g.patch_dwords > 10 || at + n > code.size()) {
            if (error) *error = "export patch outside the code";
            return code;
        }
        memcpy(code.data() + at, p.full, n);
    }
    return code;
}

bool lower_program(const Program& g, bool wave, ir::Function& f, size_t& instructions, std::string& error, bool& needs_wave,
                   const std::vector<SigElement>* isg, const std::vector<SigElement>* osg, bool runtime_samplers,
                   bool* retry_verdict, bool explicit_lane_cs) {
    needs_wave = false;
    if (retry_verdict) *retry_verdict = false;
    auto scalar_refusal = [](const std::string& reason) {
        return reason.find("undefined on some paths") != std::string::npos ||
               reason.find("different things on different paths") != std::string::npos ||
               starts(reason.c_str(), "SCC read after an instruction");
    };
    // (translator 109) the first cross-lane refusal a retry of the lane model reached past its scalar refusal (not itself
    // a path refusal): the verdict only when every remaining attempt has failed too (retry_order), so that a program
    // a later attempt translates in the lane model stays there (AUDIT M1)
    RetryOrder order(wave);
    std::vector<uint32_t> split_points;
    bool first_path_refusal = false, permutation_refusal = false, spill_shape = false, deadvec_refusal = false, late_spill_shape=false, pairxor_refusal=false, window_refusal=false, ps_spill_refusal=false, ps_extra_read_spill_shape=false, ps_reverse_read_spill_shape=false, ps_guard_loop_shape=false,ms_masked_fma_shape=false,ps_logic_spill_shape=false;
    for (unsigned attempt = 0; attempt < 11; ++attempt) {
        const bool isolated = attempt == 5;
        const bool exclusion = attempt == 6;
        const bool permutation = attempt == 7;
        const bool accumulate = attempt == 8;
        const bool spillgap = attempt == 9 && (g.stage==HwStage::CS || g.stage==HwStage::MS);
        const bool deadvec = attempt >= 9 && g.stage==HwStage::PS;
        const bool window_retry=attempt==10&&deadvec;
        if (attempt>=9 && (!spillgap && !deadvec)) break;
        if (window_retry&&!window_refusal)break;
        if (deadvec && (wave || !deadvec_refusal)) break;
        if (accumulate && (wave || !first_path_refusal || (g.stage!=HwStage::MS && g.stage!=HwStage::CS))) {
            if (deadvec_refusal && !wave && g.stage==HwStage::PS) continue;
            break;
        }
        if (spillgap && (wave || !first_path_refusal || !spill_shape)) break;
        if (permutation && (wave || !permutation_refusal || (g.stage!=HwStage::CS && g.stage!=HwStage::MS))) continue;
        if ((isolated || exclusion) && (!first_path_refusal || wave)) {
            if (!permutation_refusal || wave) break;
            continue;
        }
        if (isolated && g.stage != HwStage::PS) continue;
        if (isolated || exclusion || permutation || accumulate || spillgap || deadvec) split_points.clear();
        Lower l(g, wave);
        l.guarded_validity = attempt != 0;
        l.correlated_validity = attempt >= 2;
        l.isolated_validity = isolated || deadvec;
        l.dead_vec_copy = deadvec;
        l.dead_vec_windows = window_retry;
        l.copied_exclusion = exclusion || permutation || accumulate || spillgap;
        l.interleaved_spill = spillgap;
        l.accum_restore=accumulate;
        l.mask_permutation = permutation;
        l.split_points = split_points;
        l.allow_runtime_samplers = runtime_samplers;
        l.c_isg = isg;
        l.c_osg = osg;
        try {
            l.run();
            l.apply_weak_store_types();
            if (g.stage != HwStage::CS) l.check_entry_reads();
            l.check_desc_words();
            l.check_atomic_views();
            l.check_exact_uint_textures();
        } catch (const Refuse& r) {
            if (attempt != 0 && getenv("XS_FACTS")) fprintf(stderr, "guarded validity attempt %u: %s\n", attempt, r.what.c_str());
            ps_spill_refusal |= r.what.find("used as a lane mask")!=std::string::npos;
            if(!wave&&!g.wave32&&g.stage==HwStage::MS&&r.what.find("undefined on some paths")!=std::string::npos&&
                (r.what.find("v_fma_f32")!=std::string::npos||r.what.find("v_fmac_f32")!=std::string::npos))ms_masked_fma_shape=true;
            if(ps_spill_refusal||scalar_refusal(r.what)||r.what.find("undefined on some paths")!=std::string::npos||
                r.what.find("holds a lane mask")!=std::string::npos)ps_logic_spill_shape|=l.has_logic_spill_gap_shape();
            if(!g.wave32&&scalar_refusal(r.what))ps_guard_loop_shape|=l.has_guard_loop_shape();
            if (r.what.find("holds a lane mask and is read as a number") != std::string::npos) permutation_refusal = true;
            if(l.in&&l.in->op==Op::s_xor_b64&&(scalar_refusal(r.what)||r.what.find("used as a lane mask")!=std::string::npos||
                r.what.find("holds a lane mask")!=std::string::npos||r.what.find("read as data")!=std::string::npos))pairxor_refusal=true;
            const bool vector_path=l.in && (l.in->op==Op::v_lshrrev_b64||l.in->op==Op::v_mov_b32) &&
                (r.what.find("read as data but it holds a descriptor word")!=std::string::npos||
                 r.what.find("read as data but it holds different things on different paths")!=std::string::npos||
                 r.what.find("undefined on some paths is read where that matters")!=std::string::npos||
                 r.what.find("read as data but it holds nothing known")!=std::string::npos);
            if(vector_path)deadvec_refusal=true;
            if(deadvec&&attempt==9&&vector_path){window_refusal=true;continue;}
            if (deadvec || spillgap) break;
            if (accumulate || permutation || exclusion || isolated) continue;
            if (attempt == 0) {
                first_path_refusal = scalar_refusal(r.what);
                late_spill_shape = (first_path_refusal||r.what.find("used as a lane mask")!=std::string::npos) &&
                    (g.stage==HwStage::MS||g.stage==HwStage::CS) && l.has_spill_gap_shape();
                spill_shape = first_path_refusal && late_spill_shape;
            }
            const RetryOrder::Step step = order.refused(attempt, r.what, r.needs_wave, scalar_refusal(r.what), l.in != nullptr);
            if (step == RetryOrder::Step::Split) split_points.push_back(l.in->offset);
            if (step == RetryOrder::Step::Fail) {
                if (!first_path_refusal || wave) {
                    if (permutation_refusal && !wave) {attempt=6;continue;}
                    if(deadvec_refusal&&!wave&&g.stage==HwStage::PS){attempt=8;continue;}
                    break;
                }
                attempt = 4;
            }
            continue;
        }
        if (permutation && !l.mask_perm_applied) continue; // no new primitive: preserve the previous verdict
        if (accumulate && !l.accum_restores) continue;
        if (spillgap && !l.interleaved_spills) break;
        if (spillgap && getenv("XS_FACTS")) fprintf(stderr,"interleaved mask spills accepted: %u\n",l.interleaved_spills);
        if(deadvec&&!l.dead_vec_sites)break;
        if(window_retry&&!l.dead_vec_window_sites)break;
        if (permutation && getenv("XS_FACTS")) fprintf(stderr,"mask permutation accepted: %u exact local copies\n",l.mask_perm_applied);
        if (isolated && getenv("XS_FACTS"))
            fprintf(stderr, "isolated validity accepted: %u candidate walks, %u pruned paths\n", l.isolated_queries, l.isolated_pruned);
        if (l.quad_taint_overwrites && getenv("XS_FACTS"))
            fprintf(stderr, "native guard proof: %u DPP compare overwrites\n", l.quad_taint_overwrites);
        if (attempt >= 2 && getenv("XS_FACTS"))
            fprintf(stderr, "guarded validity accepted with %zu duplicated joins\n", split_points.size());
        instructions = l.native_instructions;
        f = std::move(l.f);
        // (translator 109) the wave model translated it only through the guarded / correlated scalar proof (new in 109:
        // before, the wave model's first refusal was final): translate.cpp keeps it out of the software wave model
        if (wave && attempt != 0) f.wave_by_path_proof = true;
        error.clear();
        needs_wave = false;
        return true;
    }
    // Only a failed W64 lane compute/mesh program reaches this retry.
    // It combines the existing independent spill and permutation
    // primitives, plus an exact scalar-MOV gap and whole-pair mapping.
    // Never change an earlier successful lowering or admit a program
    // only because it received another correlated-validity attempt.
    // Keep the existing automatic CS paired/hybrid/wave choice until
    // a title-size pair/lane comparison is measured. An explicitly
    // forced lane CS (the GPU fixtures) exercises the same proof.
    if(!wave&&!g.wave32&&(g.stage==HwStage::MS||(g.stage==HwStage::CS&&explicit_lane_cs))&&
        (permutation_refusal||pairxor_refusal||late_spill_shape)) {
        Lower l(g,false);
        l.guarded_validity=true;l.correlated_validity=true;l.copied_exclusion=true;
        l.interleaved_spill=true;l.mask_permutation=true;l.extended_spill_gap=true;l.extended_permutation=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try {
            l.run();l.apply_weak_store_types();
            if(g.stage!=HwStage::CS)l.check_entry_reads();
            l.check_desc_words();l.check_atomic_views();l.check_exact_uint_textures();
            if(l.scalar_spill_gaps||l.extended_permutation_sites||(l.mask_perm_applied&&l.interleaved_spills)){
                if(getenv("XS_FACTS"))fprintf(stderr,"extended native copies accepted: %u scalar spill gaps, %u extended permutations, %u spills, %u permutations\n",
                    l.scalar_spill_gaps,l.extended_permutation_sites,l.interleaved_spills,l.mask_perm_applied);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        } catch(const Refuse& r){if(getenv("XS_FACTS"))fprintf(stderr,"extended native copy retry: %s\n",r.what.c_str());}
    }
    if(!wave&&!g.wave32&&g.stage==HwStage::MS&&(permutation_refusal||pairxor_refusal||late_spill_shape)){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;l.copied_exclusion=true;
        l.interleaved_spill=true;l.mask_permutation=true;l.extended_spill_gap=true;l.extended_permutation=true;
        l.independent_orphan_neighbor=true;l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.orphan_neighbor_sites){
                if(getenv("XS_FACTS"))fprintf(stderr,"mesh dead mask halves beside live numbers: %u\n",l.orphan_neighbor_sites);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"mesh independent orphan retry: %s\n",r.what.c_str());}
    }
    // Only retry a refused W64 pixel path; preserve every earlier
    // successful stage and require a proven pair join.
    if(!wave&&!g.wave32&&g.stage==HwStage::PS&&first_path_refusal){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;l.isolated_validity=true;l.dead_mask_pair_join=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();l.check_atomic_views();l.check_exact_uint_textures();
            if(l.dead_mask_pair_joins){
                if(getenv("XS_FACTS"))fprintf(stderr,"dead native mask-pair joins: %u\n",l.dead_mask_pair_joins);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"dead native mask-pair retry: %s\n",r.what.c_str());}
    }
    // A W64 pixel program can also schedule independent VALU work between
    // the two dwords of a scalar spill. The existing full-pair proof
    // does not depend on the native lane number or shader stage.
    // Retry only refused pixel programs and keep the earlier verdict
    // unless this pass actually recognized an interleaved spill.
    if(!wave&&!g.wave32&&g.stage==HwStage::PS&&(first_path_refusal||ps_spill_refusal)){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;
        l.interleaved_spill=true;l.extended_spill_gap=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.interleaved_spills){
                if(getenv("XS_FACTS"))fprintf(stderr,"pixel interleaved mask spills: %u\n",l.interleaved_spills);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){ps_extra_read_spill_shape=l.has_extra_read_spill_gap_shape();ps_reverse_read_spill_shape=l.has_extra_read_spill_gap_shape(true);if(getenv("XS_FACTS"))fprintf(stderr,"pixel interleaved mask spill retry: %s\n",r.what.c_str());}
    }
    // Preserve every previously accepted pixel spill form. Only a
    // complete lowering that actually crosses an independent EXEC restore
    // or another scalar read can use this last retry.
    if(ps_extra_read_spill_shape){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;
        l.interleaved_spill=true;l.extended_spill_gap=true;l.extra_read_spill_gap=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.exec_spill_gaps||l.read_spill_gaps){
                if(getenv("XS_FACTS"))fprintf(stderr,"pixel mask restores across EXEC/readlane: %u/%u\n",l.exec_spill_gaps,l.read_spill_gaps);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"pixel EXEC spill retry: %s\n",r.what.c_str());}
    }
    if(ps_reverse_read_spill_shape){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;
        l.interleaved_spill=true;l.extended_spill_gap=true;l.extra_read_spill_gap=true;l.reverse_read_spill=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.reverse_spill_sites){
                if(getenv("XS_FACTS"))fprintf(stderr,"pixel high-first mask restores: %u\n",l.reverse_spill_sites);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"pixel high-first restore retry: %s\n",r.what.c_str());}
    }
    if(ps_guard_loop_shape){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;l.isolated_validity=true;l.dead_mask_pair_join=true;
        l.guard_loop_validity=true;l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.guard_loop_proofs){
                if(getenv("XS_FACTS"))fprintf(stderr,"pixel isolated loop proofs: %u\n",l.guard_loop_proofs);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"pixel isolated loop retry: %s\n",r.what.c_str());}
    }
    // Native W64 pixel SALU is subject to the same all-observer
    // permutation proof as compute/mesh. This is a final retry of a
    // previously refused PS only, including the exact spill scheduling
    // already needed in this stage.
    if(!wave&&!g.wave32&&g.stage==HwStage::PS&&(permutation_refusal||pairxor_refusal)){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;l.copied_exclusion=true;
        l.interleaved_spill=true;l.extended_spill_gap=true;l.extra_read_spill_gap=true;l.reverse_read_spill=true;
        l.mask_permutation=true;l.extended_permutation=true;l.pixel_mask_permutation=true;l.independent_orphan_neighbor=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.mask_perm_applied){
                if(getenv("XS_FACTS"))fprintf(stderr,"pixel exact native mask permutations: %u, orphan neighbors: %u\n",l.mask_perm_applied,l.orphan_neighbor_sites);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"pixel mask permutation retry: %s\n",r.what.c_str());}
    }
    if(ms_masked_fma_shape){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;l.copied_exclusion=true;
        l.interleaved_spill=true;l.extended_spill_gap=true;l.mask_permutation=true;l.extended_permutation=true;
        l.independent_orphan_neighbor=true;l.masked_scalar_alu=true;l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.masked_scalar_alu_sites){
                if(getenv("XS_FACTS"))fprintf(stderr,"exact masked scalar FMA sites: %u, numeric vacuity joins: %u\n",l.masked_scalar_alu_sites,l.masked_data_join_sites);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"masked mesh scalar FMA retry: %s\n",r.what.c_str());}
    }
    if(ps_logic_spill_shape){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;l.copied_exclusion=true;
        l.interleaved_spill=true;l.extended_spill_gap=true;l.extra_read_spill_gap=true;l.reverse_read_spill=true;l.spill_logic_gap=true;
        l.mask_permutation=true;l.extended_permutation=true;l.pixel_mask_permutation=true;l.independent_orphan_neighbor=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.logic_spill_gaps){
                if(getenv("XS_FACTS"))fprintf(stderr,"pixel independent scalar-OR spill gaps: %u\n",l.logic_spill_gaps);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"pixel scalar-OR spill gap retry: %s\n",r.what.c_str());}
    }
    if(!wave&&!g.wave32&&g.stage==HwStage::PS&&deadvec_refusal){
        Lower l(g,false);l.guarded_validity=true;l.correlated_validity=true;l.isolated_validity=true;
        l.dead_vec_copy=true;l.dead_vec_windows=true;l.dead_vec_byte_overwrite=true;l.dead_vec_mixpair=true;
        l.allow_runtime_samplers=runtime_samplers;l.c_isg=isg;l.c_osg=osg;
        try{
            l.run();l.apply_weak_store_types();l.check_entry_reads();l.check_desc_words();
            l.check_atomic_views();l.check_exact_uint_textures();
            if(l.dead_vec_byte_sites||l.dead_vec_mixpair_sites){
                if(getenv("XS_FACTS"))fprintf(stderr,"pixel full-byte conversion overwrite windows: %u, mixed half pairs: %u\n",l.dead_vec_byte_sites,l.dead_vec_mixpair_sites);
                instructions=l.native_instructions;f=std::move(l.f);error.clear();needs_wave=false;return true;
            }
        }catch(const Refuse&r){if(getenv("XS_FACTS"))fprintf(stderr,"pixel byte-overwrite retry: %s\n",r.what.c_str());}
    }
    order.verdict(error, needs_wave);
    if (retry_verdict) *retry_verdict = order.retry_verdict();
    return false;
}

// The native input of this fixture contains no stores; the test exposes its
// final lane-local result by adding an independent output to the proved IR.
// Automatic CS lowering never calls this entry point.
bool lower_min_waterfall_fixture(const Program& g, ir::Function& f, std::string& error) {
    if (g.stage != HwStage::CS) return false;
    Lower l(g, false);
    l.test_min_waterfall = true;
    try {
        l.run();
        l.check_desc_words();
        f = std::move(l.f);
        error.clear();
        return true;
    } catch (const Refuse& r) {
        error = r.what;
        return false;
    }
}
}  // namespace xs
