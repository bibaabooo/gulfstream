// xshader: command-line front end of the shader translator.
//   xshader dump <file>                 container, programs, binding tables
//   xshader disasm <file>               every instruction of every program
//   xshader translate <file> -o <out.hlsl> [--stage-info]
//   xshader census <file or folder>...  which opcodes, entry patterns and wave sizes occur, by frequency
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "gfx10.h"
#include "lower.h"
#include "translate.h"
#include "xl_content_key.h"
#include "xs_container.h"
#include "xshader.h"

using namespace xs;

namespace {

bool load(const char* path, Container& c) {
    std::vector<uint8_t> file;
    if (!read_file(path, file)) {
        fprintf(stderr, "xshader: cannot read %s\n", path);
        return false;
    }
    if (!read_container(std::move(file), c)) {
        fprintf(stderr, "xshader: %s: %s\n", path, c.error.c_str());
        return false;
    }
    return true;
}

void hex16(const uint8_t* p) {
    for (int i = 0; i < 16; i++) printf("%02x", p[i]);
}

int cmd_dump(const char* path) {
    Container c;
    bool ok = load(path, c);
    printf("container %s: %zu bytes, digest ", path, c.file.size());
    hex16(c.digest);
    printf("\n");
    if (c.has_hash) {
        printf("shader hash (HASH part, the cache key): ");
        hex16(c.hash);
        printf("\n");
    }
    for (auto& p : c.parts) printf("  part %s  offset %#x  size %#x\n", p.fourcc, p.offset, p.size);
    printf("DXIL program header: version %#x (kind %u, shader model %u.%u)\n", c.program_version,
           c.program_version >> 16, c.program_version >> 4 & 0xf, c.program_version & 0xf);
    for (auto& e : c.xdat) {
        const char* what = e.kind == 0x0d   ? "native programs, zlib-packed (XBCH)"
                           : e.kind == 0x0c ? "native programs, stored"
                           : e.kind == 0x07 ? "DXIL program (bitcode or its stub)"
                           : e.kind == 0x0a ? "compiler options (xbop)"
                           : e.kind == 0x10 ? "shader hash"
                           : e.kind == 0x12 ? "16 bytes, meaning unknown"
                                            : "unknown";
        printf("  XDAT kind %#04x  offset %#x  size %#x  %s\n", e.kind, e.offset, e.size, what);
    }
    for (int k = 0; k < 2; k++)
        for (auto& el : k ? c.osg : c.isg)
            printf("  %s signature: %s%u register %u mask %#x type %s%s\n", k ? "output" : "input", el.name.c_str(), el.index, el.reg, el.mask,
                   el.comp_type == 3 ? "float" : el.comp_type == 2 ? "int" : "uint", el.sysval ? " (system value)" : "");
    if (!ok) return 1;
    printf("native blob: %zu bytes, %zu program(s)\n", c.native.size(), c.programs.size());
    for (auto& g : c.programs) {
        printf("\nprogram %s \"%s\" (record at %#llx)\n", hw_stage_name(g.stage), g.name.c_str(), g.record_offset);
        printf("  code %zu bytes, wave%d, %u VGPRs, %u SGPRs, LDS %u bytes, float mode %#x, flags %#x\n", g.code.size(),
               g.wave32 ? 32 : 64, g.num_vgprs, g.num_sgprs, g.lds_bytes, g.float_mode, g.flags);
        printf("  user data: %u dwords arrive in s0..s%u\n", g.top_user_dword, g.top_user_dword ? g.top_user_dword - 1 : 0);
        if (g.stage == HwStage::CS) {
            uint32_t r = g.pgm_rsrc2;
            printf("  compute: threads %ux%ux%u, PGM_RSRC2 %#x: user_sgpr %u, tgid %c%c%c, tg_size %u, tidig_comp_cnt %u, "
                   "lds_size %u\n",
                   g.threads[0], g.threads[1], g.threads[2], r, r >> 1 & 0x1f, r >> 7 & 1 ? 'x' : '-',
                   r >> 8 & 1 ? 'y' : '-', r >> 9 & 1 ? 'z' : '-', r >> 10 & 1, r >> 11 & 3, r >> 15 & 0x1ff);
        }
        if (g.uses_fetch_shader) printf("  calls the vertex fetch routine whose address is in s[%u:%u]\n", g.fetch_reg, g.fetch_reg + 1);
        for (auto& v : g.vs_in) printf("  vertex input: signature row %u mask %#x in v%u..v%u\n", v.row, v.mask, v.vgpr, v.vgpr + v.last_channel);
        for (auto& v : g.vs_out) printf("  vertex output: exp param%u carries signature row %u\n", v.param, v.row);
        for (auto& v : g.ps_in)
            printf("  pixel input: attr%u is signature row %u mask %#x%s\n", v.attr, v.row, v.mask, v.flags & 1 ? " flat" : "");
        if (g.stage == HwStage::PS) {
            printf("  pixel: SPI_PS_INPUT_ADDR %#x, DB_SHADER_CONTROL %#x, export patch %u dwords\n", g.ps_input_addr, g.db_shader_control, g.patch_dwords);
            for (int m = 0; m < 8; m++)
                if (g.patches[m].offset_dwords >= 0) printf("    target %d: export code at +%#x\n", m, g.patches[m].offset_dwords * 4);
        }
        printf("  root signature layout (%zu):\n", g.root_layout.size());
        for (auto& l : g.root_layout)
            printf("    %-22s table+%u dwords, %u user regs, base register %u, user dword %u (s%u), root slot %u\n",
                   root_type_name(l.root_type), l.table_offset_dwords, l.num_user_regs, l.base_register, l.user_dword,
                   l.user_dword, l.root_slot);
        printf("  used resources (%zu):\n", g.used.size());
        for (auto& u : g.used)
            printf("    %-4s via %-22s table+%u dwords, register %u, stride %u, %u descriptor dwords, user dword %u, "
                   "root slot %u\n",
                   resource_type_name(u.resource_type), root_type_name(u.root_type), u.table_offset_dwords,
                   u.lower_bound, u.stride, u.descriptor_dwords, u.user_dword, u.root_slot);
        printf("  descriptor loads named by the compiler (%zu):\n", g.loads.size());
        for (auto& l : g.loads)
            printf("    code+%#06x loads %s %s register %u space %u\n", l.code_offset, resource_class_name(l.resource_class),
                   resource_kind_name(l.resource_kind), l.index, l.space);
        for (auto& n : g.notes) printf("  TODO %s\n", n.c_str());
    }
    return 0;
}

bool accc_parts(const std::vector<uint8_t>& f, std::span<const uint8_t>& packet, std::span<const uint8_t>& code, std::span<const uint8_t>& meta);
int cmd_disasm(const char* path, bool accc = false) {
    Container c;
    std::vector<uint8_t> raw;
    std::span<const uint8_t> pk, cd, mt;
    if (accc && read_file(path, raw) && accc_parts(raw, pk, cd, mt)) {
        // the ACO cook inside an own container (xshader offline --accc)
        c.native.assign(cd.begin(), cd.end());
        Program g;
        g.code = std::span<const uint8_t>(c.native.data(), c.native.size() & ~size_t(3));
        g.name = "ACO cook";
        c.programs.push_back(g);
    } else if (read_file(path, raw) && raw.size() >= 4 && memcmp(raw.data(), "DXBC", 4) != 0) {
        // not a container: the code of an offline pipeline's stage (<name>.<stage>.gpu), wave64 assumed
        c.native = std::move(raw);
        Program g;
        g.code = std::span<const uint8_t>(c.native.data(), c.native.size() & ~size_t(3));
        g.name = "raw code";
        c.programs.push_back(g);
    } else if (!load(path, c)) return 1;
    size_t unknown = 0, partial = 0, total = 0;
    for (auto& g : c.programs) {
        gfx10::Listing l = gfx10::decode_all(g.code, g.wave32);
        printf("shader %s \"%s\" wave%d\n", hw_stage_name(g.stage), g.name.c_str(), g.wave32 ? 32 : 64);
        std::vector<uint32_t> labels;
        for (auto& in : l.insts)
            if (in.is_branch()) labels.push_back(in.target);
        std::sort(labels.begin(), labels.end());
        for (auto& in : l.insts) {
            if (std::binary_search(labels.begin(), labels.end(), in.offset)) printf("label_%04X:\n", in.offset);
            std::string text = gfx10::to_string(in, g.wave32);
            printf("  %-53s // %012X:", text.c_str(), in.offset);
            for (int i = 0; i < in.words; i++) printf(" %08X", in.raw[i]);
            printf("\n");
        }
        printf("end  ; %zu instructions, %zu unknown, %zu with an uninterpreted SDWA/DPP word, %zu words of padding\n\n",
               l.insts.size(), l.unknown, l.partial, l.padding);
        unknown += l.unknown, partial += l.partial, total += l.insts.size();
    }
    fprintf(stderr, "xshader: %s: %zu instructions, %zu unknown opcodes, %zu partial\n", path, total, unknown, partial);
    return unknown ? 2 : 0;
}

void collect(const char* arg, std::vector<std::string>& files) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::is_directory(arg, ec)) {
        for (auto& e : fs::recursive_directory_iterator(arg, ec))
            if (e.is_regular_file()) files.push_back(e.path().string());
    } else {
        files.push_back(arg);
    }
    std::sort(files.begin(), files.end());
}

