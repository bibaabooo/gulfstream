// xshader: GFX10 decoder and disassembler. Bit layouts: Mesa aco_assembler.cpp (emit_*_instruction) and LLVM
// SIInstrFormats.td / AMDGPUAsmGFX10.rst; each decode_* below names the layout it reads.
#include "gfx10.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace xs::gfx10 {

namespace {

const OpInfo kInfo[] = {
#define X(fmt, code, name, defs, uses) {#name, Fmt::fmt, code, defs, uses},
#include "gfx10_opcodes.inc"
#undef X
    {"v_nop_xbox_data", Fmt::VOP3, 0x180, "", ""},
    {"(data)", Fmt::Unknown, 0, "", ""},
    {"(unknown)", Fmt::Unknown, 0, "", ""},
};

// opcode number -> Op, per format
struct Tables {
    uint16_t map[(int)Fmt::Unknown][1024];
    Tables() {
        for (auto& f : map)
            for (auto& e : f) e = (uint16_t)Op::unknown;
        for (int i = 0; i < (int)Op::v_nop_xbox_data; i++) {
            auto& e = map[(int)kInfo[i].fmt][kInfo[i].code & 1023];
            if (e == (uint16_t)Op::unknown) e = (uint16_t)i;
        }
    }
    Op find(Fmt f, uint32_t code) const { return code < 1024 ? (Op)map[(int)f][code] : Op::unknown; }
};
const Tables& tables() {
    static const Tables t;
    return t;
}

bool starts(const char* s, const char* p) { return !strncmp(s, p, strlen(p)); }
bool has(const char* s, const char* p) { return strstr(s, p) != nullptr; }

// Number of register dwords an operand kind names. A lane mask is as wide as the wave.
uint8_t kind_width(char k, bool wave32) {
    switch (k) {
        case 'q': case 'd': return 2;
        case 'M': return wave32 ? 1 : 2;
        default: return 1;
    }
}
}  // namespace

SampleSuffix sample_suffix(const char* n) {
    SampleSuffix x;
    const char* p = strchr(n + 6, '_');  // n: "image_sample..." or "image_gather4..."
    while (p && *p) {
        const char* q = strchr(p + 1, '_');
        std::string tok(p + 1, q ? (size_t)(q - p - 1) : strlen(p + 1));
        if (tok == "c") x.compare = true;
        else if (tok == "b") x.bias = true;
        else if (tok == "l") x.lod = true;
        else if (tok == "lz") x.lz = true;
        else if (tok == "cl") x.clamp = true;
        else if (tok == "d") x.deriv = true;
        else if (tok == "cd") x.deriv = x.coarse = true;
        else if (tok == "o") x.offset = true;
        else if (tok == "g16") x.g16 = true;
        p = q;
    }
    return x;
}

// GFX10 unified buffer formats (LLVM SIDefines.h, UfmtGFX10), as the console compiler's listing names them.
const char* buffer_format_name(uint32_t f) {
    static const char* n[78] = {
        "BUF_FMT_INVALID", "BUF_FMT_8_UNORM", "BUF_FMT_8_SNORM", "BUF_FMT_8_USCALED", "BUF_FMT_8_SSCALED", "BUF_FMT_8_UINT",
        "BUF_FMT_8_SINT", "BUF_FMT_16_UNORM", "BUF_FMT_16_SNORM", "BUF_FMT_16_USCALED", "BUF_FMT_16_SSCALED", "BUF_FMT_16_UINT",
        "BUF_FMT_16_SINT", "BUF_FMT_16_FLOAT", "BUF_FMT_8_8_UNORM", "BUF_FMT_8_8_SNORM", "BUF_FMT_8_8_USCALED", "BUF_FMT_8_8_SSCALED",
        "BUF_FMT_8_8_UINT", "BUF_FMT_8_8_SINT", "BUF_FMT_32_UINT", "BUF_FMT_32_SINT", "BUF_FMT_32_FLOAT", "BUF_FMT_16_16_UNORM",
        "BUF_FMT_16_16_SNORM", "BUF_FMT_16_16_USCALED", "BUF_FMT_16_16_SSCALED", "BUF_FMT_16_16_UINT", "BUF_FMT_16_16_SINT",
        "BUF_FMT_16_16_FLOAT", "BUF_FMT_10_11_11_UNORM", "BUF_FMT_10_11_11_SNORM", "BUF_FMT_10_11_11_USCALED",
        "BUF_FMT_10_11_11_SSCALED", "BUF_FMT_10_11_11_UINT", "BUF_FMT_10_11_11_SINT", "BUF_FMT_10_11_11_FLOAT",
        "BUF_FMT_11_11_10_UNORM", "BUF_FMT_11_11_10_SNORM", "BUF_FMT_11_11_10_USCALED", "BUF_FMT_11_11_10_SSCALED",
        "BUF_FMT_11_11_10_UINT", "BUF_FMT_11_11_10_SINT", "BUF_FMT_11_11_10_FLOAT", "BUF_FMT_10_10_10_2_UNORM",
        "BUF_FMT_10_10_10_2_SNORM", "BUF_FMT_10_10_10_2_USCALED", "BUF_FMT_10_10_10_2_SSCALED", "BUF_FMT_10_10_10_2_UINT",
        "BUF_FMT_10_10_10_2_SINT", "BUF_FMT_2_10_10_10_UNORM", "BUF_FMT_2_10_10_10_SNORM", "BUF_FMT_2_10_10_10_USCALED",
        "BUF_FMT_2_10_10_10_SSCALED", "BUF_FMT_2_10_10_10_UINT", "BUF_FMT_2_10_10_10_SINT", "BUF_FMT_8_8_8_8_UNORM",
        "BUF_FMT_8_8_8_8_SNORM", "BUF_FMT_8_8_8_8_USCALED", "BUF_FMT_8_8_8_8_SSCALED", "BUF_FMT_8_8_8_8_UINT",
        "BUF_FMT_8_8_8_8_SINT", "BUF_FMT_32_32_UINT", "BUF_FMT_32_32_SINT", "BUF_FMT_32_32_FLOAT", "BUF_FMT_16_16_16_16_UNORM",
        "BUF_FMT_16_16_16_16_SNORM", "BUF_FMT_16_16_16_16_USCALED", "BUF_FMT_16_16_16_16_SSCALED", "BUF_FMT_16_16_16_16_UINT",
        "BUF_FMT_16_16_16_16_SINT", "BUF_FMT_16_16_16_16_FLOAT", "BUF_FMT_32_32_32_UINT", "BUF_FMT_32_32_32_SINT",
        "BUF_FMT_32_32_32_FLOAT", "BUF_FMT_32_32_32_32_UINT", "BUF_FMT_32_32_32_32_SINT", "BUF_FMT_32_32_32_32_FLOAT"};
    return f < 78 ? n[f] : nullptr;
}

