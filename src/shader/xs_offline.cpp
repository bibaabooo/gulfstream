// xshader: reader of offline graphics pipelines (the title's shader cache: DeserializeGraphicsPipelineStateX).
//
// Ground truth: pipelines of our own, made by the console SDK's PC driver from our HLSL with a chosen state and
// serialised (xshader_cook, run against gdkx-ref\sdk\devpctools); every field below was found by changing one
// thing in the state or the HLSL and seeing which word moves (README.md, section 2b), and the register fields
// are those of the hardware's documented registers (Mesa's register tables for this GPU family: the same names
// and bit layouts; checked one by one against the cooked packets). 2,513 of the title's vertex-pipeline packets
// have exactly the layout this reader expects.
#include <array>
#include <bit>
#include <cstring>

#include "gfx10.h"
#include "xs_container.h"
#include "xshader.h"

namespace xs {

namespace {

uint32_t rd32(std::span<const uint8_t> b, size_t o) {
    uint32_t v = 0;
    if (o + 4 <= b.size()) memcpy(&v, b.data() + o, 4);
    return v;
}
float rdf(std::span<const uint8_t> b, size_t o) {
    uint32_t v = rd32(b, o);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// Offsets of the registers in the state packet of a vertex pipeline (kind 4). A mesh pipeline (kind 6) has the
// pixel and fixed-function block 0x54 bytes later (its geometry stage carries more registers).
struct PacketLayout {
    uint32_t rsrc1_vs, rsrc2_vs, rsrc1_ps, rsrc2_ps;
    uint32_t block;  // added to every offset of the pixel / fixed-function block below
};
constexpr uint32_t kEna = 0x58, kNumInterp = 0x5c, kZFormat = 0x60, kDbShaderControl = 0x68, kColFormat = 0x70, kCbShaderMask = 0x78,
                   kCbColorControl = 0x7c, kVsOutConfig = 0x84, kPosFormat = 0x90, kVsOutCntl = 0x98, kClipCntl = 0x9c, kSuScMode = 0xa0,
                   kScMode0 = 0xa4, kPolyClamp = 0xac, kPolySlope = 0xb0, kPolyOffset = 0xb4, kDepthControl = 0xb8, kStencilControl = 0xbc,
                   kStencilRef = 0xc0, kStencilRefBf = 0xc4, kAlphaToMask = 0xc8, kTargetMask = 0xcc, kBlend = 0xd0, kAaMask = 0xf0,
                   kConservative = 0x120, kCntl = 0x170;

}  // namespace

bool read_offline_pipeline(const OfflinePipelineBlobs& in, OfflinePipeline& p, std::string& error) {
    p = OfflinePipeline{};
    auto pk = in.packet;
    if (pk.size() < 0x17c || (rd32(pk, 0) & 0xffffffe0u) != 0x4005d800u) {
        error = "state packet is not the packet of an offline graphics pipeline";
        return false;
    }
    p.kind = rd32(pk, 4);
    if (p.kind != 4 && p.kind != 6) {
        error = "offline graphics pipeline of a kind not read yet (packet word 1 = " + std::to_string(p.kind) + ")";
        return false;
    }
    uint32_t b = p.kind == 6 ? 0x54 : 0;
    p.rsrc1_ps = rd32(pk, 0x4c), p.rsrc2_ps = rd32(pk, 0x50);
    // cooked: 0x...042 without spilled user data (descriptors at s[0:1] itself), 0x11 / 0x21 / 0x31 with 6, 22, 34
    // spilled dwords (descriptors 0x40, 0x80, 0xc0 bytes into the spill table)
    p.vb_table = rd32(pk, 12) >> 6 & 0x7ff;
    if (p.kind == 4) p.rsrc1_vs = rd32(pk, 0x38), p.rsrc2_vs = rd32(pk, 0x3c);
    else p.rsrc1_vs = rd32(pk, 0x60), p.rsrc2_vs = rd32(pk, 0x64);  // the geometry stage of a mesh pipeline
    if (p.kind == 6) {
        // lanes of a mesh group: the larger of the thread count and the output counts (cooked: 32 threads -> 32;
        // 32 threads, 64 vertices, 100 primitives -> 100); output primitive as VGT_GS_OUT_PRIM_TYPE
        p.mesh_lanes = rd32(pk, 0x70) & 0x1ff, p.mesh_prim = rd32(pk, 0x88) & 3;
    }
    p.ps_input_ena = rd32(pk, b + kEna);
    p.ps_num_interp = rd32(pk, b + kNumInterp) & 0x3f;
    p.ps_w32 = (rd32(pk, b + kNumInterp) >> 15 & 1) != 0;
    if (p.ps_num_interp > 32) {
        error = "state packet with more than 32 pixel inputs";
        return false;
    }
    uint32_t padded = (p.ps_num_interp + 1) & ~1u;
    if (pk.size() != b + kCntl + 4 * padded + 12) {
        error = "state packet whose size does not fit its number of pixel inputs";
        return false;
    }
    for (uint32_t i = 0; i < p.ps_num_interp; i++) p.ps_cntl[i] = rd32(pk, b + kCntl + 4 * i);
    p.z_format = rd32(pk, b + kZFormat), p.db_shader_control = rd32(pk, b + kDbShaderControl);
    p.col_format = rd32(pk, b + kColFormat), p.cb_shader_mask = rd32(pk, b + kCbShaderMask);
    p.cb_color_control = rd32(pk, b + kCbColorControl);
    p.vs_out_config = rd32(pk, b + kVsOutConfig), p.pos_format = rd32(pk, b + kPosFormat), p.pa_cl_vs_out_cntl = rd32(pk, b + kVsOutCntl);
    p.clip_cntl = rd32(pk, b + kClipCntl), p.su_sc_mode_cntl = rd32(pk, b + kSuScMode), p.sc_mode_cntl0 = rd32(pk, b + kScMode0);
    p.poly_clamp = rdf(pk, b + kPolyClamp), p.poly_slope = rdf(pk, b + kPolySlope), p.poly_offset = rdf(pk, b + kPolyOffset);
    p.depth_control = rd32(pk, b + kDepthControl), p.stencil_control = rd32(pk, b + kStencilControl);
    p.stencil_ref_mask = rd32(pk, b + kStencilRef), p.stencil_ref_mask_bf = rd32(pk, b + kStencilRefBf);
    p.alpha_to_mask = rd32(pk, b + kAlphaToMask), p.target_mask = rd32(pk, b + kTargetMask);
    for (int i = 0; i < 8; i++) p.blend[i] = rd32(pk, b + kBlend + 4 * i);
    p.aa_mask = rd32(pk, b + kAaMask), p.conservative = rd32(pk, b + kConservative);

    // Pipeline metadata: u32 checksum, u32 0x1000, u32 (sample quality << 16?), u32, render target formats as 8
    // bytes, u32 0, u32 sample mask, u32 0, then bytes: DSV format, number of targets, topology type, strip cut;
    // u32 sample count; bytes: raster flags (1 independent blend, 2 multisample, 4 antialiased lines, 8
    // conservative), logic op of target 0..7 (the byte after the sample count's top byte: logic op enable);
    // u32 size of the input layout, u32 12, 4 x u32 0, u32 element count, then per element: u32 name length (with
    // its terminator), the name, u32 semantic index, format, input slot, aligned byte offset, slot class, step
    // rate (packed, not aligned).
    auto m = in.meta;
    if (m.size() >= 0x50) {
        p.has_meta = true;
        for (int i = 0; i < 8; i++) p.rt_format[i] = m[0x10 + i];
        p.sample_mask = rd32(m, 0x1c);
        p.dsv_format = m[0x24], p.num_rt = m[0x25], p.topology = m[0x26], p.strip_cut = m[0x27];
        p.samples = m[0x28] ? m[0x28] : 1;
        p.logic_enable = m[0x2b];
        p.raster_flags = m[0x2c];
        for (int i = 0; i < 8; i++) p.logic_op[i] = m[0x2d + i];
        uint32_t n = rd32(m, 0x4c);
        size_t o = 0x50;
        for (uint32_t i = 0; i < n && i < 32; i++) {
            uint32_t len = rd32(m, o);
            if (len == 0 || len > 64 || o + 4 + len + 24 > m.size()) {
                error = "pipeline metadata: input layout element outside the metadata";
                return false;
            }
            Program::LayoutElement e;
            e.semantic.assign((const char*)m.data() + o + 4, len - 1);
            o += 4 + len;
            e.index = rd32(m, o), e.format = rd32(m, o + 4), e.slot = rd32(m, o + 8), e.offset = rd32(m, o + 12);
            e.per_instance = rd32(m, o + 16), e.step_rate = rd32(m, o + 20);
            o += 24;
            p.layout.push_back(e);
        }
    }
    return true;
}

namespace {

// Channel type of a render target format (DXGI numbering): 1 uint, 2 sint, 3 float (UNORM, SNORM, FLOAT).
uint8_t format_class(uint32_t f) {
    switch (f) {
        case 0: return 0;
        case 3: case 7: case 12: case 17: case 25: case 30: case 36: case 39: case 42: case 47: case 52: case 57: case 62: return 1;
        case 4: case 8: case 14: case 18: case 32: case 38: case 43: case 51: case 56: case 59: case 63: return 2;
        default: return 3;
    }
}

bool stage_metadata(std::span<const uint8_t> meta, Program& g, uint8_t hash[16], std::string& error) {
    // u32 2, u32 size - 12, u32, u32 flags | record count << 16, then 32-byte records as in compute (0x41 used
    // resource, 0x42 descriptor kind, 0x43 the shader hash and the end)
    if (meta.size() < 0x10 + 20 || rd32(meta, 0) != 2 || rd32(meta, 4) + 12 != meta.size()) {
        error = "stage metadata of an unknown kind";
        return false;
    }
    for (size_t o = 0x10; o + 4 <= meta.size();) {
        uint32_t tag = rd32(meta, o);
        if (tag == 0x43) {
            if (o + 20 > meta.size()) break;
            memcpy(hash, meta.data() + o + 4, 16);
            return true;
        }
        if (o + 32 > meta.size()) break;
        const uint8_t* r = meta.data() + o + 4;
        if (tag == 0x41) {
            UsedResource u;
            u.resource_type = r[0], u.root_type = r[1];
            memcpy(&u.table_offset_dwords, r + 4, 4);
            memcpy(&u.lower_bound, r + 8, 4);
            memcpy(&u.stride, r + 12, 4);
            u.descriptor_dwords = r[16], u.user_dword = r[17], u.root_slot = r[18];
            g.used.push_back(u);
        } else if (tag == 0x42) {
            // graphics stages: the code offset of the load comes first (compute leaves it 0)
            DescriptorLoad l;
            memcpy(&l.code_offset, r, 4);
            l.resource_class = r[5], l.resource_kind = r[6];
            memcpy(&l.index, r + 8, 4);
            memcpy(&l.space, r + 12, 4);
            g.loads.push_back(l);
        } else {
            error = "stage metadata with a record of unknown kind";
            return false;
        }
        o += 32;
    }
    error = "stage metadata without its hash";
    return false;
}

// The code of a stage blob: instructions, s_code_end padding, then a 20-byte trailer the driver appends.
std::span<const uint8_t> stage_code(std::span<const uint8_t> code) {
    size_t n = code.size() & ~size_t(3);
    for (size_t o = n; o >= 4; o -= 4)
        if (rd32(code, o - 4) == 0xBF9F0000u) return code.subspan(0, o);
    return code.subspan(0, n);
}

}  // namespace

// Parameters the pixel stage reads both interpolated and flat (v_interp_mov_f32 of an attribute that is not flat
// shaded: the value at the primitive's first vertex). The host cannot read one input both ways, so both stages of
// the pipeline get a flat copy of such a parameter, in rows after the parameters.
static uint32_t flat_duplicates(const OfflinePipelineBlobs& in, const OfflinePipeline& p) {
    if (in.ps.empty()) return 0;
    std::span<const uint8_t> code = stage_code(in.ps.code);
    gfx10::Listing l = gfx10::decode_all(code, p.ps_w32);
    uint32_t mask = 0;
    for (auto& i : l.insts)
        if (i.op == gfx10::Op::v_interp_mov_f32 || i.op == gfx10::Op::v_interp_p2_f16) {
            // flat reads, and 16-bit interpolation (the host interpolates the three vertices' words itself)
            uint32_t attr = i.op == gfx10::Op::v_interp_mov_f32 ? (uint32_t)i.imm >> 2 : (i.raw[1] & 0x3f);
            if (attr < p.ps_num_interp && !(p.ps_cntl[attr] >> 10 & 1) && (p.ps_cntl[attr] & 0x3f) < 0x20) mask |= 1u << (p.ps_cntl[attr] & 0x1f);
        }
    return mask;
}

// Mesh shaders have a 32 KiB output limit. Only inspect the export enables when padding the
// attributes to float4 could exceed it. Both stages must use the same widths at the linkage.
static std::array<uint8_t, 32> mesh_parameter_masks(const OfflinePipelineBlobs& in, const OfflinePipeline& p, uint32_t params, uint32_t dup) {
    std::array<uint8_t, 32> masks;
    masks.fill(0xf);
    const uint32_t lanes = (p.mesh_lanes + 31u) & ~31u;
    const uint32_t clip = std::popcount((p.pa_cl_vs_out_cntl | (p.pa_cl_vs_out_cntl >> 8)) & 0xffu);
    const uint32_t components = 4 * (1 + params + std::popcount(dup)) + clip + 1;  // position and SV_CullPrimitive
    if (p.kind != 6 || 4 * lanes * components <= 32768) return masks;

    std::array<uint8_t, 32> exports{};
    const auto code = gfx10::decode_all(stage_code(in.gs.code), false);
    for (const auto& inst : code.insts)
        if (inst.op == gfx10::Op::exp && inst.exp_target >= 32 && inst.exp_target < 64)
            exports[inst.exp_target - 32] |= inst.exp_en;
    for (uint32_t i = 0; i < params; i++)
        if (exports[i]) masks[i] = exports[i];
    return masks;
}

bool read_offline_graphics(const OfflinePipelineBlobs& in, const OfflinePipeline& p, HwStage stage, Container& c) {
    c = Container{};
    const OfflineStageBlobs& s = stage == HwStage::PS ? in.ps : stage == HwStage::VS ? in.vs : in.gs;
    if (stage != HwStage::VS && stage != HwStage::PS && stage != HwStage::MS) {
        c.error = std::string("offline graphics stage ") + hw_stage_name(stage) + " not read yet";
        return false;
    }
    if ((stage == HwStage::VS && p.kind != 4) || (stage == HwStage::MS && p.kind != 6)) {
        c.error = "offline graphics pipeline: the stage does not fit the packet's kind";
        return false;
    }
    if (s.empty() || s.meta.empty()) {
        c.error = std::string("offline graphics pipeline without ") + hw_stage_name(stage) + " code and metadata";
        return false;
    }
    Program g;
    g.offline = g.offline_gfx = true;
    g.stage = stage;
    g.name = "offline";
    if (!stage_metadata(s.meta, g, c.hash, c.error)) return false;
    c.has_hash = true;
    std::span<const uint8_t> code = stage_code(s.code);
    c.native.assign(code.begin(), code.end());
    g.code = std::span<const uint8_t>(c.native.data(), c.native.size());
    const uint32_t rsrc1 = stage == HwStage::PS ? p.rsrc1_ps : p.rsrc1_vs;
    g.ieee_mode = (rsrc1 & (1u << 23)) != 0;
    g.dx10_clamp = (rsrc1 & (1u << 21)) != 0;
    g.float_mode = rsrc1 >> 12 & 0xff;
    // SPI_SHADER_PGM_RSRC1_PS / _VS / _GS: FP16_OVFL is bit 29 for the pixel stage, 31 for the others (mesa registers/gfx10.json)
    g.fp16_ovfl = (rsrc1 & (1u << (stage == HwStage::PS ? 29 : 31))) != 0;
    // USER_SGPR (bits 1..5) with USER_SGPR_MSB (bit 27): up to 32 user registers (cooked: a 42-dword root signature
    // gives 0x08000000, 32 registers, user dwords from 32 on in memory at s[0:1])
    uint32_t r2 = stage == HwStage::PS ? p.rsrc2_ps : p.rsrc2_vs;
    uint32_t user = (r2 >> 1 & 0x1f) | (r2 >> 27 & 1) << 5;
    g.spill_base = 32;
    g.vb_table_offset = (p.vb_table & ~1u) * 4;
    if (stage == HwStage::MS) {
        // the geometry stage has 8 system registers before its user data: user dword u arrives in s(8 + u), and the
        // count in RSRC2 does not include them (cooked: a root CBV at user dword 8 is read from s[16:17])
        for (auto& u : g.used) u.user_dword = (uint8_t)(u.user_dword + 8);
        user += 8;
        g.lds_bytes = (p.rsrc2_vs >> 19 & 0xff) * 512;  // LDS_SIZE in 128-dword granules (cooked: 16 -> 1, 2048 -> 4)
        g.threads[0] = p.mesh_lanes, g.threads[1] = g.threads[2] = 1;
        g.out_prim = (uint8_t)p.mesh_prim;
        if (!p.mesh_lanes) {
            c.error = "mesh pipeline whose packet gives no lane count";
            return false;
        }
    }
    synthesize_root_layout(g, user);
    g.top_user_dword = (uint16_t)user;
    g.layout = p.layout;
    const uint32_t params = p.vs_out_config >> 7 & 1 ? 0 : (p.vs_out_config >> 1 & 0x1f) + 1;
    const uint32_t dup = flat_duplicates(in, p);
    const auto masks = mesh_parameter_masks(in, p, params, dup);
    if (stage == HwStage::VS || stage == HwStage::MS) {
        // outputs: position row 0, parameter n row n + 1 (the pixel stage of the same pipeline reads them so)
        g.vs_params = params;
        g.vs_out_cntl = p.pa_cl_vs_out_cntl;
        g.pos_format = p.pos_format;
        c.osg.push_back({"SV_Position", 0, 1, 3, 0, 0xf});
        for (uint32_t n = 0; n < g.vs_params; n++) {
            c.osg.push_back({"XLP", n, 0, 3, n + 1, masks[n]});
            g.vs_out.push_back({0, (uint8_t)(n + 1), (uint8_t)n});
        }
        uint32_t row = params + 1;
        for (uint32_t n = 0; n < 32 && n < g.vs_params; n++)
            if (dup >> n & 1) g.flat_dup_row[n] = (uint8_t)row, c.osg.push_back({"XLF", n, 0, 3, row++, masks[n]});
        if (!in.fs.empty()) {
            // the fetch stage: copied beside the program's code, read where the program calls it
            std::span<const uint8_t> fc = stage_code(in.fs.code);
            size_t at = c.native.size();
            c.native.insert(c.native.end(), fc.begin(), fc.end());
            g.code = std::span<const uint8_t>(c.native.data(), at);
            g.fetch_code = std::span<const uint8_t>(c.native.data() + at, fc.size());
        }
    } else {
        g.ps_input_addr = p.ps_input_ena;
        // SPI_PS_IN_CONTROL bit 15 PS_W32_EN: a 32-lane pixel program (447 of the title's 5,666 graphics packets)
        g.wave32 = p.ps_w32;
        g.db_shader_control = p.db_shader_control;
        // At one sample the centroid and center coincide. Do not infer an MSAA
        // position from the depth export direction.
        g.pos_float_location = p.has_meta && p.samples == 1 ? 1 : UINT32_MAX;
        g.col_format = p.col_format, g.z_format = p.z_format;
        g.ps_num_interp = p.ps_num_interp;
        memcpy(g.ps_cntl, p.ps_cntl, sizeof g.ps_cntl);
        for (int i = 0; i < 8; i++) g.target_type[i] = p.has_meta && (uint32_t)i < p.num_rt ? format_class(p.rt_format[i]) : 0;
        // inputs: attribute n reads parameter SPI_PS_INPUT_CNTL_n.OFFSET (row OFFSET + 1); OFFSET bit 5 asks for a
        // constant instead (DEFAULT_VAL), which the reader leaves to the translation
        // the position first, so that the rows line up with the vertex stage's outputs (one register each)
        c.isg.push_back({"SV_Position", 0, 1, 3, 0, 0xf});
        std::vector<bool> seen(64, false);
        for (uint32_t n = 0; n < p.ps_num_interp; n++) {
            uint32_t cntl = p.ps_cntl[n], off = cntl & 0x3f;
            PsInput pi{};
            pi.attr = (uint8_t)n, pi.row = (uint8_t)((off & 0x1f) + 1), pi.mask = masks[off & 0x1f], pi.flags = cntl >> 10 & 1;
            g.ps_in.push_back(pi);
            if (off < 0x20) seen[off] = true;
        }
        // every parameter the vertex stage exports (or at least every one read), in order: the host links the
        // stages by register, so the pixel stage's inputs must have the vertex stage's outputs' layout
        for (uint32_t off = 0; off < 32; off++) {
            bool any_later = false;
            for (uint32_t k = off; k < 32; k++) any_later = any_later || seen[k];
            if (off < params || any_later) c.isg.push_back({"XLP", off, 0, 3, off + 1, masks[off]});
        }
        uint32_t row = params + 1;
        for (uint32_t n = 0; n < 32 && n < params; n++)
            if (dup >> n & 1) g.flat_dup_row[n] = (uint8_t)row, c.isg.push_back({"XLF", n, 0, 3, row++, masks[n]});
        for (int t = 0; t < 8; t++)
            if (g.target_type[t]) c.osg.push_back({"SV_Target", (uint32_t)t, 64, g.target_type[t] == 3 ? 3u : g.target_type[t] == 2 ? 2u : 1u, (uint32_t)t, 0xf});
    }
    c.programs.push_back(std::move(g));
    return true;
}

// ---- the fixed-function state in D3D12 terms --------------------------------------------------------------------

namespace {
// hardware blend factor -> D3D12_BLEND (0 when the hardware value has no D3D12 name)
uint8_t d3d_blend(uint32_t hw) {
    if (hw <= 10) return (uint8_t)(hw + 1);           // ZERO .. SRC_ALPHA_SAT
    if (hw >= 13 && hw <= 20) return (uint8_t)(hw + 1);  // BLEND_FACTOR, INV_, SRC1_*, ALPHA_FACTOR, INV_
    return 0;
}
uint8_t d3d_blend_op(uint32_t hw) {
    static const uint8_t m[5] = {1, 2, 4, 5, 3};  // DST_PLUS_SRC, SRC_MINUS_DST, MIN, MAX, DST_MINUS_SRC
    return hw < 5 ? m[hw] : 0;
}
uint8_t d3d_stencil_op(uint32_t hw) {
    static const uint8_t m[16] = {1, 2, 0, 3, 0, 4, 5, 6, 7, 8, 0, 0, 0, 0, 0, 0};
    return m[hw & 15];
}
// a colour factor in the alpha slot means the alpha of the same source
uint8_t as_alpha(uint8_t f) {
    switch (f) {
        case 3: return 5;   // SRC_COLOR -> SRC_ALPHA
        case 4: return 6;
        case 9: return 7;   // DEST_COLOR -> DEST_ALPHA
        case 10: return 8;
        case 16: return 18;  // SRC1_COLOR -> SRC1_ALPHA
        case 17: return 19;
        default: return f;
    }
}
}  // namespace

bool decode_graphics_state(const OfflinePipeline& p, GraphicsState& s, std::string& error) {
    s = GraphicsState{};
    s.alpha_to_coverage = p.alpha_to_mask & 1;
    s.independent_blend = p.raster_flags & 1;
    for (int i = 0; i < 8; i++) {
        GraphicsState::Target& t = s.rt[i];
        uint32_t b = p.blend[i];
        t.write_mask = (uint8_t)(p.target_mask >> (4 * i) & 0xf);
        t.logic = (uint8_t)(p.logic_enable & 1);
        t.logic_op = (uint8_t)(p.has_meta ? p.logic_op[i] : 4);
        if (!(b >> 30 & 1)) continue;
        t.blend = 1;
        t.src = d3d_blend(b & 0x1f), t.op = d3d_blend_op(b >> 5 & 7), t.dst = d3d_blend(b >> 8 & 0x1f);
        if (b >> 29 & 1) t.src_alpha = d3d_blend(b >> 16 & 0x1f), t.op_alpha = d3d_blend_op(b >> 21 & 7), t.dst_alpha = d3d_blend(b >> 24 & 0x1f);
        else t.src_alpha = as_alpha(t.src), t.op_alpha = t.op, t.dst_alpha = as_alpha(t.dst);
        if (!t.src || !t.dst || !t.op || !t.src_alpha || !t.dst_alpha || !t.op_alpha) {
            error = "blend state with a factor or operation D3D12 has no name for (CB_BLEND" + std::to_string(i) + "_CONTROL)";
            return false;
        }
    }
    s.sample_mask = p.sample_mask;
    uint32_t m = p.su_sc_mode_cntl;
    s.cull = (m & 1) ? 2 : (m & 2) ? 3 : 1;
    if ((m & 3) == 3) {
        error = "rasterizer culls both faces";
        return false;
    }
    s.front_ccw = (m >> 2 & 1) ? 0 : 1;
    s.fill = (m >> 3 & 3) ? 2 : 3;
    s.depth_bias = (int32_t)p.poly_offset;
    s.depth_bias_clamp = p.poly_clamp, s.slope_scaled_depth_bias = p.poly_slope / 16.0f;
    s.depth_clip = (p.clip_cntl >> 26 & 3) ? 0 : 1;
    s.multisample = p.raster_flags >> 1 & 1, s.aa_lines = p.raster_flags >> 2 & 1, s.conservative = p.raster_flags >> 3 & 1;
    uint32_t d = p.depth_control;
    s.stencil = d & 1, s.depth = d >> 1 & 1, s.depth_write = d >> 2 & 1, s.depth_bounds = d >> 3 & 1;
    s.depth_func = (uint8_t)((d >> 4 & 7) + 1);
    uint32_t sc = p.stencil_control;
    s.front[0] = d3d_stencil_op(sc), s.front[1] = d3d_stencil_op(sc >> 8), s.front[2] = d3d_stencil_op(sc >> 4);
    s.front[3] = (uint8_t)((d >> 8 & 7) + 1);
    if (d >> 7 & 1) {
        s.back[0] = d3d_stencil_op(sc >> 12), s.back[1] = d3d_stencil_op(sc >> 20), s.back[2] = d3d_stencil_op(sc >> 16);
        s.back[3] = (uint8_t)((d >> 20 & 7) + 1);
    } else {
        memcpy(s.back, s.front, 4);
    }
    if (s.stencil && (!s.front[0] || !s.front[1] || !s.front[2] || !s.back[0] || !s.back[1] || !s.back[2])) {
        error = "stencil operation D3D12 has no name for (DB_STENCIL_CONTROL)";
        return false;
    }
    s.stencil_read = (uint8_t)(p.stencil_ref_mask >> 8), s.stencil_write = (uint8_t)(p.stencil_ref_mask >> 16);
    s.has_meta = p.has_meta;
    if (p.kind == 6 && (p.mesh_prim == 1 || p.mesh_prim == 2))
        s.mesh_topology = uint8_t(p.mesh_prim + 1);  // VGT line / triangle -> D3D12 line / triangle
    s.num_rt = p.num_rt, s.dsv_format = p.dsv_format, s.topology = p.topology, s.strip_cut = p.strip_cut, s.samples = p.samples;
    memcpy(s.rt_format, p.rt_format, sizeof s.rt_format);
    for (auto& e : p.layout) {
        VertexInput v;
        strncpy_s(v.semantic, e.semantic.c_str(), sizeof v.semantic - 1);
        v.semantic_index = e.index, v.format = e.format, v.slot = e.slot, v.offset = e.offset, v.per_instance = e.per_instance,
        v.step_rate = e.step_rate;
        s.input_layout.push_back(v);
    }
    return true;
}

bool read_graphics_state(const OfflineGraphics& g, GraphicsState& s, std::string& error) {
    OfflinePipelineBlobs b;
    b.packet = g.packet, b.meta = g.meta;
    OfflinePipeline p;
    if (!read_offline_pipeline(b, p, error)) return false;
    return decode_graphics_state(p, s, error);
}

}  // namespace xs