template <class K>
void print_counts(const char* title, const std::map<K, size_t>& m, size_t limit = 1000) {
    std::vector<std::pair<size_t, K>> v;
    for (auto& [k, n] : m) v.push_back({n, k});
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    printf("\n%s (%zu distinct)\n", title, v.size());
    for (size_t i = 0; i < v.size() && i < limit; i++) printf("  %8zu  %s\n", v[i].first, v[i].second.c_str());
}

int cmd_census(int argc, char** argv) {
    std::vector<std::string> files;
    FILE* list = nullptr;  // --list <file>: one line per program: file, stage, verdict
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--list") && i + 1 < argc) {
            if (fopen_s(&list, argv[++i], "w")) list = nullptr;
        } else {
            collect(argv[i], files);
        }
    }
    std::map<std::string, size_t> ops, op_programs, entry, features, failures, formats, loads, roots, translate;
    size_t containers = 0, programs = 0, insts = 0, unknown = 0, partial = 0;
    for (auto& f : files) {
        Container c;
        std::vector<uint8_t> bytes;
        if (!read_file(f.c_str(), bytes)) continue;
        if (!read_container(std::move(bytes), c)) {
            failures[c.error]++;
            continue;
        }
        containers++;
        for (auto& g : c.programs) {
            programs++;
            gfx10::Listing l = gfx10::decode_all(g.code, g.wave32);
            insts += l.insts.size(), unknown += l.unknown, partial += l.partial;
            std::map<std::string, size_t> mine;
            bool lds = false, barrier = false, cross = false, loop = false, branch = false, wide_mask = false;
            for (auto& in : l.insts) {
                const char* n = gfx10::name(in.op);
                mine[n]++;
                static const char* fn[] = {"SOP1", "SOP2", "SOPK", "SOPP", "SOPC", "SMEM", "LDSDIR", "DS", "MUBUF", "MTBUF", "MIMG",
                                           "EXP", "FLAT", "GLOBAL", "SCRATCH", "VINTRP", "VOP1", "VOP2", "VOPC", "VOP3", "VOP3P", "unknown"};
                formats[std::string(fn[(int)in.fmt]) + (in.vop3 && in.fmt != gfx10::Fmt::VOP3 ? " in three-operand form" : "")]++;
                if (in.fmt == gfx10::Fmt::DS) lds = true;
                if (in.op == gfx10::Op::s_barrier) barrier = true;
                if (in.is_branch()) {
                    branch = true;
                    if (in.target <= in.offset) loop = true;
                }
                if (strstr(n, "readlane") || strstr(n, "permlane") || strstr(n, "mbcnt") || strstr(n, "writelane") ||
                    strstr(n, "bcnt1_i32_b64") || strstr(n, "ff1_i32_b64") || in.has_dpp)
                    cross = true;
                if (in.op == gfx10::Op::s_or_saveexec_b64 && in.src[0].enc == 193) wide_mask = true;
            }
            for (auto& [n, k] : mine) ops[n] += k, op_programs[n]++;
            char e[160];
            if (g.stage == HwStage::CS) {
                uint32_t r = g.pgm_rsrc2;
                snprintf(e, sizeof e, "CS wave%d threads %ux%ux%u user_sgpr %u tgid %c%c%c tg_size %u tidig %u", g.wave32 ? 32 : 64,
                         g.threads[0], g.threads[1], g.threads[2], r >> 1 & 0x1f, r >> 7 & 1 ? 'x' : '-', r >> 8 & 1 ? 'y' : '-',
                         r >> 9 & 1 ? 'z' : '-', r >> 10 & 1, r >> 11 & 3);
            } else {
                snprintf(e, sizeof e, "%s wave%d user dwords %u", hw_stage_name(g.stage), g.wave32 ? 32 : 64, g.top_user_dword);
            }
            entry[e]++;
            features[lds ? "uses LDS" : "no LDS"]++;
            if (barrier) features["has s_barrier"]++;
            if (lds && !barrier && g.stage == HwStage::CS) features["CS: LDS without any s_barrier (group fits one wave)"]++;
            features[cross ? "cross-lane instructions (readlane/permlane/mbcnt/bcnt of masks/DPP)" : "no cross-lane instruction"]++;
            if (wide_mask) features["whole-wave section (s_or_saveexec_b64 -1)"]++;
            features[loop ? "has a backward branch (loop)" : branch ? "forward branches only" : "straight line"]++;
            features[g.loads.empty() ? "no compiler-named descriptor loads" : "compiler-named descriptor loads present"]++;
            for (auto& ld : g.loads)
                loads[std::string(resource_class_name(ld.resource_class)) + " " + resource_kind_name(ld.resource_kind)]++;
            for (auto& rl : g.root_layout) roots[root_type_name(rl.root_type)]++;
            // would the translator take it today?
            Translation t = translate_program(c, g);
            translate[t.ok ? "translates" : "not yet: " + t.error]++;
            if (list) fprintf(list, "%s\t%s\t%s\n", f.c_str(), hw_stage_name(g.stage), t.ok ? "translates" : t.error.c_str()), fflush(list);
        }
    }
    printf("census: %zu files, %zu containers read, %zu programs, %zu instructions, %zu unknown opcodes, %zu SDWA/DPP forms\n",
           files.size(), containers, programs, insts, unknown, partial);
    if (list) fclose(list);
    print_counts("container failures", failures);
    print_counts("entry patterns (stage, wave size, system values)", entry);
    print_counts("program features", features);
    print_counts("translator verdict", translate);
    print_counts("encoding formats (instructions)", formats);
    print_counts("root parameter kinds in the layouts", roots);
    print_counts("descriptor loads named by the compiler", loads);
    {
        std::vector<std::pair<size_t, std::string>> v;
        for (auto& [k, n] : ops) v.push_back({n, k});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
        printf("\nopcodes (%zu distinct): instructions, programs using it\n", v.size());
        for (auto& [n, k] : v) printf("  %8zu  %6zu  %s\n", n, op_programs[k], k.c_str());
    }
    return 0;
}

bool write_file(const char* path, const void* data, size_t size) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") || !f) {
        fprintf(stderr, "xshader: cannot write %s\n", path);
        return false;
    }
    fwrite(data, 1, size, f);
    fclose(f);
    return true;
}

std::wstring widen(const char* s) { return std::wstring(s, s + strlen(s)); }
int parse_model(const char* s) {
    return !strcmp(s, "wave") ? (int)Model::Wave : !strcmp(s, "paired") ? (int)Model::Paired : !strcmp(s, "hybrid") ? (int)Model::Hybrid : (int)Model::Lane;
}