namespace {

bool kind_fixed(char k) { return k == 'c' || k == 'e' || k == 'E' || k == 'X' || k == 'm' || k == 'i'; }

Operand sreg(uint32_t enc, uint8_t width = 1) {
    Operand o;
    o.enc = (uint16_t)enc;
    o.width = width;
    return o;
}
Operand vreg(uint32_t n, uint8_t width = 1) { return sreg(256 + n, width); }

uint8_t suffix_dwords(const char* n) {
    if (has(n, "x16")) return 16;
    if (has(n, "x8")) return 8;
    if (has(n, "x4") || has(n, "xyzw")) return 4;
    if (has(n, "x3") || has(n, "_xyz")) return 3;
    if (has(n, "x2") || has(n, "_xy")) return 2;
    if (has(n, "b64")) return 2;
    return 1;
}

// Explicit operand lists from the table's kind strings: results and operands that are not fixed registers.
void fill_from_kinds(Inst& in, const uint16_t* dst_enc, int ndst_fields, const uint16_t* src_enc, int nsrc_fields,
                     bool wave32) {
    const OpInfo& oi = info(in.op);
    int d = 0;
    for (const char* k = oi.defs; *k && d < ndst_fields && in.ndst < 2; k++) {
        if (kind_fixed(*k)) continue;
        in.dst[in.ndst++] = sreg(dst_enc[d++], kind_width(*k, wave32));
    }
    int s = 0;
    for (const char* k = oi.uses; *k && s < nsrc_fields && in.nsrc < 4; k++) {
        if (kind_fixed(*k)) continue;
        in.src[in.nsrc++] = sreg(src_enc[s++], kind_width(*k, wave32));
    }
}

}  // namespace

const OpInfo& info(Op op) { return kInfo[(int)op < (int)Op::count ? (int)op : (int)Op::unknown]; }

uint32_t Operand::const_bits() const {
    if (enc == reg::literal) return lit;
    if (enc >= reg::zero && enc <= reg::int_last) return enc - reg::zero;
    if (enc >= reg::neg_first && enc <= reg::neg_last) return (uint32_t)-(int32_t)(enc - reg::neg_first + 1);
    static const uint32_t f[] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000,
                                 0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};
    if (enc >= reg::f_0_5 && enc <= reg::inv_2pi) return f[enc - reg::f_0_5];
    return 0;
}

bool Inst::is_cond_branch() const {
    if (fmt != Fmt::SOPP) return false;
    return starts(name(op), "s_cbranch");
}
bool Inst::is_branch() const { return op == Op::s_branch || is_cond_branch(); }

