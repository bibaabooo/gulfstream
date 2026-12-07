// xshader: decoder and disassembler for the console GPU's instruction set ("GFX10": AMD RDNA 2 class).
//
// The instruction set is public: Mesa's ACO compiler lists every opcode with its encoding format and number
// (src/amd/compiler/aco_opcodes.py, MIT; our table gfx10_opcodes.inc is generated from it) and writes the bit
// layouts in aco_assembler.cpp; LLVM's AMDGPU backend (SIInstrFormats.td, AMDGPUAsmGFX10.rst) documents the
// same layouts and the operand numbering. The bit positions below are from those two sources and were then
// checked against the console compiler's own listing of 201 programs (see README.md, "Proof").
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace xs::gfx10 {

enum class Fmt : uint8_t {
    SOP1, SOP2, SOPK, SOPP, SOPC, SMEM, LDSDIR, DS, MUBUF, MTBUF, MIMG, EXP, FLAT, GLOBAL, SCRATCH, VINTRP,
    VOP1, VOP2, VOPC, VOP3, VOP3P, Unknown
};

enum class Op : uint16_t {
#define X(fmt, code, name, defs, uses) name,
#include "gfx10_opcodes.inc"
#undef X
    v_nop_xbox_data,  // console only: a v_nop in three-operand form whose operand fields carry 64 bits of data
    data_word,        // a word of a constant table placed in the code (between s_endpgm markers): not executed
    unknown,
    count
};

struct OpInfo {
    const char* name;
    Fmt fmt;
    uint16_t code;
    const char* defs;  // kinds of results, see gfx10_opcodes.inc
    const char* uses;  // kinds of operands
};
const OpInfo& info(Op);
inline const char* name(Op op) { return info(op).name; }

// Operand numbering of the 9-bit source field (LLVM AMDGPUAsmGFX10: "Operands"); 8-bit and 7-bit fields
// are the low part of the same numbering, VGPR fields of 8 bits are stored here with +256.
namespace reg {
constexpr uint16_t vcc_lo = 106, vcc_hi = 107, ttmp0 = 108, m0 = 124, null = 125, exec_lo = 126, exec_hi = 127;
constexpr uint16_t zero = 128, int_first = 129, int_last = 192, neg_first = 193, neg_last = 208;
constexpr uint16_t f_0_5 = 240, f_m0_5 = 241, f_1 = 242, f_m1 = 243, f_2 = 244, f_m2 = 245, f_4 = 246, f_m4 = 247;
constexpr uint16_t inv_2pi = 248, sdwa = 249, dpp = 250, vccz = 251, execz = 252, scc = 253, literal = 255;
constexpr uint16_t vgpr0 = 256;
constexpr uint16_t none = 0xffff;
}  // namespace reg

struct Operand {
    uint16_t enc = reg::none;  // number in the source-operand numbering
    uint8_t width = 1;         // consecutive registers (dwords) the operand names
    bool neg = false, abs = false;
    uint32_t lit = 0;          // value when enc == literal

    bool is_sgpr() const { return enc <= 105; }
    bool is_vgpr() const { return enc >= reg::vgpr0 && enc != reg::none; }
    bool is_const() const { return (enc >= reg::zero && enc <= reg::inv_2pi) || enc == reg::literal; }
    // The 32-bit pattern of a constant operand (inline integers and floats, or the literal).
    uint32_t const_bits() const;
};

struct Inst {
    Op op = Op::unknown;
    Fmt fmt = Fmt::Unknown;  // the format of the opcode (a VOP2 opcode stays VOP2 when encoded three-operand)
    bool vop3 = false;       // encoded in the three-operand form
    uint32_t offset = 0;     // byte offset in the program
    uint8_t words = 1;
    uint32_t raw[5] = {};
    uint8_t ndst = 0, nsrc = 0;
    Operand dst[2];          // explicit results (implicit SCC/EXEC/VCC are known from info().defs)
    Operand src[4];          // explicit operands
    int32_t imm = 0;         // SOPK/SOPP immediate; SMEM/MUBUF offset; DS offset0|offset1<<8
    uint32_t target = 0;     // branch target (byte offset) for SOPP branches
    // three-operand modifiers
    bool clamp = false;
    uint8_t omod = 0, opsel = 0;
    // memory instructions
    bool idxen = false, offen = false, glc = false, slc = false, dlc = false, tfe = false, lds = false;
    bool unorm = false, a16 = false, d16 = false, r128 = false, lwe = false, gds = false;
    uint8_t dmask = 0, dim = 0, nsa = 0;
    Operand rsrc, samp, soffset;  // resource / sampler descriptor registers, scalar offset
    Operand addr[13];             // MIMG address registers when given one by one (NSA form: up to 13)
    uint8_t naddr = 0;
    // EXP
    uint8_t exp_target = 0, exp_en = 0;
    bool exp_done = false, exp_compr = false, exp_vm = false;
    // Sub-dword addressing (SDWA) and data-parallel primitives (DPP): VOP1/VOP2/VOPC forms whose first
    // operand field says 249/250 and whose real first operand and controls are in an extra word
    // (LLVM SIInstrFormats: VOP_SDWA10, VOP_DPP16). DPP reads the first operand from ANOTHER LANE.
    bool has_sdwa = false, has_dpp = false, has_dpp8 = false;
    uint8_t sdwa_dst_sel = 6, sdwa_dst_unused = 0, sdwa_src_sel[2] = {6, 6};  // 0-3 byte n, 4-5 word n, 6 dword
    bool sdwa_sext[2] = {false, false};
    uint16_t dpp_ctrl = 0;
    bool dpp_bound_ctrl = false, dpp_fi = false;
    uint8_t dpp_row_mask = 0xf, dpp_bank_mask = 0xf;

    bool is_branch() const;       // any SOPP branch
    bool is_cond_branch() const;
};

// Decodes one instruction at word index `at` (never fails: what it does not know is Op::unknown, one word).
Inst decode(std::span<const uint32_t> code, size_t at, bool wave32 = false);

struct Listing {
    std::vector<Inst> insts;
    size_t unknown = 0;   // instructions whose opcode is not in the table
    size_t partial = 0;   // known opcode, but a form (SDWA/DPP) whose extra word is not interpreted
    size_t padding = 0;   // trailing s_code_end words
    size_t data_words = 0;  // words of constant tables inside the code (Op::data_word)
};

// What the suffixes of an image_sample / image_gather4 opcode ask for.
struct SampleSuffix {
    bool compare = false, bias = false, lod = false, lz = false, clamp = false, deriv = false, coarse = false, offset = false, g16 = false;
};
SampleSuffix sample_suffix(const char* opcode_name);
// Name of a GFX10 unified buffer format (MTBUF format field), nullptr if out of range.
const char* buffer_format_name(uint32_t format);
// Decodes a whole program (stops interpreting at the trailing s_code_end padding, which it counts).
Listing decode_all(std::span<const uint8_t> code_bytes, bool wave32 = false);

// Text of one instruction, in the syntax of the console compiler's own listing.
std::string to_string(const Inst&, bool wave32 = false);
std::string operand_to_string(const Operand&);

}  // namespace xs::gfx10