void print_reflection(const Reflection& r) {
    fprintf(stderr, "  model %s, native wave%u, threads %ux%ux%u (host %ux%ux%u), %zu bindings\n", model_name(r.model),
            r.native_wave, r.threads[0], r.threads[1], r.threads[2], r.host_threads[0], r.host_threads[1], r.host_threads[2],
            r.bindings.size());
    if (r.model == Model::Paired || r.model == Model::Hybrid) fprintf(stderr, "  %u sites (group barriers), %u g-loops, %u loops containing barriers\n", r.sites, r.gloops, r.barrier_loops);
    if (!r.model_note.empty()) fprintf(stderr, "  why this model: %s\n", r.model_note.c_str());
    if (r.wave_sections) fprintf(stderr, "  %u packing-independent whole-wave sections\n", r.wave_sections);
    if (r.light_sections) fprintf(stderr, "  %u packed light sections\n", r.light_sections);
    if (r.f16_host_transcendentals)
        fprintf(stderr, "  %u f16 transcendentals through the host's functions (the documented approximation)\n", r.f16_host_transcendentals);
    if (r.runtime_samplers) fprintf(stderr, "  runtime sampler lookup (table and miss counter in space 97)\n");
    for (auto& b : r.bindings)
        fprintf(stderr, "    %-7s %-16s root parameter %u (%s) index %u -> register %u space %u%s%s%s%s%s%s%s\n", resource_class_name(b.cls),
                resource_kind_name(b.kind), b.root_param, root_type_name(b.root_type), b.table_index, b.host_register, b.host_space,
                b.written ? ", written" : "",
                b.channel_class ? ", channel-class twin (the bound view decides)" : b.float_typed ? ", float channels" : "",
                b.typed_proof & TypedComputedImage ? ", computed table offset (needs an exact R32_UINT Texture2D view)" :
                b.typed_proof & TypedUsesMixedBits ? ", used as integers and floats (needs an integer view)" : "",
                b.atomic >= 2 ? ", 64-bit image atomics (needs R32G32_UINT)" :
                b.atomic ? ", image atomics (needs an R32 integer view)" : "",
                b.d16_uint_view == D16UintR32 ? ", typed buffer atomics (requires verified R32_UINT UAV)" :
                b.d16_uint_view == D16UintFits8 ? ", packed d16 store (requires verified R8/R16/R32_UINT or R16G16B16A16_UINT UAV)" :
                b.d16_uint_view ? ", packed d16 store (requires verified R16/R32_UINT or R16G16B16A16_UINT UAV)" :
                b.d16_store_components == 1 ? ", packed d16 store (scalar view)" : b.d16_store_components == 4 ? ", four packed d16 store channels" : "",
                b.root_far ? ", root far (132): " : "", b.root_far ? root_far_name(b.root_far) : "");
}

// xshader translate <file> [-o out.hlsl] [--dxil out.dxil] [--stage CS|VS|...] [--model lane|wave|paired|hybrid] [--cache dir]
int cmd_translate(int argc, char** argv) {
    const char* in = nullptr;
    const char* out = nullptr;
    const char* dxil = nullptr;
    Options o;
    HwStage stage = HwStage::Unknown;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--dxil") && i + 1 < argc) dxil = argv[++i];
        else if (!strcmp(argv[i], "--cache") && i + 1 < argc) o.cache_dir = widen(argv[++i]);
        else if (!strcmp(argv[i], "--test-single-wave-loops")) o.test_single_wave_loops = true;
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) o.force_model = parse_model(argv[++i]);
        else if (!strcmp(argv[i], "--target-rtx5080-62114")) o.single_wave_target = [] { return true; };
        else if (!strcmp(argv[i], "--runtime-samplers")) o.runtime_samplers = true;
        else if (!strcmp(argv[i], "--root-far-option") && i + 1 < argc) o.root_far = (uint8_t)atoi(argv[++i]);   // (translator 132)
        else if (!strcmp(argv[i], "--stage") && i + 1 < argc) {
            ++i;
            for (int k = 0; k < 8; k++)
                if (!strcmp(argv[i], hw_stage_name((HwStage)k))) stage = (HwStage)k;
        } else in = argv[i];
    }
    if (!in || (!out && !dxil)) {
        fprintf(stderr, "usage: xshader translate <file> [-o out.hlsl] [--dxil out.dxil] [--stage CS] [--model lane|wave|paired|hybrid] [--cache dir] [--runtime-samplers]\n");
        return 64;
    }
    std::vector<uint8_t> file;
    if (!read_file(in, file)) {
        fprintf(stderr, "xshader: cannot read %s\n", in);
        return 1;
    }
    o.compile = dxil != nullptr;
    o.keep_source = out != nullptr;
    Result r = translate(file, stage, o);
    if (!r.ok) {
        fprintf(stderr, "xshader: %s: not translated: %s\n", in, r.error.c_str());
        if (out && !r.hlsl.empty()) write_file(out, r.hlsl.data(), r.hlsl.size());
        return 3;
    }
    fprintf(stderr, "xshader: %s: %s translated%s (%.1f ms translate, %.1f ms host compiler, %zu bytes DXIL)\n", in,
            hw_stage_name(r.refl.stage), r.from_cache ? " (from cache)" : "", r.translate_ms, r.compile_ms, r.dxil.size());
    print_reflection(r.refl);
    if (out && !write_file(out, r.hlsl.data(), r.hlsl.size())) return 1;
    if (dxil && !write_file(dxil, r.dxil.data(), r.dxil.size())) return 1;
    return 0;
}

// The ACO cook of an own container (part ACCC, an XPSF directory): packet, code and stage metadata, the same
// blobs the title passes to DeserializeComputePipelineStateX (README.md, 2a).
bool accc_parts(const std::vector<uint8_t>& f, std::span<const uint8_t>& packet, std::span<const uint8_t>& code, std::span<const uint8_t>& meta) {
    auto u32 = [&](size_t o) {
        uint32_t v = 0;
        if (o + 4 <= f.size()) memcpy(&v, f.data() + o, 4);
        return v;
    };
    if (u32(0) != 0x43425844) return false;
    for (uint32_t i = 0, n = u32(28); i < n; i++) {
        uint32_t o = u32(32 + 4 * i);
        if (u32(o) != 0x43434341 /* ACCC */) continue;
        size_t base = o + 8, size = u32(o + 4);
        if (base + size > f.size() || u32(base) != 0x58505346 /* XPSF */) return false;
        for (uint32_t k = 0, cnt = u32(base + 8); k < cnt; k++) {
            uint32_t type = u32(base + 16 + 16 * k), off = u32(base + 20 + 16 * k), sz = u32(base + 24 + 16 * k);
            if (off + (size_t)sz > size) return false;
            std::span<const uint8_t> s(f.data() + base + off, sz);
            if (type == 0) packet = s;
            if (type == 6) code = s;
            if (type == 7) meta = s;
        }
        return !packet.empty() && !code.empty() && !meta.empty();
    }
    return false;
}

// xshader offline <code> <meta> <packet> [-o out.hlsl] [--dxil out.dxil] [--model lane|wave|paired|hybrid]
// xshader offline --accc <own container> [...]: the same through the container's ACO cook
int cmd_offline(int argc, char** argv) {
    std::vector<const char*> in;
    const char *out = nullptr, *dxil = nullptr;
    bool accc = false;
    Options o;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--dxil") && i + 1 < argc) dxil = argv[++i];
        else if (!strcmp(argv[i], "--test-single-wave-loops")) o.test_single_wave_loops = true;
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) o.force_model = parse_model(argv[++i]);
        else if (!strcmp(argv[i], "--cache") && i + 1 < argc) o.cache_dir = widen(argv[++i]);
        else if (!strcmp(argv[i], "--float-table") && i + 1 < argc) {
            if (!parse_float_table(argv[++i], o.float_table)) {
                fprintf(stderr, "expected root-parameter:hex-slot-mask for --float-table\n");
                return 64;
            }
        }
        else if (!strcmp(argv[i], "--target-rtx5080-62114")) o.single_wave_target = [] { return true; };
        else if (!strcmp(argv[i], "--runtime-samplers")) o.runtime_samplers = true;
        else if (!strcmp(argv[i], "--root-far-option") && i + 1 < argc) o.root_far = (uint8_t)atoi(argv[++i]);   // (translator 132)
        else if (!strcmp(argv[i], "--accc")) accc = true;
        else in.push_back(argv[i]);
    }
    std::vector<uint8_t> f[3];
    std::span<const uint8_t> code, meta, packet;
    if (accc && in.size() == 1 && read_file(in[0], f[0])) {
        if (!accc_parts(f[0], packet, code, meta)) {
            fprintf(stderr, "xshader: %s has no ACO cook (part ACCC)\n", in[0]);
            return 1;
        }
    } else if (!accc && in.size() == 3 && read_file(in[0], f[0]) && read_file(in[1], f[1]) && read_file(in[2], f[2])) {
        code = f[0], meta = f[1], packet = f[2];
    } else {
        fprintf(stderr, "usage: xshader offline <code.gpu> <meta> <packet> | --accc <container>  [-o out.hlsl] [--dxil out.dxil] [--model lane|wave|paired|hybrid] [--cache dir] [--float-table root:mask] [--runtime-samplers]\n");
        return 64;
    }
    o.compile = dxil != nullptr;
    o.keep_source = out != nullptr;
    Result r = translate_offline(code, meta, packet, o);
    if (!r.ok) {
        fprintf(stderr, "xshader: offline program not translated: %s\n", r.error.c_str());
        if (out && !r.hlsl.empty()) write_file(out, r.hlsl.data(), r.hlsl.size());
        return 3;
    }
    fprintf(stderr, "xshader: offline CS translated (%.1f ms translate, %.1f ms host compiler, %zu bytes DXIL)\n", r.translate_ms, r.compile_ms, r.dxil.size());
    print_reflection(r.refl);
    if (out && !write_file(out, r.hlsl.data(), r.hlsl.size())) return 1;
    if (dxil && !write_file(dxil, r.dxil.data(), r.dxil.size())) return 1;
    return 0;
}