Inst decode(std::span<const uint32_t> code, size_t at, bool wave32) {
    const Tables& t = tables();
    Inst in;
    uint32_t w = code[at];
    uint32_t w1 = at + 1 < code.size() ? code[at + 1] : 0;
    in.offset = (uint32_t)at * 4;
    in.raw[0] = w;
    bool want_literal = false;  // a source field holds 255: a 32-bit literal follows the instruction
    auto lit_check = [&](uint32_t enc) {
        if (enc == reg::literal) want_literal = true;
    };

    uint32_t top = w >> 26;
    if ((w >> 23) == 0x17d) {
        // SOP1: [31:23]=101111101 sdst[22:16] op[15:8] ssrc0[7:0]
        in.fmt = Fmt::SOP1;
        in.op = t.find(Fmt::SOP1, w >> 8 & 0xff);
        uint16_t d[] = {(uint16_t)(w >> 16 & 0x7f)}, s[] = {(uint16_t)(w & 0xff)};
        fill_from_kinds(in, d, 1, s, 1, wave32);
        lit_check(s[0]);
    } else if ((w >> 23) == 0x17e) {
        // SOPC: [31:23]=101111110 op[22:16] ssrc1[15:8] ssrc0[7:0]
        in.fmt = Fmt::SOPC;
        in.op = t.find(Fmt::SOPC, w >> 16 & 0x7f);
        uint16_t s[] = {(uint16_t)(w & 0xff), (uint16_t)(w >> 8 & 0xff)};
        fill_from_kinds(in, nullptr, 0, s, 2, wave32);
        lit_check(s[0]), lit_check(s[1]);
    } else if ((w >> 23) == 0x17f) {
        // SOPP: [31:23]=101111111 op[22:16] simm16[15:0]
        in.fmt = Fmt::SOPP;
        in.op = t.find(Fmt::SOPP, w >> 16 & 0x7f);
        in.imm = (int16_t)(w & 0xffff);
        in.target = in.offset + 4 + in.imm * 4;
    } else if ((w >> 28) == 0xb) {
        // SOPK: [31:28]=1011 op[27:23] sdst[22:16] simm16[15:0]
        in.fmt = Fmt::SOPK;
        in.op = t.find(Fmt::SOPK, w >> 23 & 0x1f);
        in.imm = (int16_t)(w & 0xffff);
        in.dst[0] = sreg(w >> 16 & 0x7f);
        in.ndst = 1;
        if (in.op == Op::s_setreg_imm32_b32) {
            // the value to write is a 32-bit literal after the instruction (LLVM SOPK_32: s_setreg_imm32_b32)
            in.ndst = 0;
            in.src[0].enc = reg::literal;
            in.nsrc = 1;
            want_literal = true;
        } else if (in.op == Op::s_setreg_b32) {
            in.ndst = 0;  // the sdst field names the SOURCE register
            in.src[0] = sreg(w >> 16 & 0x7f);
            in.nsrc = 1;
        }
    } else if ((w >> 30) == 2) {
        // SOP2: [31:30]=10 op[29:23] sdst[22:16] ssrc1[15:8] ssrc0[7:0]
        in.fmt = Fmt::SOP2;
        in.op = t.find(Fmt::SOP2, w >> 23 & 0x7f);
        uint16_t d[] = {(uint16_t)(w >> 16 & 0x7f)}, s[] = {(uint16_t)(w & 0xff), (uint16_t)(w >> 8 & 0xff)};
        fill_from_kinds(in, d, 1, s, 2, wave32);
        if (in.op == Op::unknown) in.nsrc = 0;
        lit_check(s[0]), lit_check(s[1]);
    } else if ((w >> 31) == 0) {
        uint32_t op2 = w >> 25 & 0x3f;
        uint32_t src0 = w & 0x1ff, f8 = w >> 9 & 0xff, vdst = w >> 17 & 0xff;
        if (op2 == 0x3f) {
            // VOP1: [31:25]=0111111 vdst[24:17] op[16:9] src0[8:0]
            in.fmt = Fmt::VOP1;
            in.op = t.find(Fmt::VOP1, f8);
            uint16_t d[] = {(uint16_t)(256 + vdst)}, s[] = {(uint16_t)src0};
            if (in.op == Op::v_readfirstlane_b32) d[0] = (uint16_t)vdst;  // result is a scalar register
            fill_from_kinds(in, d, 1, s, 1, wave32);
        } else if (op2 == 0x3e) {
            // VOPC: [31:25]=0111110 op[24:17] vsrc1[16:9] src0[8:0]; result VCC (or EXEC for v_cmpx)
            in.fmt = Fmt::VOPC;
            in.op = t.find(Fmt::VOPC, vdst);
            uint16_t s[] = {(uint16_t)src0, (uint16_t)(256 + f8)};
            bool x = starts(name(in.op), "v_cmpx");
            uint16_t d[] = {x ? reg::exec_lo : reg::vcc_lo};
            fill_from_kinds(in, d, 1, s, 2, wave32);
            if (x) {  // the table lists EXEC as a fixed result; keep it as the explicit one for uniform handling
                in.dst[0] = sreg(reg::exec_lo, wave32 ? 1 : 2);
                in.ndst = 1;
            }
        } else {
            // VOP2: [31]=0 op[30:25] vdst[24:17] vsrc1[16:9] src0[8:0]
            in.fmt = Fmt::VOP2;
            in.op = t.find(Fmt::VOP2, op2);
            const OpInfo& oi = info(in.op);
            uint16_t d[] = {(uint16_t)(256 + vdst), reg::vcc_lo};
            uint16_t s[] = {(uint16_t)src0, (uint16_t)(256 + f8), reg::vcc_lo};  // third: carry/select mask in VCC
            // A third operand exists only as the carry/select mask; a third kind that is not a mask is the
            // accumulator of v_fmac/v_mac (the result register itself).
            fill_from_kinds(in, d, 2, s, strlen(oi.uses) >= 3 && oi.uses[2] == 'M' ? 3 : 2, wave32);
            if (in.nsrc > 2 && oi.uses[2] != 'M') in.nsrc = 2;
            if (in.op == Op::v_fmamk_f32 || in.op == Op::v_fmaak_f32 || in.op == Op::v_madmk_f32 || in.op == Op::v_madak_f32 ||
                in.op == Op::v_fmamk_f16 || in.op == Op::v_fmaak_f16) {
                // the constant K always follows as a literal; kept as a third operand (LLVM VOP2 "MadMK/MadAK")
                in.src[in.nsrc].enc = reg::literal;
                in.nsrc++;
                want_literal = true;
            }
        }
        if (in.op != Op::unknown) {
            if (src0 == reg::sdwa) in.has_sdwa = true;
            if (src0 == reg::dpp) in.has_dpp = true;
            if (src0 == 0xe9 || src0 == 0xea) in.has_dpp = in.has_dpp8 = true, in.dpp_fi = src0 == 0xea;
            lit_check(src0);
        }
    } else if (top == 0x35) {
        // VOP3 (GFX10): op[25:16] clamp[15] opsel[14:11] abs[10:8] vdst[7:0] | neg[31:29] omod[28:27]
        // src2[26:18] src1[17:9] src0[8:0]. Carry-out forms: sdst[14:8] instead of abs/opsel.
        // Opcode ranges: 0x000.. compares (VOPC), 0x100.. VOP2, 0x180.. VOP1, the rest only exist here.
        uint32_t op3 = w >> 16 & 0x3ff;
        in.vop3 = true;
        in.words = 2;
        in.raw[1] = w1;
        Op op = t.find(Fmt::VOP3, op3);
        if (op3 == 0x180 && (w1 >> 18 & 0x1ff) == reg::literal) {
            in.op = Op::v_nop_xbox_data;
            in.fmt = Fmt::VOP3;
            in.words = 3;
            in.raw[2] = at + 2 < code.size() ? code[at + 2] : 0;
            // data dword 0: word0[15:0] | src0[7:0] << 16 | src1[7:0] << 24; data dword 1: the literal
            in.imm = (int32_t)((w & 0xffff) | (w1 & 0xff) << 16 | (w1 >> 9 & 0xff) << 24);
            return in;
        }
        if (op == Op::unknown) {
            if (op3 < 0x100) op = t.find(Fmt::VOPC, op3);
            else if (op3 >= 0x180 && op3 < 0x200) op = t.find(Fmt::VOP1, op3 - 0x180);
            else if (op3 >= 0x100 && op3 < 0x140) op = t.find(Fmt::VOP2, op3 - 0x100);
        }
        in.op = op;
        in.fmt = info(op).fmt;
        if (op == Op::unknown) {
            in.fmt = Fmt::Unknown;
            in.words = 1;
            return in;
        }
        const OpInfo& oi = info(op);
        bool carry_out = strlen(oi.defs) >= 2 && oi.defs[0] != 'M' && oi.defs[1] == 'M';
        bool cmp = in.fmt == Fmt::VOPC;
        bool sdst = cmp || op == Op::v_readlane_b32 || op == Op::v_readfirstlane_b32;
        uint16_t d[] = {(uint16_t)((sdst ? 0 : 256) + (w & 0xff)), (uint16_t)(w >> 8 & 0x7f)};
        uint16_t s[] = {(uint16_t)(w1 & 0x1ff), (uint16_t)(w1 >> 9 & 0x1ff), (uint16_t)(w1 >> 18 & 0x1ff)};
        fill_from_kinds(in, d, 2, s, 3, wave32);
        // v_fmac/v_mac in three-operand form: the accumulator is the result register, not an operand
        if ((op == Op::v_fmac_f32 || op == Op::v_mac_f32) && in.nsrc > 2) in.nsrc = 2;
        if (cmp && starts(oi.name, "v_cmpx")) {
            in.dst[0] = sreg(reg::exec_lo, wave32 ? 1 : 2);
            in.ndst = 1;
        }
        if (!carry_out) {
            in.opsel = w >> 11 & 0xf;
            for (int i = 0; i < in.nsrc && i < 3; i++) {
                in.src[i].abs = (w >> (8 + i) & 1) != 0;
                in.src[i].neg = (w1 >> (29 + i) & 1) != 0;
            }
        }
        in.clamp = (w >> 15 & 1) != 0;
        in.omod = w1 >> 27 & 3;
        for (int i = 0; i < in.nsrc; i++) lit_check(in.src[i].enc);
    } else if (top == 0x3d) {
        // SMEM (GFX10): op[25:18] glc[16] dlc[14] sdata[12:6] sbase[5:0] | soffset[31:25] offset[20:0]
        in.fmt = Fmt::SMEM;
        in.op = t.find(Fmt::SMEM, w >> 18 & 0xff);
        in.words = 2;
        in.raw[1] = w1;
        const char* n = name(in.op);
        bool buffer = starts(n, "s_buffer_"), load = has(n, "load");
        in.rsrc = sreg((w & 0x3f) * 2, buffer ? 4 : 2);  // sbase: the address pair, or a buffer descriptor
        if (load) {
            in.dst[0] = sreg(w >> 6 & 0x7f, suffix_dwords(n));
            in.ndst = 1;
        } else if (in.op != Op::unknown) {
            in.src[0] = sreg(w >> 6 & 0x7f, suffix_dwords(n));
            in.nsrc = 1;
        }
        in.glc = w >> 16 & 1;
        in.dlc = w >> 14 & 1;
        in.imm = (int32_t)(w1 & 0x1fffff);
        in.soffset = sreg(w1 >> 25);
    } else if (top == 0x36) {
        // DS: op[25:18] gds[17] offset1[15:8] offset0[7:0] | vdst[31:24] data1[23:16] data0[15:8] addr[7:0]
        in.fmt = Fmt::DS;
        in.op = t.find(Fmt::DS, w >> 18 & 0xff);
        in.words = 2;
        in.raw[1] = w1;
        in.gds = w >> 17 & 1;
        in.imm = (int32_t)(w & 0xffff);
        const char* n = name(in.op);
        bool wide = has(n, "b64") || has(n, "u64") || has(n, "i64") || has(n, "f64");
        bool two = has(n, "read2") || has(n, "write2") || has(n, "wrxchg2");
        bool rd = has(n, "_read") || has(n, "_rtn") || has(n, "swizzle") || has(n, "permute") || has(n, "append") || has(n, "consume");
        uint8_t dw = wide ? 2 : 1;
        if (rd) {
            in.dst[0] = vreg(w1 >> 24, (uint8_t)(dw * (has(n, "read2") || has(n, "wrxchg2") ? 2 : 1)));
            in.ndst = 1;
        }
        if (!has(n, "append") && !has(n, "consume")) in.src[in.nsrc++] = vreg(w1 & 0xff);  // address
        if (!starts(n, "ds_read") && !has(n, "swizzle") && !has(n, "append") && !has(n, "consume")) {
            in.src[in.nsrc++] = vreg(w1 >> 8 & 0xff, dw);
            if ((two && !has(n, "read2")) || has(n, "cmpst")) in.src[in.nsrc++] = vreg(w1 >> 16 & 0xff, dw);
        }
    } else if (top == 0x38 || top == 0x3a) {
        // MUBUF (GFX10): op[25:18] lds[16] dlc[15] glc[14] idxen[13] offen[12] offset[11:0]
        // MTBUF (GFX10): format[25:19] op[18:16] dlc[15] ...same; op bit 3 is word1[21]
        // word1: soffset[31:24] tfe[23] slc[22] srsrc[20:16] vdata[15:8] vaddr[7:0]
        bool mt = top == 0x3a;
        in.fmt = mt ? Fmt::MTBUF : Fmt::MUBUF;
        in.op = mt ? t.find(Fmt::MTBUF, (w >> 16 & 7) | (w1 >> 21 & 1) << 3) : t.find(Fmt::MUBUF, w >> 18 & 0xff);
        in.words = 2;
        in.raw[1] = w1;
        in.lds = !mt && (w >> 16 & 1);
        in.dlc = w >> 15 & 1;
        in.glc = w >> 14 & 1;
        in.idxen = w >> 13 & 1;
        in.offen = w >> 12 & 1;
        in.imm = (int32_t)(w & 0xfff);
        in.tfe = w1 >> 23 & 1;
        in.slc = w1 >> 22 & 1;
        if (mt) in.dim = (uint8_t)(w >> 19 & 0x7f);  // the data format of a typed fetch
        in.rsrc = sreg((w1 >> 16 & 0x1f) * 4, 4);
        in.soffset = sreg(w1 >> 24);
        const char* n = name(in.op);
        uint8_t width = in.op == Op::buffer_store_format_d16_xyzw ? 2 : suffix_dwords(n);
        Operand data = vreg(w1 >> 8 & 0xff, width);
        if (has(n, "load")) {
            in.dst[0] = data;
            in.ndst = 1;
        } else if (in.op != Op::unknown) {
            in.src[in.nsrc++] = data;
        }
        in.src[in.nsrc++] = vreg(w1 & 0xff, in.idxen && in.offen ? 2 : 1);  // address: index and/or offset
    } else if (top == 0x3c) {
        // MIMG (GFX10): slc[25] op[24:18]+op7[0] lwe[17] tfe[16] r128[15] glc[13] unorm[12] dmask[11:8] dlc[7]
        // dim[5:3] nsa[2:1] | d16[31] a16[30] ssamp[25:21] srsrc[20:16] vdata[15:8] vaddr[7:0];
        // then `nsa` words with one address register per byte.
        in.fmt = Fmt::MIMG;
        in.op = t.find(Fmt::MIMG, (w >> 18 & 0x7f) | (w & 1) << 7);
        in.nsa = w >> 1 & 3;
        in.words = (uint8_t)(2 + in.nsa);
        in.raw[1] = w1;
        for (int i = 0; i < in.nsa; i++) in.raw[2 + i] = at + 2 + i < code.size() ? code[at + 2 + i] : 0;
        in.slc = w >> 25 & 1, in.lwe = w >> 17 & 1, in.tfe = w >> 16 & 1, in.r128 = w >> 15 & 1;
        in.glc = w >> 13 & 1, in.unorm = w >> 12 & 1, in.dlc = w >> 7 & 1;
        in.dmask = w >> 8 & 0xf;
        in.dim = w >> 3 & 7;
        in.d16 = w1 >> 31 & 1, in.a16 = w1 >> 30 & 1;
        in.rsrc = sreg((w1 >> 16 & 0x1f) * 4, in.r128 ? 4 : 8);
        const char* n = name(in.op);
        bool sample = has(n, "sample") || has(n, "gather") || has(n, "get_lod");  // (get_lod: a sampler, the coordinates of a sample)
        if (sample) in.samp = sreg((w1 >> 21 & 0x1f) * 4, 4);
        int bits = 0;
        for (int i = 0; i < 4; i++) bits += in.dmask >> i & 1;
        uint8_t dw = (uint8_t)(has(n, "gather4") ? 4 : bits ? bits : 1);
        if (in.tfe) dw++;
        Operand data = vreg(w1 >> 8 & 0xff, dw);
        bool writes = has(n, "store") || has(n, "atomic");
        if (!has(n, "store")) {
            in.dst[0] = data;
            in.ndst = 1;
        }
        if (writes) in.src[in.nsrc++] = data;
        // number of address components: coordinates of the dimension plus what the opcode's suffixes add
        static const uint8_t coords[8] = {1, 2, 3, 3, 2, 3, 3, 4};  // 1D 2D 3D CUBE 1D_ARRAY 2D_ARRAY 2D_MSAA 2D_MSAA_ARRAY
        static const uint8_t grads[8] = {1, 2, 3, 2, 1, 2, 2, 2};
        int comps = coords[in.dim];
        int a16_dwords = -1;  // sampling with a16: extra arguments a dword each, then gradients and the rest packed
        if (sample) {
            // suffix tokens after image_sample / image_gather4: c compare, b bias, l lod, lz level 0, cl clamp,
            // d / cd derivatives, o offset (address order: offset, bias, compare, derivatives, coordinates, lod/clamp)
            SampleSuffix x = sample_suffix(n);
            if (in.dim == 6 || in.dim == 7) comps--;  // no sample index when sampling
            if (x.deriv) comps += 2 * grads[in.dim];
            if (x.bias) comps++;
            if (x.compare) comps++;
            if (x.clamp) comps++;
            if (x.lod) comps++;
            if (x.offset) comps++;
            // a16: offset, bias and compare one dword each (the bias as a half in the low bits), the gradients packed
            // by twos per direction, the coordinates with level / clamp packed by twos (vendor listing: tests/gfx/a16)
            int extra = x.offset + x.bias + x.compare, g = x.deriv ? 2 * ((grads[in.dim] + 1) / 2) : 0;
            a16_dwords = extra + g + (comps - extra - (x.deriv ? 2 * grads[in.dim] : 0) + 1) / 2;
        } else if (has(n, "_mip")) {
            comps++;
        } else if (has(n, "get_resinfo")) {
            comps = 1;
        }
        int dwords = !in.a16 ? comps : a16_dwords >= 0 ? a16_dwords : (comps + 1) / 2;
        if (in.nsa) {
            in.addr[in.naddr++] = vreg(w1 & 0xff);
            for (int i = 0; i < in.nsa * 4 && in.naddr < dwords && in.naddr < 13; i++)
                in.addr[in.naddr++] = vreg(in.raw[2 + i / 4] >> (8 * (i % 4)) & 0xff);
        } else {
            uint8_t aw = (uint8_t)dwords;
            in.addr[in.naddr++] = vreg(w1 & 0xff, aw ? aw : 1);
        }
    } else if (top == 0x3e) {
        // EXP: vm[12] done[11] compr[10] target[9:4] en[3:0] | vsrc3..vsrc0 one per byte
        in.fmt = Fmt::EXP;
        in.op = Op::exp;
        in.words = 2;
        in.raw[1] = w1;
        in.exp_en = w & 0xf, in.exp_target = w >> 4 & 0x3f;
        in.exp_compr = w >> 10 & 1, in.exp_done = w >> 11 & 1, in.exp_vm = w >> 12 & 1;
        for (int i = 0; i < 4; i++) in.src[in.nsrc++] = vreg(w1 >> (8 * i) & 0xff);
    } else if (top == 0x32) {
        // VINTRP: vdst[25:18] op[17:16] attr[15:10] attrchan[9:8] vsrc[7:0]
        in.fmt = Fmt::VINTRP;
        in.op = t.find(Fmt::VINTRP, w >> 16 & 3);
        in.dst[0] = vreg(w >> 18 & 0xff);
        in.ndst = 1;
        in.src[in.nsrc++] = vreg(w & 0xff);
        in.imm = (int32_t)(w >> 8 & 0xff);  // attr << 2 | channel
    } else if (top == 0x37) {
        // FLAT/GLOBAL/SCRATCH: op[24:18] seg[15:14] lds[13] offset[11:0] | vdst[31:24] saddr[22:16] data[15:8] addr[7:0]
        // GFX10: offset[11:0] (signed for GLOBAL/SCRATCH) dlc[12] lds[13] seg[15:14] glc[16] slc[17] op[24:18]
        // word1: addr[7:0] data[15:8] saddr[22:16] vdst[31:24]. With saddr (not null) the address register is a
        // 32-bit offset, else a 64-bit address. Atomics return the old value when glc is set.
        uint32_t seg = w >> 14 & 3;
        in.fmt = seg == 0 ? Fmt::FLAT : seg == 2 ? Fmt::GLOBAL : Fmt::SCRATCH;
        in.op = t.find(in.fmt, w >> 18 & 0x7f);
        in.words = 2;
        in.raw[1] = w1;
        in.imm = in.fmt == Fmt::FLAT ? (int32_t)(w & 0x7ff) : (int32_t)((w & 0xfff) ^ 0x800) - 0x800;
        in.dlc = w >> 12 & 1, in.lds = w >> 13 & 1, in.glc = w >> 16 & 1, in.slc = w >> 17 & 1;
        const char* n = name(in.op);
        in.soffset = sreg(w1 >> 16 & 0x7f);
        bool atomic = has(n, "atomic");
        uint8_t dw = suffix_dwords(n);
        if (atomic && (has(n, "x2") || has(n, "64"))) dw = 2;
        if (has(n, "cmpswap")) dw = (uint8_t)(dw * 2);
        if (has(n, "load") || atomic) {
            in.dst[0] = vreg(w1 >> 24, has(n, "cmpswap") ? dw / 2 : dw);
            in.ndst = 1;
        }
        in.src[in.nsrc++] = vreg(w1 & 0xff, in.soffset.enc == reg::null || in.fmt == Fmt::FLAT ? 2 : 1);  // address
        if (!has(n, "load")) in.src[in.nsrc++] = vreg(w1 >> 8 & 0xff, dw);                                  // data
    } else if (top == 0x33) {
        // VOP3P: op[22:16], operands as VOP3
        in.fmt = Fmt::VOP3P;
        in.op = t.find(Fmt::VOP3P, w >> 16 & 0x7f);
        in.vop3 = true;
        in.words = 2;
        in.raw[1] = w1;
        uint16_t d[] = {(uint16_t)(256 + (w & 0xff))};
        uint16_t s[] = {(uint16_t)(w1 & 0x1ff), (uint16_t)(w1 >> 9 & 0x1ff), (uint16_t)(w1 >> 18 & 0x1ff)};
        fill_from_kinds(in, d, 1, s, 3, wave32);
        for (int i = 0; i < in.nsrc; i++) lit_check(in.src[i].enc);
    }

    if (in.op == Op::unknown) {
        in.fmt = Fmt::Unknown;
        in.words = 1;
        in.ndst = in.nsrc = 0;
        return in;
    }
    if (in.has_sdwa || in.has_dpp) {
        uint32_t x = at + in.words < code.size() ? code[at + in.words] : 0;
        in.raw[in.words++] = x;
        if (in.has_sdwa) {
            // SDWA (GFX10): src0[7:0] dst_sel[10:8] dst_unused[12:11] clamp[13] omod[15:14] src0_sel[18:16]
            // src0_sext[19] src0_neg[20] src0_abs[21] s0[23] src1_sel[26:24] src1_sext[27] src1_neg[28]
            // src1_abs[29] s1[31]; compares put sdst[14:8], sd[15] where dst_sel..omod are.
            in.src[0].enc = (uint16_t)((x >> 23 & 1 ? 0 : 256) + (x & 0xff));
            in.src[0].neg = x >> 20 & 1, in.src[0].abs = x >> 21 & 1;
            in.sdwa_src_sel[0] = x >> 16 & 7, in.sdwa_sext[0] = x >> 19 & 1;
            in.sdwa_src_sel[1] = x >> 24 & 7, in.sdwa_sext[1] = x >> 27 & 1;
            if (in.nsrc > 1) {
                in.src[1].neg = x >> 28 & 1, in.src[1].abs = x >> 29 & 1;
                if (x >> 31 & 1) in.src[1].enc = (uint16_t)(in.src[1].enc - 256);  // second operand is scalar
            }
            if (in.fmt == Fmt::VOPC) {
                if (x >> 15 & 1) in.dst[0].enc = (uint16_t)(x >> 8 & 0x7f);
            } else {
                in.sdwa_dst_sel = x >> 8 & 7, in.sdwa_dst_unused = x >> 11 & 3;
                in.clamp = x >> 13 & 1, in.omod = x >> 14 & 3;
            }
        } else if (in.has_dpp8) {
            // DPP8: src0[7:0], then eight 3-bit lane selectors [31:8]
            in.src[0].enc = (uint16_t)(256 + (x & 0xff));
        } else {
            // DPP16: src0[7:0] dpp_ctrl[16:8] fi[18] bound_ctrl[19] src0_neg[20] src0_abs[21] src1_neg[22]
            // src1_abs[23] bank_mask[27:24] row_mask[31:28]
            in.src[0].enc = (uint16_t)(256 + (x & 0xff));
            in.src[0].neg = x >> 20 & 1, in.src[0].abs = x >> 21 & 1;
            if (in.nsrc > 1) in.src[1].neg = x >> 22 & 1, in.src[1].abs = x >> 23 & 1;
            in.dpp_ctrl = x >> 8 & 0x1ff, in.dpp_fi = x >> 18 & 1, in.dpp_bound_ctrl = x >> 19 & 1;
            in.dpp_bank_mask = x >> 24 & 0xf, in.dpp_row_mask = x >> 28 & 0xf;
        }
    }
    if (want_literal && in.words < 5) {
        uint32_t lit = at + in.words < code.size() ? code[at + in.words] : 0;
        in.raw[in.words++] = lit;
        for (int i = 0; i < in.nsrc; i++)
            if (in.src[i].enc == reg::literal) in.src[i].lit = lit;
    }
    return in;
}

