// xshader: choice of the model and the glue between lowering and emission. Design: README.md ("Translator").
#include "translate.h"

#include <algorithm>
#include <cstring>
#include <charconv>

#include "lower.h"
#include "xl_content_key.h"

namespace xs {

namespace {

bool has_memory_stores(const ir::Function& f) {
    for (const auto& b : f.blocks) {
        for (const auto& s : b.stmts) {
            switch (s.op) {
            case ir::Opc::BufStore:
            case ir::Opc::BufAtomic:
            case ir::Opc::FmtStore:
            case ir::Opc::ImgStore:
            case ir::Opc::ImgAtomic:
            case ir::Opc::ImgAtomic64:
            case ir::Opc::GlobalStore:
            case ir::Opc::GlobalAtomicAdd:
            case ir::Opc::GlobalAtomicSub:
            case ir::Opc::GlobalAtomicFmax: case ir::Opc::GlobalAtomicFmin:
                return true;
            default:
                break;
            }
        }
    }
    return false;
}

void reflect(const ir::Function& f, HwStage stage, Reflection& r) {
    r.model = !f.wave ? Model::Lane : f.form == 1 ? Model::Paired : f.form == 2 ? Model::Hybrid : Model::Wave;
    r.quad_model = f.quad, r.kills = f.kills;
    r.global_window = f.global_window;
    r.wave_sections = f.wave_sections;
    r.light_sections = f.light_sections;
    r.runtime_samplers = r.sampler_heap = f.runtime_samplers;
    for (auto& b : f.blocks)
        for (auto& s : b.stmts) {
            if (s.op == ir::Opc::StageOut && s.imm == ir::kOutDepth) r.writes_depth = true;
            if (b.reachable) {
                if (s.op == ir::Opc::FLog2) r.f32_convert |= 1;
                if (s.op == ir::Opc::FExp2) r.f32_convert |= 2;
                if (s.op == ir::Opc::FRcp) r.f32_convert |= 4;
            }
            // the documented approximation, counted per instruction where it can run (README.md 6, f16 transcendentals)
            if (s.op == ir::Opc::F16Transc && b.reachable) r.f16_host_transcendentals++;
        }
    r.native_wave = (uint8_t)f.wave_size;
    for (auto& v : f.vertex_inputs) {
        if (!v.format) continue;  // SV_VertexID / SV_InstanceID: no input-assembler element
        VertexInput x;
        strncpy_s(x.semantic, v.semantic.c_str(), sizeof x.semantic - 1);
        x.semantic_index = v.index, x.format = v.format, x.slot = v.slot, x.offset = v.offset;
        x.per_instance = v.per_instance, x.step_rate = v.step_rate;
        r.vertex_inputs.push_back(x);
    }
    uint32_t total = f.threads[0] * f.threads[1] * f.threads[2];
    for (int k = 0; k < 3; k++) r.threads[k] = r.host_threads[k] = f.threads[k];
    const uint32_t waves = (total + f.wave_size - 1) / f.wave_size;
    if (f.wave) r.host_threads[0] = f.form == 1 ? waves * 32 : f.form == 2 ? waves * f.wave_size : waves, r.host_threads[1] = r.host_threads[2] = 1;
    for (auto& res : f.resources) {
        if (!res.kind) continue;  // a descriptor the code loads and never uses
        Binding b;
        b.cls = res.cls, b.kind = res.kind, b.root_param = res.root_param, b.root_type = res.root_type;
        b.table_index = res.table_index;
        b.host_register = res.root_type == 3 ? res.table_index : 0;
        b.host_space = kRootSpace + res.root_param;
        b.stride = res.stride, b.count = res.count, b.written = res.written;
        b.root_far = res.root_far;   // (translator 132: root_far_route)
        b.float_typed = res.is_float == 1 || res.class_bit >= 0;
        if (res.mixed && res.class_bit < 0) b.typed_proof |= TypedUsesMixedBits;   // (a twin needs no integer view)
        if (res.computed_image) b.typed_proof |= TypedComputedImage;
        b.d16_store_components = res.d16_store_components;
        if (res.d16_uint_view) b.d16_uint_view = res.d16_fits_uint8 ? D16UintFits8 : D16UintWide;
        if (res.typed_atomic) b.d16_uint_view = D16UintR32, b.float_typed = false;   // translator 123: exactly R32_UINT
        b.checked_float_view = res.float_fallback;
        b.compare = res.compare, b.atomic = res.atomic_load ? 3 : res.atomic;
        b.sampler_3d = res.sampler_3d;
        b.channel_class = res.class_bit >= 0 ? uint8_t(res.class_bit + 1) : 0;
        b.volume_format = uint8_t(res.volume_format_bit + 1);
        b.volume_unorm8 = uint8_t(res.volume_unorm8_bit + 1);
        // translator 111: the class the stored words' evidence names (the class 106's single declaration had)
        if (res.volume_format_bit >= 0 && res.is_float >= 0 && !res.mixed) b.volume_evidence = res.is_float ? 2 : 1;
        if (res.root_type == 4) {
            const bool immediate = res.root_param == 0xfd;
            b.host_register = immediate ? immediate_sampler_register(stage, res.table_index) : res.table_index;
            b.host_space = immediate ? kImmediateSamplerSpace : kStaticSamplerSpace;
            memcpy(b.sampler_words, res.words, sizeof b.sampler_words);
        }
        if (res.root_type == 5 || res.root_type == 6) b.host_register = b.host_space = 0xffffffff;  // indexed in the heap
        if (res.root_type == 5) r.resource_heap = true;
        if (res.root_type == 6) r.sampler_heap = true;
        r.bindings.push_back(b);
    }
}

// Root views past their run (translator 132, README.md "Root views past their run (132)"): which root views read past
// the bytes their bind resolved through the raw-window directory (RootFarRouted: emit_hlsl.cpp xl_rf<i>), and why the
// others keep the direct path. After raw_buffers (structured views are dword buffers with a stride then). A routed view
// is a root SRV (class SRV, a raw dword buffer, never written) whose every access is a dword load at
// element 0 (no idxen) and whose every access site proved the descriptor words (lower.cpp note_root_far), in a stage
// the option routes (1: mesh, vertex, pixel; 2: every stage). Option 0 clears every mark: the output before 132.
void root_far_route(ir::Function& f, HwStage stage, uint8_t option) {
    if (!option) {
        for (auto& r : f.resources) r.root_far = RootFarNone;
        return;
    }
    for (auto& b : f.blocks)
        for (auto& s : b.stmts) {
            if (s.res < 0 || (size_t)s.res >= f.resources.size()) continue;
            auto& r = f.resources[s.res];
            if (r.root_type != 1 || r.root_far) continue;
            if (s.op == ir::Opc::BufStore || s.op == ir::Opc::BufAtomic) r.root_far = RootFarWritten;
            else if (s.op != ir::Opc::BufLoad) r.root_far = r.cls == 2 ? RootFarCbv : RootFarAccess;
            else if (!s.a.is_imm(0)) r.root_far = RootFarIndexed;
        }
    const bool stage_routed = option >= 2 || stage == HwStage::MS || stage == HwStage::VS || stage == HwStage::PS;
    bool any = false;
    for (auto& r : f.resources) {
        if (r.root_type != 1 || !r.kind) {
            r.root_far = RootFarNone;
            continue;
        }
        if (r.cls == 2) r.root_far = RootFarCbv;   // (a CBV's reason first: its sites never check descriptor words)
        if (r.root_far) continue;
        if (r.cls != 0 || r.written) r.root_far = RootFarWritten;
        else if (r.kind != 11 || r.stride > 1) r.root_far = RootFarStructured;
        else if (!stage_routed) r.root_far = RootFarStage;
        else r.root_far = RootFarRouted, any = true;
    }
    // the directory and the homes (xl_lookup, xl_homes): the device binds a table header for the draw (kGlobalWindow)
    if (any) f.global_window = true;
}

// Offline programs have no root layout with the number of root constants: declare as many as the code reads (a
// host cbuffer no larger than the title's root constants, which the root signature validation requires).
void trim_root_constants(ir::Function& f) {
    std::vector<uint32_t> need(f.resources.size(), 0);
    std::vector<bool> read_s(256, false);
    for (auto& b : f.blocks)
        for (auto& s : b.stmts) {
            for (const ir::Val* v : {&s.a, &s.b, &s.c, &s.d, &s.e, &s.f, &s.guard, &s.ri, &s.si})
                if (v->k == ir::VK::S && v->n < 256) read_s[v->n] = true;
            for (auto& v : s.x)
                if (v.k == ir::VK::S && v.n < 256) read_s[v.n] = true;
            if (s.op == ir::Opc::CbLoad && s.res >= 0 && f.resources[s.res].root_type == 0) need[s.res] = std::max(need[s.res], s.imm / 4 + 1);
        }
    for (auto& b : f.blocks)
        if (b.cond.k == ir::VK::S && b.cond.n < 256) read_s[b.cond.n] = true;
    for (auto& rc : f.root_consts)
        if (read_s[rc.sreg]) need[rc.res] = std::max(need[rc.res], rc.dword + 1);
    for (size_t i = 0; i < f.resources.size(); i++)
        if (f.resources[i].root_type == 0) f.resources[i].count = std::max<uint32_t>(need[i], 1);
}

// Buffers read as dwords (README.md, section 0, "Buffers are read as dwords"; translator 118, before it "read raw"). The
// console has ONE buffer descriptor for constant buffers, structured, raw and typed buffers; the title places constant
// buffers on 16 bytes (the host's constant buffer views need 256) and puts raw or typeless views where programs read
// "structured" data. So every constant buffer that comes from a descriptor table or the heap, and every structured and
// raw buffer, is a DWORD BUFFER (kind 11): declared (RW)StructuredBuffer<uint> (<int> with signed min/max atomics) at
// the same binding (register t<k> / u<k>, space 100 + parameter), and the device module writes every buffer descriptor
// of those kinds as a structured view of stride 4 that starts at the title view's exact byte (any 4-byte boundary;
// raw views needed 16 bytes, and 405,938 views a world run made off 16 bytes were null before 118). No copy, no
// per-bind work. Root constant-buffer descriptors and root constants stay cbuffers (no view involved); typed buffers
// stay typed. Structured: the byte address is index * stride + offset, as the hardware computes it, read at dword
// (address >> 2). An old translation (ByteAddressBuffer) must never meet these views: the stage cache is keyed by the
// translator version, and the device asserts the version it writes dword views for (src\d3d12_xs\xs_dword_view.h).
// An entry read both as a constant buffer and as a structured/raw buffer is one host resource afterwards; two element
// sizes on one entry cannot be expressed by one raw resource with one stride and are refused by name.
}  // namespace (raw_buffers is declared in translate.h: shader_test checks its M3 rule)
bool raw_buffers(ir::Function& f, std::string& error) {
    for (auto& r : f.resources) {
        if (r.kind == 12) {
            r.kind = 11;  // (stride kept)
        } else if (r.kind == 13 && (r.root_type == 3 || r.root_type == 5)) {
            r.kind = 11, r.cls = 0, r.stride = 0;
        }
    }
    std::vector<int> to(f.resources.size());
    std::vector<bool> buf_ops(f.resources.size(), false);  // the resource has element-addressed accesses (stride used)
    for (auto& b : f.blocks)
        for (auto& s : b.stmts)
            if (s.res >= 0 && (s.op == ir::Opc::BufLoad || s.op == ir::Opc::BufStore || s.op == ir::Opc::BufAtomic) && !s.a.is_imm(0))
                buf_ops[s.res] = true;
    bool merged = false;
    for (size_t i = 0; i < f.resources.size(); i++) {
        to[i] = (int)i;
        auto& r = f.resources[i];
        if (r.root_type != 3 || r.kind != 11) continue;
        for (size_t j = 0; j < i; j++) {
            auto& o = f.resources[j];
            if (to[j] != (int)j || o.root_type != 3 || o.kind != 11 || o.cls != r.cls || o.root_param != r.root_param || o.table_index != r.table_index)
                continue;
            uint32_t rs = buf_ops[i] ? r.stride : 0, os = buf_ops[j] ? o.stride : 0;
            if (rs > 1 && os > 1 && rs != os) {
                error = "one table entry read as buffers with two element sizes";
                return false;
            }
            if ((buf_ops[i] && rs <= 1 && os > 1) || (buf_ops[j] && os <= 1 && rs > 1)) {
                error = "one table entry read as a raw and as a structured buffer by index";
                return false;
            }
            if (rs > 1) o.stride = rs;
            o.written = o.written || r.written;
            o.cb_bytes = std::max(o.cb_bytes, r.cb_bytes);
            buf_ops[j] = buf_ops[j] || buf_ops[i];
            r.kind = 0;  // no longer declared or reflected
            to[i] = (int)j, merged = true;
            break;
        }
    }
    if (merged)
        for (auto& b : f.blocks)
            for (auto& s : b.stmts)
                if (s.res >= 0) s.res = to[s.res];
    // Dword buffers (translator 118): a resource with signed min/max atomics is declared with int elements (the host's
    // InterlockedMin/Max take the element's signedness); one that has both signed and unsigned min/max has no single
    // declaration and is refused by name (gate M3; expected nowhere in the title).
    std::vector<uint8_t> minmax(f.resources.size(), 0);   // 1 unsigned, 2 signed
    for (auto& b : f.blocks)
        for (auto& s : b.stmts) {
            // NUM_RECORDS of a structured buffer whose stride is not a multiple of 4: the device's dword view covers
            // floor(bytes / 4) dwords (a tail is dropped, gate M2), so whole elements cannot be recovered from the view's
            // size (stride 6, one element: 1 dword, 4 / 6 = 0, console 1). Refused by name (Fable audit S1); every
            // load, store and atomic on such a buffer is refused already (lower.cpp "stride is not a multiple of 4").
            if (s.op == ir::Opc::DescWord && s.aux == 4 && s.imm == 2 && s.res >= 0 && f.resources[s.res].kind == 11 &&
                f.resources[s.res].stride > 1 && f.resources[s.res].stride % 4) {
                error = "NUM_RECORDS of a structured buffer whose stride is not a multiple of 4";
                return false;
            }
            // Typed buffer atomics (translator 123, lower.cpp buffer_atomic): the view is declared RWBuffer<uint> on a
            // proven R32_UINT view, which has channel x only; a read of another channel (the console's dst_sel
            // defaults) or a formatted store through the scalar declaration is refused by name.
            if (s.res >= 0 && f.resources[s.res].typed_atomic) {
                const auto& r = f.resources[s.res];
                if ((s.op == ir::Opc::FmtLoad && s.imm) || s.op == ir::Opc::FmtStore || r.d16_uint_view ||
                    r.d16_store_components || r.class_bit >= 0 || r.kind != 10) {
                    error = "typed buffer atomic view also read past channel x, stored with a format or twinned";
                    return false;
                }
            }
            if (s.op == ir::Opc::BufAtomic && s.res >= 0 && f.resources[s.res].kind == 11) {
                const auto at = (ir::Atomic)s.aux;
                if (at == ir::Atomic::MinS || at == ir::Atomic::MaxS) minmax[s.res] |= 2;
                else if (at == ir::Atomic::MinU || at == ir::Atomic::MaxU) minmax[s.res] |= 1;
            }
        }
    for (size_t i = 0; i < f.resources.size(); i++) {
        if (minmax[i] == 3) {
            error = "signed and unsigned min/max atomics on one buffer";
            return false;
        }
        f.resources[i].signed_dwords = minmax[i] == 2;
    }
    return true;
}
namespace {

// Channel class (translator 60, README.md 0 "Channel class"). A compute program's Texture2D read whose loaded values
// gave no evidence of the channel type (only bit tests, moves, stores, or a use after a branch) was declared uint4
// until translator 58: exact for integer views, and refused at recording when the title bound a float view (the
// world's deferred lighting, xs_list.cpp integer_texture_conflict). The register the console's texture unit writes
// holds the view's own result bits either way: the float's bits for UNORM / SNORM / FLOAT views, the integer for UINT
// views. So such a read is declared both ways and the bound view picks: one root constant bit per read, set at
// dispatch from the descriptor's format class (xs_list.cpp bind_channel_classes). The loaded bits are then the view's
// own for every view class and every later use, whatever the code does with them, so no evidence is needed at all.
// Bits are given in (root parameter, table entry) order: the device module packs them per 64-entry slice of a table.
// Full-width stores likewise give the conversion unit the original register bits. Keep fixed declarations where
// store evidence already exists, or where sampling, d16 conversion or atomics determine the lowering.
// Graphics stages (translator 106, F2; built as 101 on 97): the same mechanism for the loads of pixel, vertex and mesh
// programs. A load puts the texture unit's result for the bound view into the register (the float's bits for UNORM /
// SNORM / FLOAT / SRGB / BC views, the integer for UINT views), so with the matching declaration selected the register
// holds the host's conversion of the bound view whatever the code does with it later, evidence or not: the float arm is
// what a float-evidence declaration did before, the uint arm what an integer-evidence declaration did. Bit-exact for
// UINT, FLOAT, UNORM and SNORM views (D3D fixes those conversions); sRGB and BC1-5 decodes are bounded, not fixed to the
// bit, by the specification (audit F4): the device module serves and counts such a twin load as a named conversion,
// refused with XL_UNEMULATED_CONVERT=refuse (xs_list.cpp typed_views_ok, plane Decoded).
// Admitted:
// full-width Texture2D loads (2D coordinates, the form the compute twins have) and typed buffer loads, from a fixed
// root table. Kept as before (declaration by evidence, class check at the draw): sampled, gathered or compared
// textures (the sampler needs float channels), d16 loads (narrow_image: the IR's unpacking already chose a class),
// typed buffers used both ways (mixed: an integer view is required and checked), atomics, stores (stores carry the
// value's evidence into the conversion; F1), tbuffer_load_format (the console converts by the instruction's format,
// not the view's: `instruction_format`, audit F3), other dimensions, heap-indexed views. Unlike compute, loads with evidence
// get twins also in programs with heap-indexed typed views (the compute rule keeps them out because of the viewtype
// recount's DXC stall at compute blob 597c76ae88910ac7; for graphics measured: the world's forward pixel programs
// 8ee46273 / 1b6788e0 / 916f82c8 compile in the same 6-11 s with and without their twins, and the census compiles
// every graphics program). Open loads come first. Each stage numbers its twins in (root parameter, entry) order inside its own
// band of the root dword (xshader.h channel_class_base): the pixel stage from bit 0, the vertex / mesh stage from bit
// 16, 16 bits each; twins beyond the band keep their single declaration (and the draw-time class check).
void graphics_channel_classes(ir::Function& f, HwStage stage) {
    std::vector<bool> loaded(f.resources.size(), false), other(f.resources.size(), false);
    for (auto& b : f.blocks)
        for (auto& s : b.stmts) {
            if (s.res < 0) continue;
            // anything else on the resource (a sample, a size query, a 1D or 3-coordinate load): no twin
            if (s.op == ir::Opc::FmtLoad || (s.op == ir::Opc::ImgLoad && s.aux != 1 && s.x.empty())) loaded[s.res] = true;
            else other[s.res] = true;
        }
    std::vector<int> open, extra;
    for (size_t i = 0; i < f.resources.size(); i++) {
        auto& r = f.resources[i];
        r.class_bit = r.volume_format_bit = r.volume_unorm8_bit = -1;
        if (r.cls != 0 || !loaded[i] || other[i] || (r.kind != 2 && r.kind != 10) || r.root_type != 3 ||
            r.root_param >= 64 || r.narrow_image || r.sampled || r.atomic || r.mixed || r.float_fallback || r.instruction_format ||
            r.d16_uint_view || r.d16_store_components || r.compare || r.typed_atomic) continue;
        if (r.is_float < 0) open.push_back((int)i);
        else extra.push_back((int)i);
    }
    const size_t limit = channel_class_limit(stage);
    if (open.size() < limit) {
        const size_t available = (std::min)(extra.size(), limit - open.size());
        open.insert(open.end(), extra.begin(), extra.begin() + available);
    } else {
        open.resize(limit);
    }
    std::sort(open.begin(), open.end(), [&](int a, int b) {
        const auto &x = f.resources[a], &y = f.resources[b];
        return x.root_param != y.root_param ? x.root_param < y.root_param : x.table_index < y.table_index;
    });
    const uint32_t base = channel_class_base(stage);
    for (size_t k = 0; k < open.size(); ++k) f.resources[open[k]].class_bit = (int8_t)(base + k);
}

// Compute twins for every fixed-table typed view whose arms are exact (translator 104, F1; ROOTCAUSE.md 5 of
// claude-imgchain). The argument of translator 60 holds for every full-width typed access, not only for Texture2D reads
// without evidence: a typed load puts the bound view's result bits into the register (the float's bits for UNORM /
// SNORM / FLOAT views, the integer for UINT views), a typed store hands the register's 32-bit words to the view's
// conversion (read as floats by a float view, as integers by an integer view). Neither depends on what the code does
// with the bits, so evidence (the first use, lower.cpp note_channel_type) only guessed the declaration; with both
// declarations and the bound view selecting, each arm is exactly what a single declaration of the bound view's class
// did before (the class check at dispatch accepted those), and the other arm is never executed in that dispatch. So
// admitted, besides translator 60's open Texture2D reads:
// - loads and stores WITH evidence (a store's raw register words go to either arm, emit_hlsl.cpp store_twin), also d16
//   stores (the halves: the integer arm zero-extended, the float arm widened bit for bit (xl_half_to_float, translator 114; before f16tof32));
// - UAVs that are both read and written (one bit: every access of the view goes through the same arm);
// - Texture1D / 1D array / 2D array SRVs and UAVs, Texture3D SRVs, typed buffers (FmtLoad / FmtStore);
// - textures whose values the code uses both as floats and as integers (`mixed`): lower.cpp no longer refuses them
//   while lowering, the twin makes the conflict moot (the loaded bits are the view's own); without a twin (sampled,
//   d16, atomic, out of bits) translate_program refuses them as before (mixed_texture_refusal);
// - programs that also have heap-indexed typed views (their fixed-table views were kept out by translator 88 after the
//   viewtype recount stalled in DXC at blob 597c76ae88910ac7: measured, that 3.4 MB paired-form program does not finish
//   in DXC within 20 minutes WITHOUT its two twins either; the stall is the program's, not the twins').
// Kept as before: sampled / gathered / compared / atomic / d16-read / float-fallback views (the IR already chose a class),
// typed buffers read or written by tbuffer_* (MTBUF: the instruction's format converts, not the view's),
// cube views, Texture3D UAVs that are read (the volume packing selector covers stores only), Texture3D stores only
// through the volume selector (translator 95, both bits; since 107 also with evidence, whose class translator 111
// reflects in Binding::volume_evidence so that the device serves it on a view of that class as 106's single declaration
// was served, also where the selector has no exact packing proof). Order when the 32 bits do not suffice: mixed textures first
// (without a twin the program is refused), then open loads, then volumes (two bits each), then the rest; views without
// a bit keep their evidence declaration and the dispatch-time class check.
void channel_classes(ir::Function& f, HwStage stage, FloatTable forced, bool volumes_enabled) {
    if (stage == HwStage::PS || stage == HwStage::VS || stage == HwStage::MS) return graphics_channel_classes(f, stage);
    if (stage != HwStage::CS) return;
    const size_t n = f.resources.size();
    std::vector<bool> loaded(n, false), other(n, false);
    for (auto& b : f.blocks)
        for (auto& s : b.stmts) {
            if (s.res < 0) continue;
            switch (s.op) {
                case ir::Opc::ImgLoad: case ir::Opc::FmtLoad: loaded[s.res] = true; break;
                // stores go through the selected arm; a size query or descriptor word reads the view's shape only
                case ir::Opc::ImgStore: case ir::Opc::FmtStore: case ir::Opc::ImgInfo: case ir::Opc::DescWord: break;
                default: other[s.res] = true; break;
            }
        }
    // XS_TWINS_EVIDENCE_FIXED=1 (tests only, read at each call like XS_STORE_TYPE_LOCAL): a view with evidence keeps
    // its single declaration, as before 104, so that shader_test can still see what the evidence analysis decided
    const char* fixed = getenv("XS_TWINS_EVIDENCE_FIXED");
    const bool evidence_fixed = fixed && fixed[0] == '1';
    std::vector<int> mixed, open, extra, volumes;
    for (size_t i = 0; i < n; i++) {
        auto& r = f.resources[i];
        r.class_bit = r.volume_format_bit = r.volume_unorm8_bit = -1;
        if (evidence_fixed && r.is_float >= 0 && !r.mixed) continue;
        const bool texture = r.kind == 1 || r.kind == 2 || r.kind == 4 || r.kind == 6 || r.kind == 7;
        if (r.cls > 1 || (!texture && r.kind != 10) || r.root_type != 3 || r.root_param >= 64) continue;
        const bool load = loaded[i], store = r.cls == 1 && r.written;
        const bool force_float = r.root_param == forced.parameter && r.table_index < 64 &&
                                 (forced.slots & (1ull << r.table_index));
        // XS_TWIN_WHY=1 (diagnostic, stderr): why a fixed-table typed view gets no twin
        static const bool why = getenv("XS_TWIN_WHY") != nullptr;
        if (why && !(r.kind == 4 && r.cls == 1 && store && !load))
            fprintf(stderr, "xshader twin? root %u entry %u cls %u kind %u: load %d store %d other %d forced %d d16 %d sampled %d atomic %d fallback %d d16-buffer %d %d compare %d mtbuf %d mixed %d evidence %d\n",
                    r.root_param, r.table_index, r.cls, r.kind, (int)load, (int)store, (int)other[i], (int)force_float,
                    (int)r.narrow_image, (int)r.sampled, (int)r.atomic, (int)r.float_fallback, (int)r.d16_uint_view,
                    (int)r.d16_store_components, (int)r.compare, (int)r.instruction_format, (int)r.mixed, (int)r.is_float);
        if (other[i]) continue;
        // narrow_image: d16 loads shaped their results by the class (image_results); d16 stores carry the halves and
        // the emitter gives each arm its form (lower.cpp store_values, translator 104), so only a read view is kept out
        if (!(load || store) || force_float || (r.narrow_image && load) || r.sampled || r.atomic || r.float_fallback ||
            r.d16_uint_view || r.d16_store_components || r.compare || r.instruction_format || r.computed_image ||
            r.typed_atomic) continue;
        // a Texture2D used both ways that translator 100's exact R32_UINT proof covers keeps that proof (main 106's
        // behaviour, with its descriptor identity check at submission, xstest --mixed-view case 5); twins take the rest
        if (r.mixed && r.mixed_uint_proof) continue;
        if (r.kind == 4 && r.cls == 1) {   // a Texture3D UAV: stores only, through the volume selector
            // With evidence too (translator 107). The selector's admission at dispatch (xs_list.cpp typed_views_ok)
            // wants an exact_volume_format view; a store with evidence was served by 106 on any view of its evidence
            // class (single declaration + class check), so translator 111 reflects that class (Binding::volume_evidence,
            // below) and the device serves such a slot without the packing proof when the view's class is the
            // evidence's. Without it 107 refused the RGBA16F grading LUT bakes 106 ran (2d8a4555f7c9a761,
            // c49e7f1fe8701788, 20ec1147d93d77a4, 48749b890448f511, 21bc07bc9cb4aa15): LUT zero, every frame black
            // (xl-scratch claude-black107, AUDIT-fable of ctwins B1).
            if (store && !load && volumes_enabled) volumes.push_back((int)i);
            continue;
        }
        if (r.mixed && texture) mixed.push_back((int)i);
        else if (load && !store && r.is_float < 0 && !r.mixed) open.push_back((int)i);
        else extra.push_back((int)i);
    }
    std::vector<int> chosen;
    auto take = [&](const std::vector<int>& from, size_t cost) {
        for (int i : from)
            if (chosen.size() + cost <= kMaxChannelClasses) chosen.push_back(i);
    };
    take(mixed, 1);
    take(open, 1);
    // volumes all or none (their format bits are numbered from the top by count, check_twins)
    unsigned format = kMaxChannelClasses;
    if (!volumes.empty() && chosen.size() + 2 * volumes.size() <= kMaxChannelClasses) {
        format = first_volume_format_bit((unsigned)volumes.size());
        chosen.insert(chosen.end(), volumes.begin(), volumes.end());
    }
    const size_t room = kMaxChannelClasses - (format == kMaxChannelClasses ? 0u : (unsigned)volumes.size());
    for (int i : extra)
        if (chosen.size() < room) chosen.push_back(i);
    std::sort(chosen.begin(), chosen.end(), [&](int a, int b) {
        const auto &x = f.resources[a], &y = f.resources[b];
        return x.root_param != y.root_param ? x.root_param < y.root_param : x.table_index < y.table_index;
    });
    // translator 114 (vol32): the 8-bit UNORM selectors, below the format bits, only when every volume gets one in the
    // room left after every other twin (so no program loses a twin it had in 113)
    const unsigned nvol = format == kMaxChannelClasses ? 0u : (unsigned)volumes.size();
    unsigned unorm8 = nvol && chosen.size() + 2 * nvol <= kMaxChannelClasses ? first_volume_unorm8_bit(nvol) : kMaxChannelClasses;
    for (size_t k = 0; k < chosen.size(); ++k) {
        auto& r = f.resources[chosen[k]];
        r.class_bit = (int8_t)k;
        if (r.kind == 4 && r.cls == 1) {
            r.volume_format_bit = (int8_t)format++;
            if (unorm8 < kMaxChannelClasses) r.volume_unorm8_bit = (int8_t)unorm8++;
        }
    }
}

// A texture whose values the code uses both as floats and as integers is exact only through twins (lower.cpp
// note_channel_type defers its refusal to here since translator 104): without a bit it is refused as before.
// A sampled one (the sampler needs a float view anyway) is declared with float channels instead: on the float view the
// dispatch check then requires, its loads give the view's float bits whatever the code does with them.
const char* mixed_texture_refusal(ir::Function& f) {
    static const bool why = getenv("XS_TWIN_WHY") != nullptr;
    for (auto& r : f.resources) {
        if (!r.mixed || r.kind == 10) continue;
        if (r.class_bit >= 0) {
            f.mixed_resolved = true;
            continue;
        }
        if (r.sampled && !r.narrow_image && !r.atomic && !r.compare) {
            r.mixed = false, r.is_float = 1;
            f.mixed_resolved = true;
            continue;
        }
        // translator 100's proof (the uint declaration on an exact R32_UINT view, d32 X access only), as on main 106;
        // channel_classes gives such a texture no twin
        if (r.mixed_uint_proof) continue;
        if (why)
            fprintf(stderr, "xshader mixed, no twin: root type %u root %u entry %u cls %u kind %u d16 %d sampled %d atomic %d\n",
                    r.root_type, r.root_param, r.table_index, r.cls, r.kind, (int)r.narrow_image, (int)r.sampled, (int)r.atomic);
        return "typed resource whose values the code uses both as floats and as integers";
    }
    return nullptr;
}

}  // namespace

const char* model_name(Model m) {
    switch (m) {
        case Model::Lane: return "lane";
        case Model::Wave: return "wave";
        case Model::Paired: return "paired";
        case Model::Hybrid: return "hybrid";
    }
    return "?";
}

bool parse_float_table(const char* text, FloatTable& table) {
    const char* end = text + strlen(text);
    FloatTable result;
    auto root = std::from_chars(text, end, result.parameter);
    if (root.ec != std::errc{} || root.ptr == end || *root.ptr != ':' || result.parameter >= 64) return false;
    auto slots = std::from_chars(root.ptr + 1, end, result.slots, 16);
    if (slots.ec != std::errc{} || slots.ptr != end || !result.slots) return false;
    table = result;
    return true;
}

Translation translate_program(const Container& c, const Program& g, const Options& options, bool compiler_retry) {
    const int force_model = options.force_model;
    // DXC may reject a paired result and retry it with a forced wave model.
    // Only a caller's explicit model selection opts into unmeasured test forms.
    const bool explicit_model = force_model >= 0 && !compiler_retry;
    const FloatTable table = options.float_table;
    Translation t;
    ir::Function f;
    bool needs_wave = false, retry_verdict = false;
    std::string lane_error;
    bool done = false;
    const bool per_lane_forced = force_model == (int)Model::Paired || force_model == (int)Model::Hybrid;
    // These native samples take gradients across four consecutive lanes. A single
    // host wave executes both halves with a uniform scalar PC and intact quads.
    if (g.paired_derivatives && ((!per_lane_forms_enabled() && force_model < 0) ||
        (force_model >= 0 && force_model != (int)Model::Paired) || g.wave32 ||
        g.threads[0] * g.threads[1] * g.threads[2] != 64 || !paired_layout_confirmed(32))) {
        t.error = "compute implicit derivatives require one qualified paired wave";
        return t;
    }
    if (!g.paired_derivatives && (force_model == -1 || force_model == (int)Model::Lane)) {
        // The lane model first: it is the fast one. It is exact when no lane looks at another (README.md).
        if (lower_program(g, false, f, t.instructions, lane_error, needs_wave, &c.isg, &c.osg, options.runtime_samplers,
                          &retry_verdict, explicit_model && force_model == (int)Model::Lane)) {
            uint32_t total = f.threads[0] * f.threads[1] * f.threads[2];
            done = true;
            if (f.lds_dwords && total <= f.wave_size) {
                // The whole group is one native wave: the compiler dropped the barriers. Put them back, or
                // leave the program to the wave model.
                std::string why;
                if (!restore_lds_order(f, why)) {
                    done = false, needs_wave = true;
                    lane_error = why;
                }
            }
        }
        // graphics stages have no wave model: their lane-model refusal is the verdict
        if (!done && (!needs_wave || force_model == (int)Model::Lane || g.stage != HwStage::CS)) {
            t.error = lane_error;
            return t;
        }
    }
    if (!done) {
        std::string wave_error;
        bool dummy = false;
        f = ir::Function{};
        if (!lower_program(g, true, f, t.instructions, wave_error, dummy, &c.isg, &c.osg, options.runtime_samplers)) {
            t.error = wave_error;
            return t;
        }
        if (!lane_error.empty()) t.refl.model_note = "lane model: " + lane_error;
        if (retry_verdict) f.wave_by_path_proof = true;  // (translator 109: lower.h RetryOrder)
        if (force_model != (int)Model::Wave && f.compute_wave_number) {
            t.error = "compute TG_SIZE wave number requires an unmeasured software-wave dispatch";
            return t;
        }
    }
    // The width query itself is exact (three wave forms in the GPU fixture),
    // but the material EIs that now lower are enormous, and their actual
    // indirect dispatch sizes and GPU time are unmeasured. Do not even emit
    // their multi-MiB text in a default translation. Explicit model selection
    // is the test-only route, not a runtime performance exception.
    if (f.wave_heap_width && !explicit_model) {
        t.error = "wave heap image width: material indirect dispatch GPU time not measured";
        return t;
    }
    if (f.wave && f.vcc_table_pointer && !explicit_model) {
        t.error = "VCC table pointer: wave dispatch GPU time not measured";
        return t;
    }
    if (f.wave && f.pc_scalar_table && !explicit_model) {
        t.error = "uniform scalar PC table: wave dispatch GPU time not measured";
        return t;
    }
    if (f.lds_append && !explicit_model) {
        t.error = "ds_append: wave dispatch GPU time not measured";
        return t;
    }
    if (!done && f.unsigned_nc_clamp && !explicit_model) {
        t.error = "unsigned NC clamp: wave dispatch GPU time not measured";
        return t;
    }
    if (!done && !explicit_model && std::any_of(f.blocks.begin(), f.blocks.end(), [](const ir::Block& b) {
        return std::any_of(b.stmts.begin(), b.stmts.end(), [](const ir::Stmt& s) { return s.op == ir::Opc::GlobalAtomicFmin; });
    })) {
        t.error = "global_atomic_fmin: wave dispatch GPU time not measured";
        return t;
    }
    if (g.offline) trim_root_constants(f);
    if (!raw_buffers(f, t.error)) return t;
    root_far_route(f, g.stage, options.root_far);
    if (force_model < 0 && (f.compute_wave_number || f.compute_group_base)) {
        for (const auto& r : f.resources) {
            if (r.cls == 1 && r.kind == 2 && r.written && r.is_float < 0) {
                t.error = "compute TG_SIZE program has an unproved typed Texture2D store at root " +
                          std::to_string(r.root_param) + " entry " + std::to_string(r.table_index);
                return t;
            }
        }
    }
    if (table.slots) {
        uint64_t found = 0;
        for (auto& r : f.resources) {
            if (r.root_type != 3 || r.root_param != table.parameter || r.table_index >= 64 ||
                !(table.slots & (uint64_t(1) << r.table_index))) continue;
            // Reinterpret only an unresolved full-width Texture2D load. A half-width load,
            // sampler, atomic or integer use already shaped the IR and cannot be retyped here.
            if (r.cls || r.kind != 2 || r.is_float >= 0 || r.atomic || r.sampled || r.mixed) continue;
            r.is_float = 1;
            found |= uint64_t(1) << r.table_index;
        }
        if ((g.stage != HwStage::CS && g.stage != HwStage::MS) || !g.offline || found != table.slots) {
            t.error = "float-table evidence does not match unresolved offline compute or mesh Texture2D inputs";
            return t;
        }
    }
    uint64_t lds_tables = 0, volume_tables = 0;
    for (const auto& r : f.resources) {
        if (r.lds_texture_input && r.is_float < 0) lds_tables |= 1ull << r.root_param;
        if (r.float_fallback && r.cls == 1 && r.kind == 4 && r.is_float < 0) volume_tables |= 1ull << r.root_param;
    }
    for (auto& r : f.resources) {
        if (r.lds_texture_input) r.float_fallback |= !!(volume_tables & (1ull << r.root_param));
        if (r.float_fallback && r.cls == 1) r.float_fallback &= !!(lds_tables & (1ull << r.root_param));
        r.float_fallback &= r.is_float < 0 && !r.sampled && !r.atomic && !r.mixed;
        if (r.float_fallback) r.is_float = 1;
    }
    const bool volume_classes = g.offline && (!f.wave || explicit_model ||
        (g.wave32 && g.threads[0] * g.threads[1] * g.threads[2] == 32));
    channel_classes(f, g.stage, table, volume_classes);
    if (const char* why = mixed_texture_refusal(f)) {
        t.error = why;
        return t;
    }
    // Cross-lane compute (README.md 11.11, 11.7's rule with the paired form first): the paired form where the host-wave
    // layout is confirmed for the group's host size, else the hybrid form, else the wave model. Each form's emission
    // proves its own preconditions and says why when it does not apply.
    std::string per_lane_hlsl;
    if (f.wave && (per_lane_forced || (force_model == -1 && per_lane_forms_enabled()))) {
        const uint32_t total = f.threads[0] * f.threads[1] * f.threads[2], waves = (total + f.wave_size - 1) / f.wave_size;
        std::string note = t.refl.model_note;
        auto add = [&](const std::string& s) { note += (note.empty() ? "" : "; ") + s; };
        // README.md 11.24 (audit M2): an admitted f16 tile program tries the hybrid form first and then the paired form
        // with all of the paired form's own gates, exactly as with XS_TILE_HYBRID=0; a hybrid text that is held back or
        // not emitted keeps the measured paired form instead of falling to the wave model.
        const bool hybrid_first = g.tile_hybrid && !per_lane_forced;
        const int forms[2] = {hybrid_first ? 2 : 1, hybrid_first ? 1 : 2};
        for (int form : forms) {
            if (force_model == (int)Model::Paired && form != 1) continue;
            if (force_model == (int)Model::Hybrid && form != 2) continue;
            if (g.stage != HwStage::CS) {
                add("per-lane forms: not a compute program");
                break;
            }
            if (form == 1 && !per_lane_forced && g.gi_hybrid) {
                add("paired: the GI filter, admitted to the hybrid form (README 11.25)");
                continue;
            }
            if (form == 1 && !per_lane_forced && !paired_layout_confirmed(waves * 32)) {
                add("paired: the host-wave layout of " + std::to_string(waves * 32) + " threads is not confirmed");
                continue;
            }
            if (form == 2 && !per_lane_forced && total < 8) {
                add("hybrid: fewer than 8 threads");
                continue;
            }
            f.form = (uint8_t)form;
            EmitInfo info;
            std::string text = emit_hlsl(f, c, g, &info);
            // The admitted tile programs of 11.24 are measured with their one g-loop: not held back, but only while the
            // text has the measured structure, one g-loop and the measured number of order sites (audit M1, the same pin
            // as gifilter's S1). Any other hybrid text of these keys, with or without g-loops, is not taken; the paired
            // form follows.
            if (form == 2 && hybrid_first && !text.empty() && (info.gloops != 1 || info.sites != g.tile_hybrid_sites)) {
                add("hybrid: the f16 tile program's text is not the measured one (" + std::to_string(info.gloops) + " g-loops, " +
                    std::to_string(info.sites) + " sites; measured 1 and " + std::to_string(g.tile_hybrid_sites) +
                    "), held back (README 11.15, 11.24)");
                f.form = 0;
                continue;
            }
            // (the GI filter programs of 11.25 are measured with their one g-loop: not held back, but only while the text
            // has the measured structure, one g-loop and the measured number of order sites; audit S1 of gifilter)
            const bool gi_measured = form == 2 && g.gi_hybrid && info.gloops == 1 && info.sites == g.gi_hybrid_sites;
            const bool tile_measured = form == 2 && hybrid_first;
            if (!text.empty() && info.gloops && !per_lane_forced && !per_lane_gloops_enabled() && !gi_measured &&
                !tile_measured) {
                // README.md 11.15: group barriers inside loops (g-loops) hung the RTX 5080: the paired form of
                // f08d0079ef441f30 at one group in a fixture, and a warm title run with hybrid g-loop programs. Until that
                // is understood, a program whose per-lane form needs g-loops stays in the wave model.
                if (form == 2 && g.gi_hybrid)
                    add("hybrid: the GI filter's text is not the measured one (" + std::to_string(info.gloops) + " g-loops, " +
                        std::to_string(info.sites) + " sites; measured 1 and " + std::to_string(g.gi_hybrid_sites) +
                        "), held back (README 11.15, 11.25)");
                else
                    add(std::string(form == 1 ? "paired" : "hybrid") + ": group barriers inside loops (g-loops), held back (README 11.15)");
                f.form = 0;
                continue;
            }
            if (!text.empty()) {
                if (tile_measured) add("hybrid: an f16 tile program with its measured text, admitted to the hybrid form (README 11.24)");
                per_lane_hlsl = std::move(text);
                t.refl.sites = info.sites, t.refl.gloops = info.gloops;
                t.refl.barrier_loops = info.barrier_loops;
                break;
            }
            f.form = 0;
            add(std::string(form == 1 ? "paired: " : "hybrid: ") + info.error);
            if (per_lane_forced) {
                t.error = std::string(form == 1 ? "paired form: " : "hybrid form: ") + info.error;
                return t;
            }
        }
        t.refl.model_note = note;
    }
    if (g.paired_derivatives && (f.form != 1 || t.refl.sites || t.refl.gloops)) {
        t.error = "compute implicit derivatives require one paired wave without group synchronization";
        return t;
    }
    if (f.needs_paired_cube && (f.form != 1 || t.refl.sites || t.refl.gloops)) {
        t.error = "cube instructions require a qualified single paired wave without group barriers (XS_IMAGES_WAVE=1 opts in)";
        return t;
    }
    if (f.needs_per_lane_form && f.wave && !f.form && !explicit_model) {
        t.error = "translator 109 forms (gathers with texel offsets or a level, s_flbit_i32_b64) in the software wave model (GPU time per dispatch not measured; XS_IMAGES_WAVE=1 opts in)";
        return t;
    }
    if (f.wave_by_path_proof && f.wave && !f.form && !explicit_model) {
        t.error = "translator 109 path proof (a guarded scalar read in the wave model, or a lane retry past its path refusal to a cross-lane operation) in the software wave model (GPU time per dispatch not measured)";
        return t;
    }
    if (f.compute_group_base && f.wave && !f.form && !explicit_model) {
        t.error = "compute group-index base requires an unmeasured software-wave dispatch";
        return t;
    }
    if (f.packed_fmac_literal && f.wave && !f.form && !explicit_model) {
        t.error = "packed FP16 FMA literal requires an unmeasured software-wave dispatch";
        return t;
    }
    if (f.dpp_f16_add && !explicit_model) {
        // Title compute 6dcac2e79d7af95d: paired, zero group barriers, 122
        // groups measured with exact synthetic rows (9.5 us median), and
        // 256 groups (10.7 us). All other texts/forms remain refused.
        // The runtime also checks the measured DXIL bytes, not just this text.
        // Do not bind the timing to the translator's version comment. Keep
        // the native hash and every byte of executable text in the key.
        constexpr xl::ContentKey measured{0x1f27bb5c46f0c455ull, 0x0685866d40fa4a7cull};
        const size_t source_body = per_lane_hlsl.find(" from a console program");
        if (f.form != 1 || t.refl.sites || t.refl.gloops ||
            source_body == std::string::npos ||
            xl::content_key(per_lane_hlsl.data() + source_body, per_lane_hlsl.size() - source_body) != measured) {
            t.error = "v_add_f16 DPP: paired program text has no title-size GPU timing";
            return t;
        }
    }
    // CONTRIBUTING.md performance gate: a program translator 104 enables by resolving a texture used both ways (refused before)
    // that runs in the wave model has no measured GPU time yet (the world's lighting filter c1e17366c670a0f1 is one):
    // refused by name unless XS_MIXED_WAVE=1 (mixed_wave_enabled, part of the stage cache key).
    if (f.mixed_resolved && f.wave && !f.form && !explicit_model && !mixed_wave_enabled()) {
        t.error = "texture used both as floats and as integers in an unmeasured software-wave dispatch (XS_MIXED_WAVE=1 opts in)";
        return t;
    }
    // Keep the original checked uint declaration if this dispatch needs software waves.
    // An integer destination can still run. The recorder refuses a float volume as before.
    if (!explicit_model && f.wave && f.form != 1 && volume_classes &&
        std::any_of(f.resources.begin(), f.resources.end(), [](const auto& r) { return r.volume_format_bit >= 0; })) {
        channel_classes(f, g.stage, table, false);
        if (const char* why = mixed_texture_refusal(f)) {
            t.error = why;
            return t;
        }
        if (f.form) {
            EmitInfo again;
            per_lane_hlsl = emit_hlsl(f, c, g, &again);
            if (per_lane_hlsl.empty()) {
                t.error = "emitter: " + again.error;
                return t;
            }
        }
    }
    reflect(f, g.stage, t.refl);
    if (f.early_depth && t.refl.writes_depth) {
        t.error = "DEPTH_BEFORE_SHADER with a program that exports depth";
        return t;
    }
    if (g.stage == HwStage::PS && !(g.db_shader_control & (1u << 10)) && has_memory_stores(f)) {
        t.error = "pixel program with memory stores without EXEC_ON_NOOP";
        return t;
    }
    // signatures the back end cannot express yet are refused here, by name
    if (g.stage == HwStage::VS || g.stage == HwStage::PS) {
        // pixel inputs: the front face arrives in a register of its own (and is a translated entry value)
        for (auto& el : g.stage == HwStage::VS ? c.osg : c.isg)
            if (el.sysval != 0 && el.sysval != 1 && !(g.stage == HwStage::PS && el.sysval == 9) && el.sysval != 2 && el.sysval != 3) {
                t.error = "signature element " + el.name + " is a system value other than the position";
                return t;
            }
        if (g.stage == HwStage::VS)
            for (auto& el : c.isg)
                if (el.sysval != 0 && el.sysval != 6) {
                    t.error = "vertex input " + el.name + " is a system value";
                    return t;
                }
    }
    if (f.form) {
        t.hlsl = std::move(per_lane_hlsl);
    } else {
        EmitInfo emitted;
        t.hlsl = emit_hlsl(f, c, g, &emitted);
        if (t.hlsl.empty()) {   // a statement the emitter refused by name (emit_hlsl.cpp Hlsl::refusal)
            t.error = "emitter: " + emitted.error;
            return t;
        }
    }
    t.profile = shader_profile(f);
    t.entry = "main";
    t.statements = f.statements;
    t.ok = true;
    return t;
}

}  // namespace xs