// xshader offline-gfx <prefix> [-o out-prefix]: an offline graphics pipeline as files <prefix>.packet, <prefix>.meta,
// <prefix>.<stage>.gpu / .meta (the cook's and the device module's naming). Prints the state, writes
// <out>.vs.hlsl/.dxil, <out>.ps.hlsl/.dxil and <out>.layout (the host input layout, for xshader_gfxtest --layout0).
int cmd_offline_gfx(int argc, char** argv) {
    const char *prefix = nullptr, *out = nullptr;
    Options o;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--cache") && i + 1 < argc) o.cache_dir = widen(argv[++i]);
        else if (!strcmp(argv[i], "--mesh-float-table") && i + 1 < argc) {
            if (!parse_float_table(argv[++i], o.float_table)) return 64;
        } else prefix = argv[i];
    }
    if (!prefix) {
        fprintf(stderr, "usage: xshader offline-gfx <prefix> [-o out-prefix] [--cache dir] [--mesh-float-table root:hex-mask]\n");
        return 64;
    }
    std::string p = prefix;
    std::vector<uint8_t> blobs[16];
    const char* names[16] = {"packet", "meta", "ps.gpu", "ps.meta", "vs.gpu", "vs.meta", "gs.gpu", "gs.meta", "es.gpu", "es.meta", "hs.gpu", "hs.meta", "ls.gpu", "ls.meta", "fs.gpu", "fs.meta"};
    for (int i = 0; i < 16; i++) read_file((p + "." + names[i]).c_str(), blobs[i]);
    OfflineGraphics g;
    g.packet = blobs[0], g.meta = blobs[1];
    OfflineStage* st[7] = {&g.ps, &g.vs, &g.gs, &g.es, &g.hs, &g.ls, &g.fs};
    for (int i = 0; i < 7; i++) st[i]->code = blobs[2 + 2 * i], st[i]->meta = blobs[3 + 2 * i];
    o.compile = out != nullptr || !o.cache_dir.empty();
    o.keep_source = out != nullptr;
    GraphicsResult r = translate_offline_graphics(g, o);
    if (r.state_ok) {
        const GraphicsState& s = r.state;
        printf("state: %u targets, dsv %u, topology %u, samples %u, strip cut %u, sample mask %#x, a2c %u, independent %u\n", s.num_rt, s.dsv_format,
               s.topology, s.samples, s.strip_cut, s.sample_mask, s.alpha_to_coverage, s.independent_blend);
        for (uint32_t t = 0; t < 8; t++)
            if (t < s.num_rt || s.rt[t].blend)
                printf("  target %u format %u: blend %u (%u %u %u / %u %u %u) logic %u op %u mask %#x\n", t, s.rt_format[t], s.rt[t].blend, s.rt[t].src,
                       s.rt[t].dst, s.rt[t].op, s.rt[t].src_alpha, s.rt[t].dst_alpha, s.rt[t].op_alpha, s.rt[t].logic, s.rt[t].logic_op, s.rt[t].write_mask);
        printf("  raster: fill %u cull %u ccw %u bias %d clamp %g slope %g clip %u msaa %u aaline %u conservative %u\n", s.fill, s.cull, s.front_ccw,
               s.depth_bias, s.depth_bias_clamp, s.slope_scaled_depth_bias, s.depth_clip, s.multisample, s.aa_lines, s.conservative);
        printf("  depth %u write %u func %u bounds %u stencil %u read %#x write %#x front %u %u %u %u back %u %u %u %u\n", s.depth, s.depth_write,
               s.depth_func, s.depth_bounds, s.stencil, s.stencil_read, s.stencil_write, s.front[0], s.front[1], s.front[2], s.front[3], s.back[0],
               s.back[1], s.back[2], s.back[3]);
        for (auto& e : s.input_layout)
            printf("  input %s%u format %u slot %u offset %u%s\n", e.semantic, e.semantic_index, e.format, e.slot, e.offset, e.per_instance ? " per instance" : "");
    }
    for (int k = 0; k < 2; k++) {
        Result& x = k ? r.ps : r.vs;
        const char* sn = k ? "ps" : "vs";
        if (!x.ok) {
            fprintf(stderr, "xshader: %s: %s\n", sn, x.error.c_str());
            if (out && !x.hlsl.empty()) write_file((std::string(out) + "." + sn + ".hlsl").c_str(), x.hlsl.data(), x.hlsl.size());
            continue;
        }
        fprintf(stderr, "xshader: %s translated (%.1f ms translate, %.1f ms host compiler, %zu bytes DXIL)\n", sn, x.translate_ms, x.compile_ms, x.dxil.size());
        print_reflection(x.refl);
        for (auto& v : x.refl.vertex_inputs)
            fprintf(stderr, "    vertex input %s%u format %u slot %u offset %u%s step %u\n", v.semantic, v.semantic_index, v.format, v.slot, v.offset,
                    v.per_instance ? " per instance" : "", v.step_rate);
        if (out) {
            write_file((std::string(out) + "." + sn + ".hlsl").c_str(), x.hlsl.data(), x.hlsl.size());
            write_file((std::string(out) + "." + sn + ".dxil").c_str(), x.dxil.data(), x.dxil.size());
            if (!k) {
                std::string l;
                for (auto& v : x.refl.vertex_inputs)
                    l += std::string(l.empty() ? "" : ";") + v.semantic + ":" + std::to_string(v.semantic_index) + ":" + std::to_string(v.format) + ":" +
                         std::to_string(v.slot) + ":" + std::to_string(v.offset) + (v.per_instance ? ":" + std::to_string(v.step_rate) : "");
                write_file((std::string(out) + ".layout").c_str(), l.data(), l.size());
            }
        }
    }
    if (!r.ok) fprintf(stderr, "xshader: pipeline not translated: %s\n", r.error.c_str());
    return r.ok ? 0 : 3;
}