Listing decode_all(std::span<const uint8_t> bytes, bool wave32) {
    Listing l;
    std::vector<uint32_t> words(bytes.size() / 4);
    if (!words.empty()) memcpy(words.data(), bytes.data(), words.size() * 4);
    // Trailing padding: the compiler fills the code up with s_code_end (0xBF9F0000). Not program text.
    size_t end = words.size();
    while (end > 0 && words[end - 1] == 0xBF9F0000) end--;
    l.padding = words.size() - end;
    // Constant data: the compiler places tables the code reads (through s_getpc_b64) behind a second s_endpgm
    // right after one, up to a closing s_endpgm (the console compiler's listing prints these words as data;
    // compared by tools\refdiff.py on the title's programs).
    constexpr uint32_t kEndpgm = 0xBF810000;
    for (size_t at = 0; at < end;) {
        Inst in = decode(words, at, wave32);
        if (in.op == Op::s_endpgm && at + 1 < end && words[at + 1] == kEndpgm) {
            size_t open = at + 1, close = open + 1;
            while (close < end && words[close] != kEndpgm) close++;
            if (close < end) {
                l.insts.push_back(in);
                l.insts.push_back(decode(words, open, wave32));
                for (size_t k = open + 1; k < close; k++) {
                    Inst d;
                    d.op = Op::data_word, d.fmt = Fmt::Unknown, d.offset = (uint32_t)k * 4, d.words = 1, d.raw[0] = words[k];
                    l.insts.push_back(d);
                    l.data_words++;
                }
                at = close;
                continue;
            }
        }
        if (in.op == Op::unknown) l.unknown++;
        at += in.words;
        l.insts.push_back(in);
    }
    return l;
}