// xshader pipelines <dump folder> [--cache dir] [--jobs N] [--no-compile] [--list out.tsv] [--samplers out.tsv]
// The offline pipelines of a game run as the device module recorded them (<folder>\pipelines.txt: one line per
// Deserialize*PipelineStateX call with the names of its packet, pipeline metadata and stage blobs), translated
// as the device module would: verdicts by pipelines and by distinct programs.
// Worker threads with a 64 MiB stack reservation (committed only as used). The host compiler recurses deeply on the
// largest translations (670 KB of HLSL, 13 s to compile): with the default 1 MiB, recounts over the title's pipelines on
// 12 threads ended in stack overflows (0xC00000FD) three times, at different pipelines, none of which fails alone.
static void run_pool(unsigned n, const std::function<void()>& fn) {
    std::vector<HANDLE> h;
    for (unsigned k = 0; k < (n ? n : 1); k++) {
        uintptr_t t = _beginthreadex(nullptr, 64u << 20, [](void* p) -> unsigned { (*(const std::function<void()>*)p)(); return 0; }, (void*)&fn,
                                     STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (t) h.push_back((HANDLE)t);
    }
    if (h.empty()) fn();
    for (HANDLE x : h) WaitForSingleObject(x, INFINITE), CloseHandle(x);
}

int cmd_pipelines(int argc, char** argv) {
    std::string dir;
    Options o;
    unsigned jobs = std::thread::hardware_concurrency();
    const char* list_path = nullptr;
    const char* prog_path = nullptr;  // --programs out.tsv: one line per distinct stage blob with its verdict
    const char* sampler_path = nullptr;
    const char* fingerprint_path = nullptr;
    const char* typed_views_path = nullptr;
    const char* root_far_path = nullptr;  // --root-far out.tsv (translator 132): every root view of a translated stage
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--cache") && i + 1 < argc) o.cache_dir = widen(argv[++i]);
        else if (!strcmp(argv[i], "--jobs") && i + 1 < argc) jobs = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-compile")) o.compile = false;
        else if (!strcmp(argv[i], "--target-rtx5080-62114")) o.single_wave_target = [] { return true; };
        else if (!strcmp(argv[i], "--runtime-samplers")) o.runtime_samplers = true;
        else if (!strcmp(argv[i], "--list") && i + 1 < argc) list_path = argv[++i];
        else if (!strcmp(argv[i], "--programs") && i + 1 < argc) prog_path = argv[++i];
        else if (!strcmp(argv[i], "--samplers") && i + 1 < argc) sampler_path = argv[++i];
        else if (!strcmp(argv[i], "--fingerprints") && i + 1 < argc) fingerprint_path = argv[++i];
        else if (!strcmp(argv[i], "--typed-views") && i + 1 < argc) typed_views_path = argv[++i];
        else if (!strcmp(argv[i], "--root-far") && i + 1 < argc) root_far_path = argv[++i];
        else if (!strcmp(argv[i], "--root-far-option") && i + 1 < argc) o.root_far = (uint8_t)atoi(argv[++i]);
        else if (argv[i][0] != '-' && dir.empty()) dir = argv[i];
        else {
            fprintf(stderr, "xshader pipelines: unexpected argument %s\n", argv[i]);
            return 64;
        }
    }
    if (dir.empty()) {
        fprintf(stderr, "usage: xshader pipelines <dump folder> [--cache dir] [--jobs N] [--no-compile] [--list out.tsv] [--programs out.tsv] [--fingerprints out.tsv] [--typed-views out.tsv] [--samplers out.tsv] [--runtime-samplers] [--root-far out.tsv] [--root-far-option 0|1|2]\n");
        return 64;
    }
    if (fingerprint_path && !o.compile) {
        fprintf(stderr, "xshader pipelines: --fingerprints requires DXIL compilation\n");
        return 64;
    }
    std::vector<uint8_t> text;
    if (!read_file((dir + "\\pipelines.txt").c_str(), text)) {
        fprintf(stderr, "xshader: no %s\\pipelines.txt\n", dir.c_str());
        return 1;
    }
    // distinct pipelines (the same call repeats) with how often each was made
    std::map<std::string, size_t> lines;
    std::string cur;
    for (uint8_t ch : text) {
        if (ch == '\n') {
            if (!cur.empty()) lines[cur]++;
            cur.clear();
        } else if (ch != '\r') cur += (char)ch;
    }
    if (!cur.empty()) lines[cur]++;
    std::vector<std::pair<std::string, size_t>> work(lines.begin(), lines.end());
    struct ComputeModel {
        Model model;
        uint32_t sites, gloops;
        std::string note;
    };
    struct PipelineRow {
        std::string verdict, samplers, fingerprints, typed_views, root_far;
        std::vector<std::pair<std::string, std::string>> programs;
        std::optional<ComputeModel> compute_model;
    };
    std::vector<PipelineRow> rows(work.size());
    std::atomic<size_t> next{0};
    std::mutex mu;
    std::map<std::string, size_t> by_pipeline, by_program;
    std::map<std::string, std::string> program_verdict;  // stage blob -> verdict from its first sorted pipeline
    std::map<std::string, ComputeModel> program_model;  // compute blob -> model from its first sorted successful pipeline
    std::map<std::string, size_t> by_model;
    size_t total = 0, ok_pipes = 0, packed_pipes = 0, packed_sections = 0, approx_pipes = 0, approx_insts = 0;
    // cost: stage translations made now (not from the cache), their translate and host-compiler time, DXIL bytes
    size_t fresh = 0, cached = 0, dxil_bytes = 0;
    double t_tr = 0, t_cc = 0, t_tr_max = 0;
    auto account = [&](const Result& x) {
        if (x.from_cache) {
            cached++;
            return;
        }
        if (x.translate_ms == 0 && x.compile_ms == 0 && x.error.empty() && !x.ok) return;
        fresh++, t_tr += x.translate_ms, t_cc += x.compile_ms, dxil_bytes += x.dxil.size();
        t_tr_max = std::max(t_tr_max, x.translate_ms);
    };
    using Output = std::unique_ptr<FILE, decltype(&fclose)>;
    auto output = [](const char* path) {
        Output file(path ? fopen(path, "w") : nullptr, fclose);
        if (path && !file) perror(path);
        return file;
    };
    auto list = output(list_path), programs = output(prog_path), samplers = output(sampler_path), fingerprints = output(fingerprint_path);
    auto typed_views = output(typed_views_path), root_far = output(root_far_path);
    if (root_far_path && !root_far) return 1;
    if (root_far) fputs("pipeline\tblob\tstage\troot\tclass\tcode\troot_far\n", root_far.get());
    if ((list_path && !list) || (prog_path && !programs) || (sampler_path && !samplers) || (fingerprint_path && !fingerprints)) return 1;
    if (typed_views_path && !typed_views) return 1;
    if (typed_views) fputs("key\tstage\tmodel\troot\tslot\tclass\tkind\troot_type\tdeclaration\twritten\tchecked\n", typed_views.get());
    auto t0 = std::chrono::steady_clock::now();
    auto worker = [&] {
        for (;;) {
            size_t i = next.fetch_add(1);
            if (i >= work.size()) return;
            const std::string& l = work[i].first;
            if (getenv("XS_TRACE")) fprintf(stderr, "%s\n", l.c_str());
            // "<cs|gfx> packet <name> pmeta <name> stages <st> <name> (a + b bytes) ..."
            std::vector<std::string> tok;
            {
                std::string t;
                for (char ch : l) {
                    if (ch == ' ') {
                        if (!t.empty()) tok.push_back(t);
                        t.clear();
                    } else t += ch;
                }
                if (!t.empty()) tok.push_back(t);
            }
            if (tok.size() < 6) continue;
            bool compute = tok[0] == "cs";
            std::vector<uint8_t> packet, pmeta;
            read_file((dir + "\\" + tok[2] + ".packet").c_str(), packet);
            if (tok[4] != "none") read_file((dir + "\\" + tok[4] + ".pmeta").c_str(), pmeta);
            std::map<std::string, std::string> stage;  // ps vs gs ... -> blob name
            for (size_t k = 6; k + 1 < tok.size(); k++)
                if (tok[k] == "ps" || tok[k] == "vs" || tok[k] == "gs" || tok[k] == "es" || tok[k] == "hs" || tok[k] == "ls" || tok[k] == "fs" || tok[k] == "cs")
                    stage[tok[k]] = tok[k + 1];
            std::vector<uint8_t> code[8], meta[8];
            const char* names[8] = {"ps", "vs", "gs", "es", "hs", "ls", "fs", "cs"};
            for (int s = 0; s < 8; s++)
                if (stage.count(names[s])) {
                    read_file((dir + "\\" + stage[names[s]] + "." + names[s] + ".gpu").c_str(), code[s]);
                    read_file((dir + "\\" + stage[names[s]] + "." + names[s] + ".meta").c_str(), meta[s]);
                }
            auto& row = rows[i];
            auto& verdict = row.verdict;
            auto program = [&](const std::string& blob, const Result& r) {
                row.programs.emplace_back(blob, r.ok ? "translated" : r.error.substr(0, r.error.find('\n')));
                if (typed_views_path && r.ok) {
                    xl::ContentKey id{0x6f666c6373ull, 1};
                    if (compute) {
                        for (const auto* part : {&code[7], &meta[7], &packet})
                            xl::fold_content(id, part->data(), part->size());
                    } else {
                        id = xl::content_key(l.data(), l.size());
                    }
                    for (const auto& b : r.refl.bindings) {
                        if (b.cls > 1 || !typed_view_kind(b.kind)) continue;
                        char data[192];
                        snprintf(data, sizeof data, "%016llx%016llx\t%s\t%s\t%u\t%u\t%u\t%u\t%u\t%s\t%u\t%u\n",
                                 id.a, id.b, hw_stage_name(r.refl.stage), model_name(r.refl.model),
                                 b.root_param, b.table_index, b.cls, b.kind, b.root_type,
                                 b.channel_class ? "twin" : b.float_typed ? "float" : "uint", b.written,
                                 b.checked_float_view || b.d16_uint_view);
                        row.typed_views += data;
                    }
                }
                if (root_far_path && r.ok)
                    for (const auto& b : r.refl.bindings) {
                        if (b.root_type != 1) continue;
                        char data[192];
                        snprintf(data, sizeof data, "\t%s\t%u\t%u\t%u\t%s\n", hw_stage_name(r.refl.stage), b.root_param, b.cls,
                                 b.root_far, root_far_name(b.root_far));
                        row.root_far += l + '\t' + blob + data;
                    }
                if (!fingerprint_path || !r.ok) return;
                const auto key = xl::content_key(r.dxil.data(), r.dxil.size());
                char data[100];
                snprintf(data, sizeof data, "\t%s\t%u\t%016llx%016llx\n", hw_stage_name(r.refl.stage),
                         (unsigned)r.refl.model, key.a, key.b);
                row.fingerprints += l + '\t' + blob + data;
            };
            auto samplers = [&](const Result& r) {
                if (!sampler_path || !r.ok) return;
                for (const Binding& b : r.refl.bindings) {
                    if (b.cls != 3 || b.host_space != kImmediateSamplerSpace) continue;
                    char data[160];
                    snprintf(data, sizeof data, "\t%hs\t%u\t%u\t%08x %08x %08x %08x\t%u\n",
                             hw_stage_name(r.refl.stage), b.host_register, b.compare, b.sampler_words[0], b.sampler_words[1],
                             b.sampler_words[2], b.sampler_words[3], b.sampler_3d);
                    row.samplers += l + data;
                }
            };
            if (compute) {
                Result r = translate_offline(code[7], meta[7], packet, o);
                {
                    std::lock_guard<std::mutex> lock(mu);
                    account(r);
                    if (r.ok && r.refl.f16_host_transcendentals)
                        approx_pipes += work[i].second, approx_insts += work[i].second * r.refl.f16_host_transcendentals;
                }
                verdict = r.ok ? "translated" : r.error.substr(0, r.error.find('\n'));
                samplers(r);
                program(stage["cs"] + ".cs", r);
                if (r.ok) {
                    auto note = r.refl.model_note.substr(0, 300);
                    // Compiler diagnostics in a fallback note can span several lines.
                    std::replace_if(note.begin(), note.end(), [](char ch) { return ch == '\r' || ch == '\n' || ch == '\t'; }, ' ');
                    row.compute_model = ComputeModel{r.refl.model, r.refl.sites, r.refl.gloops, std::move(note)};
                }
            } else {
                OfflineGraphics g;
                g.packet = packet, g.meta = pmeta;
                OfflineStage* st[7] = {&g.ps, &g.vs, &g.gs, &g.es, &g.hs, &g.ls, &g.fs};
                for (int s = 0; s < 7; s++) st[s]->code = code[s], st[s]->meta = meta[s];
                GraphicsResult r = translate_offline_graphics(g, o);
                {
                    std::lock_guard<std::mutex> lock(mu);
                    if (r.ok && r.ps.refl.light_sections) {
                        packed_pipes += work[i].second;
                        packed_sections += work[i].second * r.ps.refl.light_sections;
                    }
                    if (r.ok && (r.ps.refl.f16_host_transcendentals || r.vs.refl.f16_host_transcendentals))
                        approx_pipes += work[i].second,
                            approx_insts += work[i].second * (r.ps.refl.f16_host_transcendentals + r.vs.refl.f16_host_transcendentals);
                    if (!r.vs.error.empty() || r.vs.ok) account(r.vs);
                    if (!r.ps.error.empty() || r.ps.ok) account(r.ps);
                }
                verdict = r.ok ? "translated" : r.error.substr(0, r.error.find('\n'));
                if (r.ok) {
                    samplers(r.vs);
                    samplers(r.ps);
                }
                for (int s = 0; s < 7; s++)
                    if (s < 3 && stage.count(names[s])) {
                        const Result& x = s == 0 ? r.ps : r.vs;
                        program(stage[names[s]] + "." + names[s], x);
                    }
            }
        }
    };
    run_pool(jobs ? jobs : 1, worker);
    auto norm = [](std::string v) {
        v.resize(std::min(v.size(), size_t(110)));
        for (char& ch : v)
            if (ch >= '0' && ch <= '9') ch = '#';
        return v;
    };
    for (size_t i = 0; i < work.size(); ++i) {
        const auto& [key, calls] = work[i];
        const auto& row = rows[i];
        if (row.verdict.empty() && row.programs.empty()) continue;
        by_pipeline[(key.starts_with("cs ") ? "cs: " : "gfx: ") + norm(row.verdict)] += calls;
        total += calls;
        if (row.verdict == "translated") ok_pipes += calls;
        for (const auto& [p, v] : row.programs)
            if (program_verdict.try_emplace(p, v).second) by_program[p.substr(p.size() - 2) + ": " + norm(v)]++;
        if (row.compute_model && program_model.try_emplace(row.programs.front().first, *row.compute_model).second)
            by_model[std::string("cs: ") + model_name(row.compute_model->model)]++;
        if (list) fprintf(list.get(), "%s\t%zu\t%s\n", key.c_str(), calls, row.verdict.c_str());
        if (samplers) fputs(row.samplers.c_str(), samplers.get());
        if (fingerprints) fputs(row.fingerprints.c_str(), fingerprints.get());
        if (typed_views) fputs(row.typed_views.c_str(), typed_views.get());
        if (root_far) fputs(row.root_far.c_str(), root_far.get());
    }
    if (programs)
        for (const auto& [p, v] : program_verdict) {
            fprintf(programs.get(), "%s\t%s", p.c_str(), v.c_str());
            if (const auto it = program_model.find(p); it != program_model.end()) {
                const auto& m = it->second;
                fprintf(programs.get(), "\t%s\t%u\t%u\t%s", model_name(m.model), m.sites, m.gloops, m.note.c_str());
            }
            fputc('\n', programs.get());
        }
    for (FILE* file : {list.get(), programs.get(), samplers.get(), fingerprints.get(), typed_views.get(), root_far.get()})
        if (file && (fflush(file) || ferror(file))) {
            perror("xshader pipelines output");
            return 1;
        }
    double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("pipelines: %zu made (%zu distinct), %zu translated completely, in %.1f s on %u threads\n", total, work.size(), ok_pipes, wall, jobs);
    printf("stage translations: %zu made now, %zu from the cache; %.1f ms translating (%.3f ms each, at most %.1f ms), %.1f ms in the host "
           "compiler (%.2f ms each), %zu bytes of DXIL\n",
           fresh, cached, t_tr, fresh ? t_tr / fresh : 0.0, t_tr_max, t_cc, fresh ? t_cc / fresh : 0.0, dxil_bytes);
    const auto profile = compile_profile();
    printf("DXIL content cache: %llu hits, %llu misses, %llu writes (%llu failed), %.1f ms across workers; %llu DXC calls\n",
           profile.content_hits, profile.content_misses, profile.content_writes, profile.content_write_failures,
           profile.content_us / 1000.0, profile.dxc_calls);
    printf("Fresh pixel depth lowerings: %llu forced early, %llu conservative LE, %llu conservative GE\n",
           profile.early_pixel, profile.less_pixel, profile.greater_pixel);
    printf("Stage cache: %llu writes (%llu failed)\n", profile.stage_writes, profile.stage_write_failures);
    printf("packed light sections: %zu in %zu complete pipeline creations\n", packed_sections, packed_pipes);
    printf("f16 transcendentals through the host's functions (the documented approximation): %zu in %zu complete pipeline creations\n",
           approx_insts, approx_pipes);
    print_counts("verdicts by pipelines made", by_pipeline, 60);
    print_counts("verdicts by distinct programs (stage blobs)", by_program, 60);
    print_counts("translated compute programs by model", by_model, 10);
    return 0;
}

// xshader isa [--list out.tsv]: the ISA census. Every opcode of the decoder's table (Mesa's GFX10 list) is put into
// a small compute program of its own (minimal operands; memory instructions get a descriptor loaded from a table,
// images a sampler too, LDS instructions an LDS) and lowered: in the lane model, then in the wave model. Verdicts:
// translated (lane / wave model), conditional (lowered refuses this probe's operands or form, not the opcode), not
// translated (the opcode itself is refused). A probe, not a proof: forms the probe does not build are not tested.
static bool isa_encode(const gfx10::OpInfo& oi, std::vector<uint32_t>& w) {
    using gfx10::Fmt;
    uint32_t c = oi.code;
    switch (oi.fmt) {
        // scalar operands s[8:9], s[10:11] (root constants, data), results s[12:13]
        case Fmt::SOP2: w = {2u << 30 | c << 23 | 12 << 16 | 10 << 8 | 8}; return true;
        case Fmt::SOPK: w = {0xBu << 28 | c << 23 | 12 << 16 | 0x0123}; if (!strcmp(oi.name, "s_setreg_imm32_b32")) w.push_back(0x5); return true;
        case Fmt::SOP1: w = {0x17Du << 23 | 12 << 16 | c << 8 | 8}; return true;
        case Fmt::SOPC: w = {0x17Eu << 23 | c << 16 | 10 << 8 | 8}; return true;
        case Fmt::SOPP: w = {0x17Fu << 23 | c << 16 | 1}; return true;
        case Fmt::SMEM: w = {0x3Du << 26 | c << 18 | 24 << 6 | 4 / 2, 125u << 25 | 0x0}; return true;  // s_load s24.., s[4:5]
        // vector operands v1, v2, v3, result v4
        case Fmt::VOP2: w = {c << 25 | 4 << 17 | 0x102 << 0 | 2 << 9}; if (strstr(oi.name, "mamk") || strstr(oi.name, "maak") || strstr(oi.name, "madmk") || strstr(oi.name, "madak")) w.push_back(0x3f800000); return true;
        case Fmt::VOP1: w = {0x3Fu << 25 | 4 << 17 | c << 9 | 0x101}; return true;
        case Fmt::VOPC: w = {0x3Eu << 25 | c << 17 | 2 << 9 | 0x101}; return true;
        case Fmt::VOP3: w = {0x35u << 26 | c << 16 | 4, 0x103u << 18 | 0x102u << 9 | 0x101}; return true;
        case Fmt::VOP3P: w = {0x33u << 26 | c << 16 | 4, 0x103u << 18 | 0x102u << 9 | 0x101}; return true;
        case Fmt::DS: w = {0x36u << 26 | c << 18 | 8, 4u << 24 | 3 << 16 | 2 << 8 | 1}; return true;
        // memory: descriptor s[20:23] (images s[20:27], sampler s[28:31]), address v1, data v4..
        case Fmt::MUBUF: w = {0x38u << 26 | c << 18 | 1 << 12, 0x80u << 24 | 5 << 16 | 4 << 8 | 1}; return true;
        case Fmt::MTBUF: w = {0x3Au << 26 | 22u << 19 | (c & 7) << 16 | 1 << 12, 0x80u << 24 | (c >> 3) << 21 | 5 << 16 | 4 << 8 | 1}; return true;
        case Fmt::MIMG: w = {0x3Cu << 26 | (c & 0x7f) << 18 | 0x1 << 8 | 1 << 3 | (c >> 7), 7u << 21 | 5 << 16 | 4 << 8 | 1}; return true;
        default: return false;
    }
}
int cmd_isa(int argc, char** argv) {
    FILE* list = nullptr;
    for (int i = 0; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--list")) list = fopen(argv[i + 1], "w");
    std::map<std::string, std::map<std::string, size_t>> by_fmt;  // format -> verdict -> count
    std::map<std::string, std::vector<std::string>> not_done;     // format -> opcodes
    static const char* fn[] = {"SOP1", "SOP2", "SOPK", "SOPP", "SOPC", "SMEM", "LDSDIR", "DS", "MUBUF", "MTBUF", "MIMG", "EXP", "FLAT", "GLOBAL", "SCRATCH", "VINTRP", "VOP1", "VOP2", "VOPC", "VOP3", "VOP3P", "unknown"};
    for (int i = 0; i < (int)gfx10::Op::v_nop_xbox_data; i++) {
        const gfx10::OpInfo& oi = gfx10::info((gfx10::Op)i);
        std::string fmt = fn[(int)oi.fmt], verdict, why;
        std::vector<uint32_t> w;
        if (!isa_encode(oi, w)) {
            verdict = "not probed (stage-specific: exports, interpolation, flat/global/scratch memory)";
        } else {
            // prefix: descriptors into s[20:23] / s[20:27] and a sampler into s[28:31] from the table at s[4:5]
            std::vector<uint32_t> code;
            if (oi.fmt == gfx10::Fmt::MUBUF || oi.fmt == gfx10::Fmt::MTBUF) code = {0xF4080502u, 0xFA000000u};  // s_load_dwordx4 s[20:23], s[4:5], 0
            if (oi.fmt == gfx10::Fmt::MIMG) code = {0xF40C0502u, 0xFA000000u, 0xF4080702u, 0xFA000040u};        // x8 s[20:27]; x4 s[28:31] at 0x40
            code.push_back(0xBF060908u);  // s_cmp_eq_u32 s8, s9: SCC defined for instructions that read it
            code.insert(code.end(), w.begin(), w.end());
            code.push_back(0xBF810000u);  // s_endpgm
            Container c;
            c.native.resize(code.size() * 4);
            memcpy(c.native.data(), code.data(), c.native.size());
            Program g;
            g.stage = HwStage::CS, g.code = std::span<const uint8_t>(c.native.data(), c.native.size());
            g.threads[0] = 64, g.threads[1] = g.threads[2] = 1;
            g.pgm_rsrc2 = 16 << 1 | 1 << 7 | 0 << 11;  // 16 user SGPRs, group id x, thread id x
            g.lds_bytes = oi.fmt == gfx10::Fmt::DS ? 1024 : 0;
            g.float_mode = 0xc0;
            // root layout: constants in s0..s3 and s8..s15, a descriptor table in s4 (and s5: its high half, 0)
            g.root_layout.push_back({0, 0, 4, 0, 0, 0});
            g.root_layout.push_back({3, 0, 1, 0, 4, 1});
            g.root_layout.push_back({0, 0, 8, 4, 8, 2});
            UsedResource u{};
            u.resource_type = oi.fmt == gfx10::Fmt::MIMG ? 0 : 3, u.root_type = 3, u.descriptor_dwords = oi.fmt == gfx10::Fmt::MIMG ? 8 : 4;
            u.user_dword = 4, u.root_slot = 1;
            g.used.push_back(u);
            if (oi.fmt == gfx10::Fmt::MIMG) {
                UsedResource smp{};
                smp.resource_type = 1, smp.root_type = 3, smp.table_offset_dwords = 16, smp.descriptor_dwords = 4, smp.user_dword = 4, smp.root_slot = 1;
                g.used.push_back(smp);
                g.loads.push_back({8, 3, 14, 0, 0});  // the second s_load names a sampler
            }
            g.loads.push_back({0, (uint8_t)(oi.fmt == gfx10::Fmt::MIMG ? 0 : 1), (uint8_t)(oi.fmt == gfx10::Fmt::MIMG ? 2 : 11), 0, 0});
            ir::Function f;
            size_t n = 0;
            std::string err;
            bool needs_wave = false;
            bool ok = lower_program(g, false, f, n, err, needs_wave);
            std::string lane_err = err;
            if (!ok && needs_wave) {
                f = ir::Function{};
                ok = lower_program(g, true, f, n, err, needs_wave);
                if (ok) verdict = "translated (wave model)";
            } else if (ok) {
                verdict = "translated";
            }
            if (!ok) {
                std::string e = err.empty() ? lane_err : err;
                std::string nm = oi.name;
                bool opcode = e == nm || e.rfind(nm + " ", 0) == 0 || e.rfind(nm + " (", 0) == 0;
                verdict = opcode ? "not translated" : "conditional (the probe's form is refused)";
                why = e;
            }
        }
        by_fmt[fmt][verdict]++;
        if (verdict == "not translated") not_done[fmt].push_back(oi.name);
        if (list) fprintf(list, "%s\t%s\t%s\t%s\n", oi.name, fmt.c_str(), verdict.c_str(), why.c_str());
    }
    if (list) fclose(list);
    printf("ISA census (%d opcodes of the GFX10 table):\n", (int)gfx10::Op::v_nop_xbox_data);
    for (auto& [fmt, m] : by_fmt) {
        printf("  %-7s", fmt.c_str());
        for (auto& [v, k] : m) printf("  %zu %s;", k, v.c_str());
        printf("\n");
    }
    for (auto& [fmt, v] : not_done) {
        printf("not translated, %s (%zu):", fmt.c_str(), v.size());
        for (auto& s : v) printf(" %s", s.c_str());
        printf("\n");
    }
    return 0;
}

// xshader batch [folder...] --cache <dir> [--jobs N] [--model lane|wave|paired|hybrid]
// Translates every program of every container in the folders ahead of time, on all cores, into the cache.
int cmd_batch(int argc, char** argv) {
    std::vector<std::string> files;
    Options o;
    unsigned jobs = std::thread::hardware_concurrency();
    bool any_folder = false;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--cache") && i + 1 < argc) o.cache_dir = widen(argv[++i]);
        else if (!strcmp(argv[i], "--jobs") && i + 1 < argc) jobs = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) o.force_model = parse_model(argv[++i]);
        else {
            collect(argv[i], files);
            any_folder = true;
        }
    }
    // default input: where the device module dumps every container the title hands it, by hash
    if (!any_folder) collect("C:\\gulfstream-work\\xl-scratch\\containers", files);
    if (o.cache_dir.empty()) {
        fprintf(stderr, "usage: xshader batch [folder...] --cache <dir> [--jobs N]   (default folder: xl-scratch\\containers)\n");
        return 64;
    }
    if (!jobs) jobs = 1;
    std::filesystem::create_directories(o.cache_dir);
    std::atomic<size_t> next{0};
    std::mutex mu;
    std::map<std::string, size_t> verdicts;
    size_t programs = 0, cached = 0, fresh = 0, failed = 0, unreadable = 0, bytes = 0;
    double t_translate = 0, t_compile = 0;
    auto t0 = std::chrono::steady_clock::now();
    // Offline compute pipelines are dumped as <name>.cs.gpu + <name>.cs.meta, their state packets apart under the
    // packet's own hash: which packet goes with which program only the device module knows. The batch tries the
    // dumped compute packets on each program (no compile, nothing cached) to say whether it would translate.
    std::vector<std::vector<uint8_t>> packets;
    std::vector<std::string> rest;
    for (auto& f : files) {
        std::vector<uint8_t> b;
        if (f.size() > 7 && f.ends_with(".packet") && read_file(f.c_str(), b) && b.size() == 28 && (b[3] == 0x40)) packets.push_back(b);
        else if (f.ends_with(".packet") || f.ends_with(".cs.meta")) continue;
        else rest.push_back(f);
    }
    files = rest;
    size_t offline_ok = 0, offline_total = 0;
    for (auto& f : files) {
        if (!f.ends_with(".cs.gpu")) continue;
        std::vector<uint8_t> code, meta;
        std::string mpath = f.substr(0, f.size() - 4) + ".meta";
        offline_total++;
        if (!read_file(f.c_str(), code) || !read_file(mpath.c_str(), meta)) {
            verdicts["offline CS: no metadata beside the code"]++;
            continue;
        }
        Options lo = o;
        lo.compile = false, lo.cache_dir.clear();
        std::string first;
        bool ok = false;
        for (auto& p : packets) {
            Result r = translate_offline(code, meta, p, lo);
            if (r.ok) ok = true;
            else if (first.empty()) first = r.error;
        }
        if (ok) offline_ok++;
        verdicts[ok ? "offline CS: lowers with a dumped compute packet (pairing is the device module's)" : packets.empty() ? "offline CS: no compute packet dumped" : "offline CS, not yet: " + first.substr(0, 100)]++;
    }
    auto work = [&] {
        for (;;) {
            size_t i = next.fetch_add(1);
            if (i >= files.size()) return;
            if (files[i].ends_with(".cs.gpu")) continue;  // counted above
            std::vector<uint8_t> file;
            std::string err;
            std::vector<HwStage> stages;
            if (read_file(files[i].c_str(), file)) stages = container_stages(file, &err);
            if (stages.empty()) {
                std::lock_guard<std::mutex> lock(mu);
                unreadable++;
                verdicts["unreadable: " + (err.empty() ? std::string("cannot read file") : err)]++;
                continue;
            }
            for (HwStage st : stages) {
                Result r = translate(file, st, o);
                std::lock_guard<std::mutex> lock(mu);
                programs++;
                t_translate += r.translate_ms, t_compile += r.compile_ms;
                if (r.ok) {
                    (r.from_cache ? cached : fresh)++;
                    bytes += r.dxil.size();
                    verdicts[std::string("translated, ") + hw_stage_name(st) + (r.refl.model != Model::Lane ? std::string(", ") + model_name(r.refl.model) + " model" : r.refl.quad_model ? std::string(", quad model") : std::string(", lane model"))]++;
                } else {
                    failed++;
                    std::string e = r.error.substr(0, r.error.find('\n'));
                    verdicts["not yet: " + e.substr(0, 110)]++;
                }
            }
        }
    };
    run_pool(jobs, work);
    double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("batch: %zu files, %zu programs on %u threads in %.2f s: %zu translated now, %zu from cache, %zu not yet, %zu unreadable\n",
           files.size(), programs, jobs, wall, fresh, cached, failed, unreadable);
    printf("batch: %.1f ms translating, %.1f ms in the host compiler (summed over threads), %zu bytes of DXIL, compiler %ls\n", t_translate,
           t_compile, bytes, dxc_location().c_str());
    if (offline_total)
        printf("batch: %zu offline compute programs (code + metadata), %zu lower with one of the %zu dumped compute packets\n", offline_total,
               offline_ok, packets.size());
    print_counts("verdicts", verdicts);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    // The two whole-dump commands are heavy jobs on the user's PC (CONTRIBUTING.md): they lower their own priority to Idle
    // unless XS_PRIORITY=normal.
    if (argc >= 2 && (!strcmp(argv[1], "batch") || !strcmp(argv[1], "pipelines"))) {
        const char* pr = getenv("XS_PRIORITY");
        if (!pr || strcmp(pr, "normal")) SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    }
    if (argc >= 3 && !strcmp(argv[1], "dump")) return cmd_dump(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "disasm")) return argc >= 4 && !strcmp(argv[2], "--accc") ? cmd_disasm(argv[3], true) : cmd_disasm(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "census")) return cmd_census(argc - 2, argv + 2);
    if (argc >= 3 && !strcmp(argv[1], "translate")) return cmd_translate(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "batch")) return cmd_batch(argc - 2, argv + 2);
    if (argc >= 3 && !strcmp(argv[1], "offline")) return cmd_offline(argc - 2, argv + 2);
    if (argc >= 3 && !strcmp(argv[1], "offline-gfx")) return cmd_offline_gfx(argc - 2, argv + 2);
    if (argc >= 3 && !strcmp(argv[1], "pipelines")) return cmd_pipelines(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "isa")) return cmd_isa(argc - 2, argv + 2);
    fprintf(stderr, "usage: xshader dump|disasm <file>\n"
                    "       xshader translate <file> [-o out.hlsl] [--dxil out.dxil] [--stage CS] [--model lane|wave|paired|hybrid] [--cache dir]\n"
                    "       xshader batch [folder...] --cache <dir> [--jobs N]\n"
                    "       xshader census <file or folder>...\n");
    return 64;
}