// ---- text ---------------------------------------------------------------------------------------------------

namespace {

void appendf(std::string& s, const char* f, ...) {
    char buf[128];
    va_list a;
    va_start(a, f);
    vsnprintf(buf, sizeof buf, f, a);
    va_end(a);
    s += buf;
}

std::string reg_text(uint16_t enc, uint8_t width) {
    std::string s;
    if (enc == reg::none) return "?";
    if (enc >= 256) {
        if (width > 1) appendf(s, "v[%u:%u]", enc - 256, enc - 256 + width - 1);
        else appendf(s, "v%u", enc - 256);
    } else if (enc <= 105) {
        if (width > 1) appendf(s, "s[%u:%u]", enc, enc + width - 1);
        else appendf(s, "s%u", enc);
    } else if (enc == reg::vcc_lo) s = width > 1 ? "vcc" : "vcc_lo";
    else if (enc == reg::vcc_hi) s = "vcc_hi";
    else if (enc >= reg::ttmp0 && enc < reg::m0) {
        if (width > 1) appendf(s, "ttmp[%u:%u]", enc - reg::ttmp0, enc - reg::ttmp0 + width - 1);
        else appendf(s, "ttmp%u", enc - reg::ttmp0);
    } else if (enc == reg::m0) s = "m0";
    else if (enc == reg::null) s = "null";
    else if (enc == reg::exec_lo) s = width > 1 ? "exec" : "exec_lo";
    else if (enc == reg::exec_hi) s = "exec_hi";
    else if (enc >= reg::zero && enc <= reg::int_last) appendf(s, "%u", enc - reg::zero);
    else if (enc >= reg::neg_first && enc <= reg::neg_last) appendf(s, "-%u", enc - reg::neg_first + 1);
    else if (enc >= reg::f_0_5 && enc <= reg::f_m4) {
        static const char* f[] = {"0.5", "-0.5", "1.0", "-1.0", "2.0", "-2.0", "4.0", "-4.0"};
        s = f[enc - reg::f_0_5];
    } else if (enc == reg::inv_2pi) s = "0.15915494";
    else if (enc == reg::vccz) s = "vccz";
    else if (enc == reg::execz) s = "execz";
    else if (enc == reg::scc) s = "scc";
    else appendf(s, "s%u", enc);  // an encoding with no register behind it, written as the vendor's listing does
    return s;
}

}  // namespace

std::string operand_to_string(const Operand& o) {
    std::string s;
    if (o.enc == reg::literal) appendf(s, "lit(0x%08x)", o.lit);
    else s = reg_text(o.enc, o.width);
    if (o.abs) s = "abs(" + s + ")";
    if (o.neg) s = "-" + s;
    return s;
}

std::string to_string(const Inst& in, bool wave32) {
    const char* n = name(in.op);
    std::string s;
    if (in.op == Op::unknown) {
        uint32_t w = in.raw[0];
        if ((w >> 25) == 0) {
            // VOP2 opcode 0 has no instruction on GFX10; the vendor's listing writes it like this
            appendf(s, "%-12s  v%u, %s, v%u", "v_illegal", w >> 17 & 0xff, reg_text((uint16_t)(w & 0x1ff), 1).c_str(), w >> 9 & 0xff);
            return s;
        }
        // scalar opcodes the encoding has no instruction for, named as the vendor's listing names them
        if ((w >> 23) == 0x17d) appendf(s, "ENC_SOP1_invalid_%u", w >> 8 & 0xff);
        else if ((w >> 23) == 0x17e) appendf(s, "ENC_SOPC_invalid_%u", w >> 16 & 0x7f);
        else appendf(s, ".word 0x%08x  ; unknown", w);
        return s;
    }
    if (in.op == Op::v_nop_xbox_data) {
        appendf(s, "v_nop_xbox_data 0x%08x, 0x%08x", (uint32_t)in.imm, in.raw[2]);
        return s;
    }
    if (in.op == Op::data_word) {
        appendf(s, "0x%X", in.raw[0]);
        return s;
    }
    // GFX10 names of the carry-in additions (Mesa keeps the GFX9 names)
    if (in.op == Op::v_addc_co_u32) n = "v_add_co_ci_u32";
    else if (in.op == Op::v_subb_co_u32) n = "v_sub_co_ci_u32";
    else if (in.op == Op::v_subbrev_co_u32) n = "v_subrev_co_ci_u32";
    appendf(s, "%-12s  ", n);
    std::vector<std::string> ops;
    auto add = [&](const Operand& o) { ops.push_back(operand_to_string(o)); };
    std::string tail;
    switch (in.fmt) {
        case Fmt::SOPP: {
            if (in.is_branch()) {
                appendf(tail, "label_%04X", in.target);
                ops.push_back(tail);
                tail.clear();
            } else if (in.op == Op::s_waitcnt) {
                // GFX10: vmcnt[3:0]+[15:14], expcnt[6:4], lgkmcnt[11:8]; a counter at its maximum is not waited for
                uint32_t v = (uint16_t)in.imm;
                uint32_t vm = (v & 0xf) | (v >> 14 & 3) << 4, ex = v >> 4 & 7, lgkm = v >> 8 & 0x3f;
                std::string c;
                if (vm != 63) appendf(c, "vmcnt(%u)", vm);
                if (ex != 7) appendf(c, "%sexpcnt(%u)", c.empty() ? "" : " & ", ex);
                if (lgkm != 63) appendf(c, "%slgkmcnt(%u)", c.empty() ? "" : " & ", lgkm);
                if (v == 0) c = "0x0000";
                ops.push_back(c);
            } else if (in.op == Op::s_sendmsg || in.op == Op::s_sendmsghalt) {
                // simm16: message[3:0], GS op[5:4], stream[9:8] (LLVM SIDefines.h SendMsg)
                uint32_t v = (uint16_t)in.imm, msg = v & 0xf, gsop = v >> 4 & 3, stream = v >> 8 & 3;
                static const char* gsops[] = {"GS_OP_NOP", "GS_OP_CUT", "GS_OP_EMIT", "GS_OP_EMIT_CUT"};
                std::string c;
                if (msg == 2) appendf(c, "sendmsg(MSG_GS, %s, %u)", gsops[gsop], stream);
                else if (msg == 3) appendf(c, "sendmsg(MSG_GS_DONE, %s)", gsops[gsop]);
                else appendf(c, "sendmsg(0x%x)", v);
                ops.push_back(c);
            } else if (in.op == Op::s_endpgm || in.op == Op::s_barrier || in.op == Op::s_code_end) {
            } else {
                appendf(tail, "0x%04x", (uint16_t)in.imm);
                ops.push_back(tail);
                tail.clear();
            }
            break;
        }
        case Fmt::SOPK:
            if (in.op == Op::s_subvector_loop_begin || in.op == Op::s_subvector_loop_end) {
                // these branch: simm16 is the distance in dwords from the next instruction
                add(in.dst[0]);
                int64_t t = (int64_t)in.offset + 4 + (int16_t)in.imm * 4;
                if (t < 0) appendf(tail, "label_%016llX", (unsigned long long)t);
                else appendf(tail, "label_%04X", (uint32_t)t);
                ops.push_back(tail);
                tail.clear();
                break;
            }
            if (in.op == Op::s_setreg_imm32_b32 || in.op == Op::s_setreg_b32 || in.op == Op::s_getreg_b32) {
                // simm16: register id[5:0], first bit[10:6], size-1[15:11] (LLVM SIDefines.h Hwreg)
                static const char* names[32] = {nullptr, "HW_REG_MODE", "HW_REG_STATUS", "HW_REG_TRAPSTS", "HW_REG_HW_ID", "HW_REG_GPR_ALLOC",
                                                "HW_REG_LDS_ALLOC", "HW_REG_IB_STS", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                                "HW_REG_SH_MEM_BASES", nullptr, nullptr, nullptr, nullptr, "HW_REG_SHADER_FLAT_SCRATCH_LO",
                                                "HW_REG_SHADER_FLAT_SCRATCH_HI", "HW_REG_XNACK_MASK", "HW_REG_HW_ID1", "HW_REG_HW_ID2",
                                                "HW_REG_POPS_PACKER", nullptr, nullptr, nullptr, "HW_REG_SHADER_CYCLES", nullptr, nullptr};
                uint32_t v = (uint16_t)in.imm, id = v & 0x3f, off = v >> 6 & 0x1f, size = (v >> 11 & 0x1f) + 1;
                std::string h = id < 32 && names[id] ? std::string("hwreg(") + names[id] : "hwreg(" + std::to_string(id);
                if (off != 0 || size != 32) appendf(h, ", %u, %u", off, size);
                h += ")";
                if (in.op == Op::s_getreg_b32) add(in.dst[0]);
                ops.push_back(h);
                if (in.op != Op::s_getreg_b32) add(in.src[0]);
                break;
            }
            add(in.dst[0]);
            appendf(tail, "0x%04x", (uint16_t)in.imm);
            ops.push_back(tail);
            tail.clear();
            break;
        case Fmt::SMEM:
            if (in.ndst) add(in.dst[0]);
            if (in.nsrc) add(in.src[0]);
            add(in.rsrc);
            if (in.soffset.enc != reg::null) add(in.soffset);
            else if (in.imm) {
                appendf(tail, "0x%06x", (uint32_t)in.imm);
                ops.push_back(tail);
                tail.clear();
            } else ops.push_back("null");
            break;
        case Fmt::DS: {
            if (in.ndst) add(in.dst[0]);
            for (int i = 0; i < in.nsrc; i++) add(in.src[i]);
            uint32_t o0 = in.imm & 0xff, o1 = in.imm >> 8 & 0xff;
            bool two = has(n, "read2") || has(n, "write2") || has(n, "wrxchg2");
            if (two) {
                if (o0) appendf(tail, " offset0:%u", o0);
                if (o1) appendf(tail, " offset1:%u", o1);
            } else if (in.imm) {
                appendf(tail, " offset:%u", (uint32_t)in.imm & 0xffff);
            }
            if (in.gds) tail += " gds";
            break;
        }
        case Fmt::MUBUF:
        case Fmt::MTBUF: {
            if (in.ndst) add(in.dst[0]);
            for (int i = 0; i < in.nsrc; i++) add(in.src[i]);
            add(in.rsrc);
            add(in.soffset);
            if (in.idxen) tail += " idxen";
            if (in.offen) tail += " offen";
            if (in.imm) appendf(tail, " offset:%u", (uint32_t)in.imm);
            if (in.fmt == Fmt::MTBUF) {
                const char* f = buffer_format_name(in.dim);
                if (f) appendf(tail, " format:[%s]", f);
                else appendf(tail, " format:%u", in.dim);
            }
            if (in.dlc) tail += " dlc";
            if (in.glc) tail += " glc";
            if (in.slc) tail += " slc";
            if (in.lds) tail += " lds";
            if (in.tfe) tail += " tfe";
            break;
        }
        case Fmt::MIMG: {
            static const char* dims[] = {"1D", "2D", "3D", "CUBE", "1D_ARRAY", "2D_ARRAY", "2D_MSAA", "2D_MSAA_ARRAY"};
            ops.push_back(operand_to_string(in.ndst ? in.dst[0] : in.src[0]));
            if (in.nsa) {
                std::string a = "[";
                for (int i = 0; i < in.naddr; i++) a += (i ? "," : "") + operand_to_string(in.addr[i]);
                ops.push_back(a + "]");
            } else {
                add(in.addr[0]);
            }
            add(in.rsrc);
            if (in.samp.enc != reg::none) add(in.samp);
            if (in.dmask != 1) appendf(tail, " dmask:0x%x", in.dmask);
            appendf(tail, " dim:SQ_RSRC_IMG_%s", dims[in.dim]);
            if (in.unorm) tail += " unorm";
            if (in.glc) tail += " glc";
            if (in.slc) tail += " slc";
            if (in.dlc) tail += " dlc";
            if (in.a16) tail += " a16";
            if (in.d16) tail += " d16";
            if (in.r128) tail += " r128";
            if (in.tfe) tail += " tfe";
            if (in.lwe) tail += " lwe";
            break;
        }
        case Fmt::EXP: {
            std::string tg;
            uint32_t t = in.exp_target;
            if (t <= 7) appendf(tg, "mrt%u", t);
            else if (t == 8) tg = "mrtz";
            else if (t == 9) tg = "null";
            else if (t >= 12 && t <= 15) appendf(tg, "pos%u", t - 12);
            else if (t == 20) tg = "prim";
            else if (t >= 32) appendf(tg, "param%u", t - 32);
            else appendf(tg, "target%u", t);
            ops.push_back(tg);
            // compressed: two registers of packed 16-bit pairs, each printed for both channels it carries
            for (int i = 0; i < 4; i++)
                ops.push_back(in.exp_en >> i & 1 ? operand_to_string(in.src[in.exp_compr ? i / 2 : i]) : "off");
            if (in.exp_done) tail += " done";
            if (in.exp_compr) tail += " compr";
            if (in.exp_vm) tail += " vm";
            break;
        }
        case Fmt::FLAT:
        case Fmt::GLOBAL:
        case Fmt::SCRATCH: {
            // loads: vdst, vaddr, saddr; stores: vaddr, vdata, saddr; atomics: vdst, vaddr, vdata, saddr
            if (in.ndst) add(in.dst[0]);
            for (int i = 0; i < in.nsrc; i++) add(in.src[i]);
            if (in.fmt != Fmt::FLAT) ops.push_back(in.soffset.enc == reg::null ? "null" : operand_to_string(in.soffset));
            if (in.imm) appendf(tail, " inst_offset:%d", in.imm);
            if (in.dlc) tail += " dlc";
            if (in.glc) tail += " glc";
            if (in.slc) tail += " slc";
            break;
        }
        case Fmt::VINTRP:
            add(in.dst[0]);
            if (in.op == Op::v_interp_mov_f32) {
                static const char* p[4] = {"p10", "p20", "p0", "p?"};  // which vertex's parameter is moved
                ops.push_back(p[(in.src[0].enc - 256) & 3]);
            } else {
                add(in.src[0]);
            }
            appendf(tail, "attr%u.%c", (uint32_t)in.imm >> 2, "xyzw"[in.imm & 3]);
            ops.push_back(tail);
            tail.clear();
            break;
        default: {
            for (int i = 0; i < in.ndst; i++) add(in.dst[i]);
            for (int i = 0; i < in.nsrc; i++) {
                add(in.src[i]);
                // SDWA sign extension is written on the operand
                if (in.has_sdwa && i < 2 && in.sdwa_sext[i]) {
                    std::string& o = ops.back();
                    bool neg = !o.empty() && o[0] == '-';
                    o = (neg ? "-sext(" + o.substr(1) : "sext(" + o) + ")";
                }
            }
            if (in.op == Op::v_permlane16_b32 || in.op == Op::v_permlanex16_b32) {
                if (in.opsel & 1) tail += " fi:1";
                if (in.opsel & 2) tail += " bc:1";
            }
            if (in.clamp) tail += " clamp";
            if (in.omod) appendf(tail, " %s", in.omod == 1 ? "mul:2" : in.omod == 2 ? "mul:4" : "div:2");
            if (in.has_sdwa) {
                static const char* sel[] = {"BYTE_0", "BYTE_1", "BYTE_2", "BYTE_3", "WORD_0", "WORD_1", "DWORD", "SEL_7"};
                static const char* unused[] = {"UNUSED_PAD", "UNUSED_SEXT", "UNUSED_PRESERVE", "UNUSED_3"};
                if (in.sdwa_dst_sel != 6) appendf(tail, " dst_sel:%s", sel[in.sdwa_dst_sel]);
                if (in.sdwa_dst_unused) appendf(tail, " dst_unused:%s", unused[in.sdwa_dst_unused]);
                if (in.sdwa_src_sel[0] != 6) appendf(tail, " src0_sel:%s", sel[in.sdwa_src_sel[0]]);
                if (in.sdwa_src_sel[1] != 6) appendf(tail, " src1_sel:%s", sel[in.sdwa_src_sel[1]]);
            }
            if (in.has_dpp8) {
                tail += " dpp8:[";
                for (int i = 0; i < 8; i++) appendf(tail, "%s%u", i ? "," : "", in.raw[1] >> (8 + 3 * i) & 7);
                tail += "]";
            } else if (in.has_dpp) {
                uint32_t c = in.dpp_ctrl;
                if (c < 0x100) appendf(tail, " quad_perm:[%u,%u,%u,%u]", c & 3, c >> 2 & 3, c >> 4 & 3, c >> 6 & 3);
                else if (c >= 0x101 && c <= 0x10f) appendf(tail, " row_shl:%u", c & 15);
                else if (c >= 0x111 && c <= 0x11f) appendf(tail, " row_shr:%u", c & 15);
                else if (c >= 0x121 && c <= 0x12f) appendf(tail, " row_ror:%u", c & 15);
                else if (c == 0x130) tail += " wave_shl:1";
                else if (c == 0x134) tail += " wave_rol:1";
                else if (c == 0x138) tail += " wave_shr:1";
                else if (c == 0x13c) tail += " wave_ror:1";
                else if (c == 0x140) tail += " row_mirror";
                else if (c == 0x141) tail += " row_half_mirror";
                else if (c == 0x142) tail += " row_bcast:15";
                else if (c == 0x143) tail += " row_bcast:31";
                else appendf(tail, " invalid sel:%u", c);  // a reserved DPP control, as the vendor's listing writes it
                if (in.dpp_bank_mask != 0xf) appendf(tail, " bank_mask:0x%x", in.dpp_bank_mask);
                if (in.dpp_row_mask != 0xf) appendf(tail, " row_mask:0x%x", in.dpp_row_mask);
                if (in.dpp_bound_ctrl) tail += " bound_ctrl:1";
                if (in.dpp_fi) tail += " fi:1";
            }
            break;
        }
    }
    for (size_t i = 0; i < ops.size(); i++) s += (i ? ", " : "") + ops[i];
    s += tail;
    while (!s.empty() && s.back() == ' ') s.pop_back();
    (void)wave32;
    return s;
}

}  // namespace xs::gfx10
