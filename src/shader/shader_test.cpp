// xshader_test: unit tests of the decoder, the zlib reader and the container reader's refusal of bad input.
//
// 1. Fixed vectors: encodings whose meaning follows from the public tables (Mesa aco_opcodes.py opcode numbers,
//    LLVM AMDGPU field layouts); the words are those the console compiler emitted for our OWN test shaders
//    (src\shader\tests\*.hlsl), so no game data is in this file.
// 2. Round trip of the whole table: every opcode Mesa lists for GFX10 is encoded by a small independent
//    encoder written from the format layouts and must decode to itself with the right length.
// 3. Operand numbering, literals, branch targets, SDWA/DPP words.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <vector>

#define NOMINMAX
#include <windows.h>

#include "gfx10.h"
#include "lower.h"
#include "translate.h"
#include "xs_container.h"
#include "xl_content_key.h"
#include "../d3d12_xs/xs_immediate.h"

using namespace xs;
using namespace xs::gfx10;

static int failures = 0, checks = 0;

static void expect(bool ok, const char* what, const std::string& detail = "") {
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s %s\n", what, detail.c_str());
    }
}

static void immediate_slots_test() {
    ImmediateSlots slots;
    std::array<uint16_t, kImmediateHeapEntries> gpu{};
    auto publish = [&](uint32_t slot, uint16_t state) {
        expect(!gpu[slot], "immediate sampler descriptor is only published once");
        gpu[slot] = state;
    };
    ImmediateSlots::Table both{};
    both[0] = 1;
    both[16] = 2;
    const uint16_t recorded = slots.intern(both, publish);
    expect(recorded != 0, "immediate window for both graphics stages");

    ImmediateSlots::Table subset{};
    subset[16] = 2;
    expect(slots.intern(subset, publish) == recorded && slots.used == 2, "sampler window shares exact subset");
    subset[17] = 3;
    expect(slots.intern(subset, publish) == recorded && slots.used == 3, "sampler window fills an unused position");
    for (uint16_t state = 4; state <= 100; ++state) {
        ImmediateSlots::Table other{};
        other[0] = state;
        const uint16_t base = slots.intern(other, publish);
        expect(base && gpu[base - 1] == state, "immediate table capacity exceeds the old 40-block limit");
    }
    expect(gpu[recorded - 1] == 1 && gpu[recorded - 1 + 16] == 2, "previously recorded sampler window stays valid");

    ImmediateSlots full;
    full.states.fill(1);
    full.high = full.used = kImmediateHeapEntries;
    subset[17] = 3;
    expect(full.intern(subset, publish) == 0, "full immediate heap refuses a conflicting table");
    expect(full.used == kImmediateHeapEntries, "refused immediate table leaves the heap intact");
}

static std::string squeeze(std::string s) {
    std::string o;
    for (char c : s)
        if (!(c == ' ' && !o.empty() && o.back() == ' ')) o += c;
    return o;
}

struct Vec {
    std::vector<uint32_t> words;
    const char* text;
};

static const Vec kVectors[] = {
    // scalar
    {{0xBE8C0305}, "s_mov_b32 s12, s5"},
    {{0xBE850380}, "s_mov_b32 s5, 0"},
    {{0xBE8E03C1}, "s_mov_b32 s14, -1"},
    {{0xBE8F03FF, 0x11014FAC}, "s_mov_b32 s15, lit(0x11014fac)"},
    {{0xBE90047E}, "s_mov_b64 s[16:17], exec"},
    {{0xBEFE0410}, "s_mov_b64 exec, s[16:17]"},
    {{0x8AFE7E10}, "s_andn2_b64 exec, s[16:17], exec"},
    {{0x880DFF05, 0x00100000}, "s_or_b32 s13, s5, lit(0x00100000)"},
    {{0x8F048302}, "s_lshl_b32 s4, s2, 3"},
    {{0xBFA00003}, "s_inst_prefetch 0x0003"},
    {{0xBF8CC07F}, "s_waitcnt lgkmcnt(0)"},
    {{0xBF8C3F71}, "s_waitcnt vmcnt(1)"},
    {{0xBF8C0070}, "s_waitcnt vmcnt(0) & lgkmcnt(0)"},
    {{0xBF810000}, "s_endpgm"},
    {{0xBF9F0000}, "s_code_end"},
    {{0xBF88000E}, "s_cbranch_execz label_003C"},
    // scalar memory
    {{0xF4080002, 0xFA000020}, "s_load_dwordx4 s[0:3], s[4:5], 0x000020"},
    {{0xF4080202, 0xFA000000}, "s_load_dwordx4 s[8:11], s[4:5], null"},
    {{0xF4280206, 0xFA000000}, "s_buffer_load_dwordx4 s[8:11], s[12:15], null"},
    {{0xF4200246, 0xFA000004}, "s_buffer_load_dword s9, s[12:15], 0x000004"},
    // vector, one and two operands
    {{0x7E000000}, "v_nop"},
    {{0x7E040D01}, "v_cvt_f32_u32 v2, v1"},
    {{0x7E040B02}, "v_cvt_f32_i32 v2, v2"},
    {{0x7E046702}, "v_sqrt_f32 v2, v2"},
    {{0x7E064903}, "v_floor_f32 v3, v3"},
    {{0x4A020208}, "v_add_nc_u32 v1, s8, v1"},
    {{0x4A0402FF, 0xFFFFFF9C}, "v_add_nc_u32 v2, lit(0xffffff9c), v1"},
    {{0x2C060283}, "v_lshrrev_b32 v3, 3, v1"},
    {{0x3A020303}, "v_xor_b32 v1, v3, v1"},
    {{0x0E0404FF, 0x3EAAAAAB}, "v_mul_legacy_f32 v2, lit(0x3eaaaaab), v2"},
    {{0x360202FF, 0x000000FF}, "v_and_b32 v1, lit(0x000000ff), v1"},
    {{0x02040902}, "v_cndmask_b32 v2, v2, v4, vcc"},
    {{0x200808FF, 0x3FC00000}, "v_max_f32 v4, lit(0x3fc00000), v4"},
    {{0x08060704}, "v_sub_f32 v3, v4, v3"},
    // compares
    {{0x7DA2020A}, "v_cmpx_lt_u32 exec, s10, v1"},
    {{0x7D840681}, "v_cmp_eq_u32 vcc, 1, v3"},
    {{0x7D880290}, "v_cmp_gt_u32 vcc, 16, v1"},
    // three operands, modifiers
    {{0xD7460000, 0x04010C06}, "v_lshl_add_u32 v0, s6, 6, v0"},
    {{0xD76D0001, 0x04060102}, "v_add3_u32 v1, v2, v0, v1"},
    {{0xD54B0002, 0x03C20409}, "v_fma_f32 v2, s9, v2, 0.5"},
    {{0xD5690001, 0x00020203}, "v_mul_lo_u32 v1, s3, v1"},
    {{0xD5880001, 0x20000101}, "v_cvt_i32_f32 v1, -v1"},
    {{0xD58017ED, 0x03FF5B45, 0x830175B7}, "v_nop_xbox_data 0xad4517ed, 0x830175b7"},
    // buffers
    {{0xE0302000, 0x80000100}, "buffer_load_dword v1, v0, s[0:3], 0 idxen"},
    {{0xE0702000, 0x80010200}, "buffer_store_dword v2, v0, s[4:7], 0 idxen"},
};

// Independent encoder for the round trip: minimal operands, per the format layouts.
static bool encode(const OpInfo& oi, std::vector<uint32_t>& w) {
    uint32_t c = oi.code;
    switch (oi.fmt) {
        case Fmt::SOP2: w = {2u << 30 | c << 23 | 1 << 16 | 3 << 8 | 2}; return true;
        case Fmt::SOPK:
            w = {0xBu << 28 | c << 23 | 1 << 16 | 0x1234};
            if (!strcmp(oi.name, "s_setreg_imm32_b32")) w.push_back(0xcafe);  // its value follows as a literal
            return true;
        case Fmt::SOP1: w = {0x17Du << 23 | 1 << 16 | c << 8 | 2}; return true;
        case Fmt::SOPC: w = {0x17Eu << 23 | c << 16 | 3 << 8 | 2}; return true;
        case Fmt::SOPP: w = {0x17Fu << 23 | c << 16 | 4}; return true;
        case Fmt::SMEM: w = {0x3Du << 26 | c << 18 | 4 << 6 | 2, 125u << 25 | 0x40}; return true;
        case Fmt::VOP2:
            w = {c << 25 | 1 << 17 | 3 << 9 | 0x102};
            if (strstr(oi.name, "mamk") || strstr(oi.name, "maak") || strstr(oi.name, "madmk") || strstr(oi.name, "madak")) w.push_back(0x3f800000);  // K
            return true;
        case Fmt::VOP1: w = {0x3Fu << 25 | 1 << 17 | c << 9 | 0x102}; return true;
        case Fmt::VOPC: w = {0x3Eu << 25 | c << 17 | 3 << 9 | 0x102}; return true;
        case Fmt::VOP3: w = {0x35u << 26 | c << 16 | 1, 0x104u << 18 | 0x103u << 9 | 0x102}; return true;
        case Fmt::VOP3P: w = {0x33u << 26 | c << 16 | 1, 0x104u << 18 | 0x103u << 9 | 0x102}; return true;
        case Fmt::DS: w = {0x36u << 26 | c << 18 | 8, 1u << 24 | 4 << 16 | 3 << 8 | 2}; return true;
        case Fmt::MUBUF: w = {0x38u << 26 | c << 18 | 1 << 13, 0x80u << 24 | 2 << 16 | 1 << 8 | 0}; return true;
        case Fmt::MTBUF: w = {0x3Au << 26 | (c & 7) << 16 | 1 << 13, 0x80u << 24 | (c >> 3) << 21 | 2 << 16 | 1 << 8}; return true;
        case Fmt::MIMG: w = {0x3Cu << 26 | (c & 0x7f) << 18 | 0xf << 8 | 1 << 3 | (c >> 7), 3u << 21 | 2 << 16 | 4 << 8 | 0}; return true;
        case Fmt::EXP: w = {0x3Eu << 26 | 12 << 4 | 0xf, 0x03020100}; return true;
        case Fmt::VINTRP: w = {0x32u << 26 | 1 << 18 | c << 16 | 2 << 10 | 1}; return true;
        case Fmt::FLAT: w = {0x37u << 26 | c << 18 | 0u << 14, 1u << 24 | 0x7f << 16 | 2 << 8 | 3}; return true;
        case Fmt::GLOBAL: w = {0x37u << 26 | c << 18 | 2u << 14, 1u << 24 | 0x7f << 16 | 2 << 8 | 3}; return true;
        case Fmt::SCRATCH: w = {0x37u << 26 | c << 18 | 1u << 14, 1u << 24 | 0x7f << 16 | 2 << 8 | 3}; return true;
        default: return false;
    }
}

static std::span<const uint8_t> bytes(std::span<const uint32_t> words) {
    return {reinterpret_cast<const uint8_t*>(words.data()), words.size_bytes()};
}

static std::vector<uint8_t> file_bytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

static bool write_bytes(const std::filesystem::path& path, std::span<const uint8_t> data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), data.size());
    out.close();
    return bool(out);
}

// The shape xs_translate.cpp rect_geometry generates for a position and one float4 output.
static const char* const kRectFixture = R"(struct V {
  float4 m0 : SV_Position;
  float4 m1 : TEXCOORD0;
};
V fourth(V c, V a, V b) {
  V d;
  d.m0 = a.m0 + b.m0 - c.m0;
  d.m1 = a.m1 + b.m1 - c.m1;
  return d;
}
bool same(float a, float b) { return abs(a - b) <= 1e-5 * max(1.0, abs(a)); }
bool corner(float4 c, float4 a, float4 b) {
  return same(c.w, a.w) && same(c.w, b.w) &&
         ((same(c.x, a.x) && same(c.y, b.y)) || (same(c.x, b.x) && same(c.y, a.y)));
}
void rect(V c, V a, V b, inout TriangleStream<V> s) {
  V d = fourth(c, a, b);
  s.Append(c); s.Append(a); s.Append(d); s.RestartStrip();
  s.Append(c); s.Append(d); s.Append(b); s.RestartStrip();
}
[maxvertexcount(6)]
void main(triangle V v[3], inout TriangleStream<V> s) {
  if (corner(v[0].m0, v[1].m0, v[2].m0)) rect(v[0], v[1], v[2], s);
  else if (corner(v[1].m0, v[2].m0, v[0].m0)) rect(v[1], v[2], v[0], s);
  else if (corner(v[2].m0, v[0].m0, v[1].m0)) rect(v[2], v[0], v[1], s);
  else { s.Append(v[0]); s.Append(v[1]); s.Append(v[2]); }
}
)";

// One content-cache lookup of kRectFixture in the folder XL_DXIL_CACHE names (set by cache_test), with the DXC that
// XL_DXC names. Exit 0: served from the cache, 1: compiled and written, 2: no DXIL, 3: another DXC loaded, 4: neither.
static int dxc_identity_child() {
    const auto before = compile_profile();
    std::vector<uint8_t> dxil;
    std::string error;
    if (!compile_hlsl(kRectFixture, "gs_6_0", Options{}, dxil, error) || dxil.empty()) return 2;
    wchar_t wanted[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"XL_DXC", wanted, MAX_PATH);
    if (n && n < MAX_PATH && _wcsicmp(wanted, dxc_location().c_str()) != 0) return 3;
    const auto after = compile_profile();
    if (after.dxc_calls == before.dxc_calls && after.content_hits == before.content_hits + 1) return 0;
    if (after.dxc_calls == before.dxc_calls + 1 && after.content_writes == before.content_writes + 1) return 1;
    return 4;
}

static int cache_test(const char* directory) {
    Options o;
    std::error_code ec;
    const std::filesystem::path path(directory);
    if (!std::filesystem::create_directory(path, ec)) {
        fprintf(stderr, "xshader_test: cache test needs a new directory: %s\n", directory);
        return 1;
    }
    const auto content = std::filesystem::absolute(path / "dxil-content");
    if (!SetEnvironmentVariableW(L"XL_DXIL_CACHE", content.c_str())) {
        fprintf(stderr, "xshader_test: could not select the private content cache\n");
        return 1;
    }
    o.cache_dir = (path / "stage").wstring();
    constexpr uint32_t shader_hash = 0x01234567;
    constexpr uint32_t endpgm = 0xbf810000;
    constexpr uint32_t getpc = 0xbefe1f00;  // unsupported s_getpc_b64 destination EXEC
    constexpr uint32_t nop = 0xbf800000;
    auto equal = [](const Result& a, const Result& b) {
        return a.ok == b.ok && a.error == b.error && a.dxil == b.dxil && a.refl.stage == b.refl.stage &&
               a.refl.model == b.refl.model && a.refl.bindings.size() == b.refl.bindings.size() &&
               a.refl.model_note == b.refl.model_note && a.refl.sites == b.refl.sites && a.refl.gloops == b.refl.gloops &&
               a.refl.barrier_loops == b.refl.barrier_loops;
    };
    auto separate = [&](const Result& result, const Result& cold, const char* name) {
        expect(!result.from_cache && equal(result, cold), name, result.error);
    };

    // An uncompressed CS container with a fixed HASH part and DXBC digest.
    constexpr size_t dxil = 76, native = dxil + 48, payload = native + 16, record = payload + 0x68;
    constexpr size_t instructions = record + 0x88;
    std::vector<uint32_t> container(instructions / 4 + 2);
    auto word = [&](size_t offset, uint32_t value) { container[offset / 4] = value; };
    word(0, 0x43425844), word(4, shader_hash), word(28, 2), word(32, 40), word(36, dxil - 8);
    word(40, 0x48534148), word(44, 20), word(52, shader_hash);
    word(dxil - 8, 0x4c495844), word(dxil - 4, (uint32_t)bytes(container).size() - dxil);
    word(dxil + 0x18, 0x54414458), word(dxil + 0x1c, 1), word(dxil + 0x24, 0xc);
    word(dxil + 0x28, native - dxil), word(dxil + 0x2c, (uint32_t)bytes(container).size() - native);
    word(native, 0x4d535346), word(native + 4, 0x101), word(native + 8, (uint32_t)bytes(container).size() - payload);
    word(payload, 6);
    for (size_t slot : {8, 16, 24, 32, 40, 48, 72}) {
        word(payload + slot, 0xdeadbeef), word(payload + slot + 4, 0xdeadbeef);
    }
    word(payload + 0x60, record - payload);
    word(record, instructions - payload), word(record + 8, 8), word(record + 0x40, (uint32_t)HwStage::CS);
    word(record + 0x7c, 1), word(record + 0x80, 1), word(record + 0x84, 1);
    word(instructions, nop), word(instructions + 4, endpgm);
    auto container_cs = [&](const Options& options) { return translate(bytes(container), HwStage::CS, options); };
    const auto container_first = container_cs(o);
    expect(container_first.ok && !container_first.from_cache && container_cs(o).from_cache, "cache container seed", container_first.error);
    const auto autodetected = translate(bytes(container), HwStage::Unknown, o);
    expect(autodetected.ok && !autodetected.from_cache && equal(autodetected, container_first) &&
           translate(bytes(container), HwStage::Unknown, o).from_cache, "cache autodetected container stage", autodetected.error);
    Options fixture = o;
    fixture.test_single_wave_loops = true;
    separate(container_cs(fixture), container_first, "test-only admission has its own key even without a target");
    fixture.single_wave_target = [] { return true; };
    separate(container_cs(fixture), container_first, "qualified admission has its own key");
    expect(container_cs(fixture).from_cache, "qualified admission hits its own cache");
    word(instructions, getpc);
    const auto container_cold = container_cs({});
    expect(!container_cold.ok && container_cold.error.find("s_getpc_b64") != std::string::npos, "cache container cold control", container_cold.error);
    separate(container_cs(o), container_cold, "cache container code");
    const auto cached_refusal = container_cs(o);
    expect(cached_refusal.from_cache && equal(cached_refusal, container_cold), "cache container refusal hit", cached_refusal.error);

    // The only binding is a table UAV. Changing its root slot must change reflection and host binding.
    uint32_t cs_code[] = {0xf4080100, 0xfa000000, 0x7e000280, 0xe0702000, 0x80010000, endpgm};
    uint32_t cs_meta[] = {0x403, 60, 6, 0, 0, 0, 0x41, 0x0303, 0, 0, 4, 4, 0, 0,
                         0x43, shader_hash, 0, 0, 0, 0};
    uint32_t cs_packet[] = {0x4005cf00, 0x6c090102, 0, 0x10001, 1, 0, 2};
    auto offline_cs = [&](const Options& options) { return translate_offline(bytes(cs_code), bytes(cs_meta), bytes(cs_packet), options); };
    const auto cs_first = offline_cs(o);
    expect(cs_first.ok && cs_first.refl.bindings.size() == 1 && offline_cs(o).from_cache, "cache compute seed", cs_first.error);
    cs_meta[11] |= 3 << 16;
    const auto root_slot = offline_cs(o);
    const auto root_slot_cold = offline_cs({});
    separate(root_slot, root_slot_cold, "cache compute stage metadata");
    expect(root_slot.ok && root_slot.refl.bindings.size() == 1 && root_slot.refl.bindings[0].root_param == 3 &&
           root_slot.dxil != cs_first.dxil, "cache root slot reflected", root_slot.error);

    // Seed two stage identities in an empty directory so each file is identified by its creating call.
    Options integrity = o;
    integrity.cache_dir = (path / "integrity").wstring();
    offline_cs(integrity);
    const auto seeded = std::filesystem::directory_iterator(integrity.cache_dir, ec);
    const auto expected_path = seeded == std::filesystem::directory_iterator{} ? std::filesystem::path{} : seeded->path();
    const auto clean = file_bytes(expected_path);
    cs_meta[11] &= 0xffff;
    offline_cs(integrity);
    std::vector<uint8_t> other;
    for (const auto& entry : std::filesystem::directory_iterator(integrity.cache_dir, ec))
        if (entry.path() != expected_path) other = file_bytes(entry.path());
    cs_meta[11] |= 3 << 16;
    auto rejects_stage = [&](const std::vector<uint8_t>& data, const char* name) {
        expect(write_bytes(expected_path, data), "write stage cache control");
        const auto rebuilt = offline_cs(integrity);
        expect(!rebuilt.from_cache && equal(rebuilt, root_slot) && rebuilt.refl.bindings[0].root_param == 3 &&
               file_bytes(expected_path) == clean, name);
    };
    constexpr size_t stage_header_size = 40, first_binding = stage_header_size + 61;
    expect(clean.size() > first_binding + sizeof(Binding) && !other.empty(), "seeded stage cache controls");
    if (clean.size() > first_binding + sizeof(Binding) && !other.empty()) {
        rejects_stage(other, "stage cache rejects another input's entry");
        std::vector<uint8_t> legacy{'X', 'S', 'C', '5'};
        const auto version = bytes(std::span(&kTranslatorVersion, 1));
        legacy.insert(legacy.end(), version.begin(), version.end());
        legacy.insert(legacy.end(), clean.begin() + stage_header_size, clean.end());
        rejects_stage(legacy, "stage cache rejects XSC5 under the XSC6 name");
        auto changed = clean;
        changed[first_binding + offsetof(Binding, checked_float_view)] ^= 1;
        rejects_stage(changed, "stage cache rejects damaged reflection");
        changed = clean;
        changed.back() ^= 1;  // gloops follows the DXIL payload and model note
        rejects_stage(changed, "stage cache checksums the execution model trailer");
        changed = clean;
        changed.push_back(0);
        const uint32_t size = (uint32_t)(changed.size() - stage_header_size);
        const auto checksum = xl::content_key(changed.data() + stage_header_size, size);
        memcpy(changed.data() + 4, &size, sizeof size);
        memcpy(changed.data() + 24, &checksum, sizeof checksum);
        rejects_stage(changed, "stage cache rejects trailing bytes with a valid checksum");
        rejects_stage({clean.begin(), clean.begin() + stage_header_size - 1}, "stage cache rejects a short header");
        rejects_stage({clean.begin(), clean.end() - 1}, "stage cache rejects a short payload");

        changed.assign(clean.begin(), clean.begin() + stage_header_size);
        const uint32_t oversized = (17u << 20) + 1;
        memcpy(changed.data() + 4, &oversized, sizeof oversized);
        expect(write_bytes(expected_path, changed), "write oversized stage header");
        std::filesystem::resize_file(expected_path, stage_header_size + oversized, ec);
        expect(!ec, "size the oversized stage entry");
        expect(!offline_cs(integrity).from_cache && file_bytes(expected_path) == clean, "stage cache repairs oversized entry");

        const auto short_stage = std::span(clean).first(4);
        expect(write_bytes(expected_path, short_stage), "damage the stage entry before opening it");
        HANDLE reader = CreateFileW(expected_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        expect(reader != INVALID_HANDLE_VALUE, "hold the damaged stage open");
        if (reader != INVALID_HANDLE_VALUE) {
            const auto before = compile_profile();
            const auto translated = offline_cs(integrity);
            const auto after = compile_profile();
            expect(!translated.from_cache && equal(translated, root_slot) && after.stage_writes == before.stage_writes &&
                   after.stage_write_failures == before.stage_write_failures + 1,
                   "stage result survives a counted replacement failure");
            CloseHandle(reader);
            expect(!offline_cs(integrity).from_cache && file_bytes(expected_path) == clean,
                   "next stage lookup repairs the entry after the reader closes");
        }
    }
    cs_code[0] = getpc;
    separate(offline_cs(o), offline_cs({}), "cache compute code");
    cs_code[0] = 0xf4080100;
    cs_packet[3] = 0x10002;
    const auto threadgroup = offline_cs(o);
    separate(threadgroup, offline_cs({}), "cache compute packet");
    expect(threadgroup.ok && threadgroup.refl.threads[0] == 2, "cache threadgroup reflected", threadgroup.error);
    Options wave = o;
    wave.force_model = (int)Model::Wave;
    const auto wave_result = offline_cs(wave);
    expect(wave_result.ok && !wave_result.from_cache && wave_result.refl.model == Model::Wave && offline_cs(wave).from_cache,
           "cache model option", wave_result.error);
    Options source = o;
    source.keep_source = true;
    const auto with_source = offline_cs(source);
    expect(with_source.ok && !with_source.from_cache && !with_source.hlsl.empty(), "cache source option", with_source.error);
    source.compile = false;
    source.keep_source = false;
    const auto hlsl_only = offline_cs(source);
    expect(hlsl_only.ok && !hlsl_only.from_cache && hlsl_only.dxil.empty() && !hlsl_only.hlsl.empty(),
           "cache lowering-only option", hlsl_only.error);

    // AUDIT-fable F4: the paired form's host-wave layout was probed on one adapter and UMD. The stage entry does not
    // depend on the adapter; what is served does: a caller that names a running adapter outside the probe gets the
    // paired program refused by name, fresh or cached, and the refusal is never written.
    {
        const std::string refused = "paired form: host-wave layout confirmed only on the probed adapter";
        Options paired = o;
        paired.force_model = (int)Model::Paired;
        paired.single_wave_target = [] { return true; };
        const auto seed = offline_cs(paired);
        expect(seed.ok && !seed.from_cache && seed.refl.model == Model::Paired && !seed.dxil.empty(),
               "paired seed on the qualified adapter", seed.error);
        const auto hit = offline_cs(paired);
        expect(hit.ok && hit.from_cache && hit.dxil == seed.dxil, "paired entry served on the qualified adapter", hit.error);
        paired.single_wave_target = [] { return false; };
        const auto other = offline_cs(paired);
        expect(!other.ok && other.from_cache && other.dxil.empty() && other.error.rfind(refused, 0) == 0,
               "paired stage entry refused by name on another adapter or driver", other.error);
        paired.single_wave_target = nullptr;
        const auto undeclared = offline_cs(paired);
        expect(undeclared.ok && undeclared.from_cache && undeclared.dxil == seed.dxil,
               "paired entry served to a caller that runs nothing (CPU tools)", undeclared.error);
        Options fresh = paired;
        fresh.cache_dir = (path / "paired-other").wstring();
        fresh.single_wave_target = [] { return false; };
        const auto cold_other = offline_cs(fresh);
        expect(!cold_other.ok && !cold_other.from_cache && cold_other.error.rfind(refused, 0) == 0,
               "fresh paired translation refused by name on another adapter or driver", cold_other.error);
        fresh.single_wave_target = [] { return true; };
        const auto after = offline_cs(fresh);
        expect(after.ok && after.from_cache && after.dxil == seed.dxil,
               "the refusal was not written: the qualified adapter is served the same entry", after.error);
        Options lane = o;
        lane.single_wave_target = [] { return false; };
        const auto lane_other = offline_cs(lane);
        expect(lane_other.ok && lane_other.refl.model != Model::Paired, "other models are served on any adapter",
               lane_other.error);
    }

    uint32_t gfx_packet[0x17c / 4]{};
    gfx_packet[0] = 0x4005d800, gfx_packet[1] = 4;
    gfx_packet[0x84 / 4] = 0x80;  // zero vertex parameters
    gfx_packet[0x90 / 4] = 4;     // four position components
    uint32_t gfx_meta[] = {2, 24, 0, 0, 0x43, shader_hash, 0, 0, 0};
    uint32_t vs_code[] = {0x7e000280, 0xf80008cf, 0, endpgm};  // v0 = 0, exp pos0 v0,v0,v0,v0 done
    uint32_t ps_code[] = {nop, endpgm};
    OfflineGraphics gfx{};
    gfx.packet = bytes(gfx_packet), gfx.vs = {bytes(vs_code), bytes(gfx_meta)}, gfx.ps = {bytes(ps_code), bytes(gfx_meta)};
    const auto gfx_first = translate_offline_graphics(gfx, o);
    const auto gfx_warm = translate_offline_graphics(gfx, o);
    expect(gfx_first.ok && !gfx_first.vs.from_cache && !gfx_first.ps.from_cache && gfx_warm.vs.from_cache && gfx_warm.ps.from_cache,
           "cache graphics seed", gfx_first.error);
    if (pixel_depth_enabled()) {
        gfx_packet[0x68 / 4] = 0x1010;
        const auto early = translate_offline_graphics(gfx, o);
        expect(early.ok && early.ps.dxil != gfx_first.ps.dxil && early.vs.from_cache && !early.ps.from_cache,
               "forced early depth separates only the pixel stage", early.error);
        for (uint32_t invalid : {0x1000u, 0x1210u, 0x1011u, 0x2010u, 0x6011u}) {
            gfx_packet[0x68 / 4] = invalid;
            const auto bad = translate_offline_graphics(gfx, o);
            expect(!bad.ps.ok && (bad.ps.error.starts_with("DEPTH_BEFORE_SHADER") ||
                                  bad.ps.error.starts_with("invalid CONSERVATIVE_Z_EXPORT")), "invalid pixel depth state refused", bad.ps.error);
        }
        gfx_packet[0x68 / 4] = 0;
    }
    ps_code[0] = getpc;
    const auto gfx_code = translate_offline_graphics(gfx, o);
    separate(gfx_code.ps, translate_offline_graphics(gfx, {}).ps, "cache graphics code");
    expect(gfx_code.vs.from_cache && !gfx_code.ps.ok, "cache unrelated vertex stage reused");
    ps_code[0] = nop;
    auto ps_meta = std::vector<uint32_t>(std::begin(gfx_meta), std::end(gfx_meta));
    ps_meta[3] = 1;
    gfx.ps.meta = bytes(ps_meta);
    separate(translate_offline_graphics(gfx, o).ps, translate_offline_graphics(gfx, {}).ps, "cache graphics stage metadata");
    gfx.ps.meta = bytes(gfx_meta);
    gfx_packet[0x4c / 4] = 1 << 12;
    separate(translate_offline_graphics(gfx, o).ps, translate_offline_graphics(gfx, {}).ps, "cache pixel float mode");
    gfx_packet[0x4c / 4] = 0;
    gfx_packet[0x84 / 4] = 0;
    separate(translate_offline_graphics(gfx, o).ps, translate_offline_graphics(gfx, {}).ps, "cache vertex output layout in pixel key");
    gfx_packet[0x84 / 4] = 0x80;
    gfx_packet[0xd0 / 4] = (1u << 30) | 1u;
    const auto blend = translate_offline_graphics(gfx, o);
    expect(blend.state_ok && blend.state.rt[0].blend && blend.vs.from_cache && blend.ps.from_cache,
           "cache graphics blend-only reuse", blend.error);

    // Exercise the compiler cache independently of native translation and the versioned stage lookup.
    const auto compiler_root = path / "compiler";
    std::filesystem::create_directory(compiler_root);
    Options a, b;
    a.cache_dir = (compiler_root / "a").wstring();
    b.cache_dir = (compiler_root / "b").wstring();
    const auto start = compile_profile();
    const std::string shader = "[numthreads(1,1,1)] void main() {}";
    auto compile = [&](const std::string& code, const char* profile, const Options& options) {
        std::vector<uint8_t> dxil;
        std::string error;
        expect(compile_hlsl(code, profile, options, dxil, error) && !dxil.empty(), "content cache compile", error);
        return dxil;
    };
    std::set<std::filesystem::path> existing;
    for (const auto& entry : std::filesystem::directory_iterator(content, ec))
        existing.insert(entry.path());
    const auto first = compile(shader, "cs_6_0", a);
    const auto cold = compile_profile();
    expect(cold.dxc_calls == start.dxc_calls + 1 && cold.content_writes == start.content_writes + 1, "content cache seed");
    expect(compile(shader, "cs_6_0", b) == first, "content cache bytes in a second stage cache");
    const auto warm = compile_profile();
    expect(warm.dxc_calls == cold.dxc_calls && warm.content_hits == cold.content_hits + 1, "content cache skips DXC");
    std::vector<std::filesystem::path> added;
    for (const auto& entry : std::filesystem::directory_iterator(content, ec)) {
        if (entry.path().extension() == L".xcd" && !existing.contains(entry.path())) added.push_back(entry.path());
    }
    expect(added.size() == 1, "locate the content entry created by the seed compile");
    if (added.size() == 1) {
        const auto& entry = added.front();
        const auto clean_entry = file_bytes(entry);
        expect(clean_entry.size() == 40 + first.size() && !first.empty() &&
               memcmp(clean_entry.data() + 40, first.data(), first.size()) == 0, "the new content entry holds the seeded DXIL");
        if (clean_entry.size() >= 40) {
            expect(write_bytes(entry, std::span(clean_entry).first(4)), "truncate the seeded content entry");
            expect(compile(shader, "cs_6_0", b) == first && file_bytes(entry) == clean_entry,
                   "content cache recovers exact bytes after a truncated entry");
            expect(compile_profile().dxc_calls == warm.dxc_calls + 1, "content cache recompiles a truncated entry");

            std::vector<uint8_t> header(clean_entry.begin(), clean_entry.begin() + 40);
            const uint32_t oversized = (16u << 20) + 1;
            memcpy(header.data() + 4, &oversized, sizeof oversized);
            expect(write_bytes(entry, header), "write oversized content header");
            std::filesystem::resize_file(entry, header.size() + oversized, ec);
            expect(!ec, "size the oversized content entry");
            expect(compile(shader, "cs_6_0", b) == first && file_bytes(entry) == clean_entry,
                   "content cache recovers exact bytes after an oversized entry");
            expect(compile_profile().dxc_calls == warm.dxc_calls + 2, "content cache recompiles an oversized entry");

            expect(write_bytes(entry, std::span(clean_entry).first(4)), "damage the content entry before opening it");
            HANDLE reader = CreateFileW(entry.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            expect(reader != INVALID_HANDLE_VALUE, "hold the damaged content open");
            if (reader != INVALID_HANDLE_VALUE) {
                const auto before = compile_profile();
                const auto compiled = compile(shader, "cs_6_0", b);
                const auto after = compile_profile();
                expect(compiled == first && after.content_writes == before.content_writes &&
                       after.content_write_failures == before.content_write_failures + 1,
                       "content result survives a counted replacement failure");
                CloseHandle(reader);
                expect(compile(shader, "cs_6_0", b) == first && file_bytes(entry) == clean_entry,
                       "next content lookup repairs the entry after the reader closes");
            }
        }
    }
    const auto repaired = compile_profile();
    expect(compile(shader, "cs_6_6", b) != first, "content cache separates shader profiles");
    expect(compile("[numthreads(2,1,1)] void main() {}", "cs_6_0", b) != first, "content cache separates HLSL inputs");
    expect(compile_profile().dxc_calls == repaired.dxc_calls + 2, "content cache invalidation reaches DXC");

    // Cross-version reuse (README.md "Incremental recounts"): a version bump re-translates; an unchanged translation
    // reaches neither DXC nor new DXIL, a changed one is compiled anew and never served from the old entries.
    {
        auto mutate_threads = [](std::string& hlsl, const uint8_t*) {
            const auto at = hlsl.find("[numthreads(");
            if (at != std::string::npos) hlsl.insert(at + 12, "1 + ");
        };
        Options v = o;  // the stage directory holds this program's entry (the last offline_cs(o) above)
        const auto base = offline_cs(v);
        expect(base.ok && base.from_cache, "cross-version seed", base.error);
        v.test_version_salt = 1;
        const auto p0 = compile_profile();
        const auto bumped = offline_cs(v);
        const auto p1 = compile_profile();
        expect(bumped.ok && !bumped.from_cache && bumped.dxil == base.dxil && p1.dxc_calls == p0.dxc_calls &&
               p1.content_hits == p0.content_hits + 1 && p1.translated == p0.translated + 1,
               "version bump, unchanged translation: translated again, DXC skipped, the same DXIL", bumped.error);
        expect(offline_cs(v).from_cache, "version bump: the new version's own stage entry");
        v.test_version_salt = 2;
        v.test_hlsl_mutation = mutate_threads;
        const auto mutated = offline_cs(v);
        const auto p2 = compile_profile();
        expect(mutated.ok && !mutated.from_cache && mutated.dxil != base.dxil && p2.dxc_calls == p1.dxc_calls + 1 &&
               p2.content_misses == p1.content_misses + 1,
               "version bump, changed translation: compiled anew, the old DXIL is not served", mutated.error);
        Options plain;  // no stage cache: translation and compilation of the mutated text on their own
        plain.test_hlsl_mutation = mutate_threads;
        const auto mutated_plain = offline_cs(plain);
        expect(mutated_plain.ok && mutated_plain.dxil == mutated.dxil, "the changed translation's DXIL is its own");
        // CONTROL: the same code change WITHOUT a version bump (salt 1, whose entry exists) is served the stale stage
        // entry. The version is the only identity of the translator's code in the stage key, so every change of its
        // output must bump it; downstream of it (content cache, host pipeline names) every key is the bytes.
        v.test_version_salt = 1;
        const auto stale = offline_cs(v);
        expect(stale.from_cache && stale.dxil == base.dxil,
               "control: a changed translation without a version bump is served the old stage entry");

        // XS_TEST_MUTATE (Options::test_mutate stands for it; audit F1): a mutating run is never served a production
        // entry and never leaves its mutant where a run without the switch would find it. Salt 3 is a key space no
        // entry exists in yet, so the clean run after the mutating one proves nothing was published there.
        char program[33];
        for (int i = 0; i < 16; i++) snprintf(program + 2 * i, 3, "%02x", base.refl.hash[i]);
        Options m = o;
        m.test_version_salt = 3;
        m.test_mutate = program;
        const auto w0 = compile_profile();
        const auto mutant = offline_cs(m);
        const auto mutant_again = offline_cs(m);
        const auto w1 = compile_profile();
        expect(mutant.ok && !mutant.from_cache && mutant.dxil == mutated.dxil && mutant_again.ok &&
               !mutant_again.from_cache && mutant_again.dxil == mutated.dxil && w1.stage_writes == w0.stage_writes,
               "XS_TEST_MUTATE: the mutant is translated fresh each time and never written to the stage cache", mutant.error);
        Options clean = m;
        clean.test_mutate.clear();
        const auto after_mutant = offline_cs(clean);
        expect(after_mutant.ok && !after_mutant.from_cache && after_mutant.dxil == base.dxil,
               "XS_TEST_MUTATE: the next run without it is not served the mutant", after_mutant.error);
        const auto clean_cached = offline_cs(clean);
        expect(clean_cached.from_cache && clean_cached.dxil == base.dxil, "XS_TEST_MUTATE: the clean run's own entry");
        // the key side on its own: with a clean entry now present under salt 3, a mutating run still gets the mutant
        const auto mutant_over_clean = offline_cs(m);
        expect(mutant_over_clean.ok && !mutant_over_clean.from_cache && mutant_over_clean.dxil == mutated.dxil,
               "XS_TEST_MUTATE: folded into the stage key, a mutating run is not served the clean entry");
        expect(offline_cs(clean).from_cache && offline_cs(clean).dxil == base.dxil,
               "XS_TEST_MUTATE: the clean entry survives a mutating run");
    }

    // AUDIT-fable F3: d3d12_xs's rectangle geometry stage (xs_translate.cpp rect_geometry) is compiled through this
    // cache only. A generator change is a text change, a new DXC binary a new identity; both give a new artifact, and a
    // damaged entry of the same size is not served.
    {
        auto entries = [&] {
            std::set<std::filesystem::path> out;
            for (const auto& entry : std::filesystem::directory_iterator(content, ec))
                if (entry.path().extension() == L".xcd") out.insert(entry.path());
            return out;
        };
        auto added_since = [&](const std::set<std::filesystem::path>& before) {
            std::vector<std::filesystem::path> out;
            for (const auto& p : entries())
                if (!before.contains(p)) out.push_back(p);
            return out;
        };
        const auto before_gs = entries();
        const auto gs_start = compile_profile();
        const auto gs_first = compile(kRectFixture, "gs_6_0", a);
        const auto gs_new = added_since(before_gs);
        expect(gs_new.size() == 1 && compile_profile().dxc_calls == gs_start.dxc_calls + 1, "rect geometry stage seeds one entry");
        expect(compile(kRectFixture, "gs_6_0", b) == gs_first && compile_profile().dxc_calls == gs_start.dxc_calls + 1,
               "rect geometry stage served from the content cache");
        std::string generator = kRectFixture;
        const auto tolerance = generator.find("1e-5");
        expect(tolerance != std::string::npos, "rect fixture has a tolerance to change");
        generator.replace(tolerance, 4, "2e-5");
        const auto before_generator = entries();
        const auto gs_changed = compile(generator, "gs_6_0", b);
        expect(gs_changed != gs_first && added_since(before_generator).size() == 1 &&
               compile_profile().dxc_calls == gs_start.dxc_calls + 2, "a generator change gives a new artifact");
        if (gs_new.size() == 1) {
            const auto clean_gs = file_bytes(gs_new.front());
            auto damaged = clean_gs;
            damaged.back() ^= 0x5a;  // same size, valid header: only the payload hash can tell
            expect(write_bytes(gs_new.front(), damaged), "damage the rect entry's payload");
            const auto calls = compile_profile().dxc_calls;
            expect(compile(kRectFixture, "gs_6_0", b) == gs_first && compile_profile().dxc_calls == calls + 1 &&
                   file_bytes(gs_new.front()) == clean_gs, "a damaged rect entry is not served and is repaired");
        }
        // Another DXC binary (here the same release with bytes appended, so it still loads) must not be served
        // this one's artifact. g_dxc is per process: the lookups run in children (--dxc-identity-child).
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const std::filesystem::path loaded(dxc_location());
        const auto other_dir = std::filesystem::absolute(path / "other-dxc");
        std::filesystem::create_directory(other_dir, ec);
        std::filesystem::copy_file(loaded, other_dir / "dxcompiler.dll", ec);
        expect(!ec, "copy the loaded DXC", ec.message());
        if (std::filesystem::exists(loaded.parent_path() / "dxil.dll"))
            std::filesystem::copy_file(loaded.parent_path() / "dxil.dll", other_dir / "dxil.dll", ec);
        {
            std::ofstream tail(other_dir / "dxcompiler.dll", std::ios::binary | std::ios::app);
            tail.write("xshader_test DXC identity", 25);
        }
        wchar_t saved_dxc[MAX_PATH];
        const DWORD saved_length = GetEnvironmentVariableW(L"XL_DXC", saved_dxc, MAX_PATH);
        auto child = [&](const wchar_t* dxc) {
            SetEnvironmentVariableW(L"XL_DXC", dxc);
            std::wstring line = L"\"" + std::wstring(self) + L"\" --dxc-identity-child";
            STARTUPINFOW si{sizeof si};
            PROCESS_INFORMATION pi{};
            DWORD code = 99;
            if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 120000);
                GetExitCodeProcess(pi.hProcess, &code);
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
            }
            SetEnvironmentVariableW(L"XL_DXC", saved_length && saved_length < MAX_PATH ? saved_dxc : nullptr);
            return code;
        };
        const std::wstring this_dxc = loaded.wstring(), other_dxc = (other_dir / "dxcompiler.dll").wstring();
        const auto before_other = entries();
        expect(child(this_dxc.c_str()) == 0, "another process with the same DXC is served the rect entry");
        expect(child(other_dxc.c_str()) == 1 && added_since(before_other).size() == 1,
               "another DXC binary is not served this one's rect entry and writes its own");
        expect(child(other_dxc.c_str()) == 0, "the other DXC binary is served its own entry");
    }

    printf("xshader_test: cache identity: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}

// CPU-only control-flow fixtures. A group barrier in a divergent arm must never be
// submitted to a device as a negative control.
static void mesh_barrier_test() {
    ir::Function f;
    Program g;
    f.stage = static_cast<uint8_t>(g.stage = HwStage::MS);
    f.threads[0] = 128;
    f.blocks.resize(5);
    for (size_t i = 0; i < f.blocks.size(); ++i) f.blocks[i].offset = uint32_t(i * 4);
    auto branch = [&](size_t from, size_t to) {
        auto& b = f.blocks[from];
        b.term = ir::TermK::Branch;
        b.cond = ir::Val::scc();
        b.target = f.blocks[to].offset;
    };
    branch(0, 3);
    branch(1, 2);
    f.blocks[2].term = ir::TermK::Jump;
    f.blocks[2].target = 16;
    f.blocks[4].term = ir::TermK::End;
    ir::Stmt sync;
    sync.op = ir::Opc::Barrier;
    ir::Stmt write;
    f.lds_dwords = 1;
    write.op = ir::Opc::LdsStore;
    write.a = ir::Val::imm(0);
    write.c = ir::Val::imm(17);
    f.blocks[2].stmts = {write, sync};
    ir::Stmt read;
    read.op = ir::Opc::LdsLoad;
    read.a = ir::Val::imm(0);
    read.dst = ir::Val::v(0);
    f.blocks[3].stmts = {sync, read};
    auto emit = [&] { return emit_hlsl(f, {}, g); };
    auto source = emit();
    const std::string op = "GroupMemoryBarrierWithGroupSync();";
    size_t phase = source.find("\n    " + op);
    expect(phase != std::string::npos && source.find(op) == source.rfind(op) &&
           source.find("] = 0x11u;") < phase && phase < source.find("v0 = xl_lds[min(") &&
           source.find("v0 = xl_lds[min(") != std::string::npos, "mesh alternatives rendezvous once between write and read");
    branch(1, 4);
    expect(emit().find("both native wave paths") == std::string::npos, "path skipping both barriers prevents coalescing");
    branch(1, 2);
    f.blocks[3].stmts.insert(f.blocks[3].stmts.begin(), write);
    expect(emit().find("both native wave paths") == std::string::npos, "right-side work before sync prevents coalescing");
}

static void single_wave_loop_test() {
    static_assert(single_wave_adapter(0x10de, 0x2c02, kSingleWaveUmd));
    static_assert(!single_wave_adapter(0x10de, 0x2c02, kSingleWaveUmd + 1));
    static_assert(!single_wave_adapter(0x10de, 0x2c03, kSingleWaveUmd));
    static_assert(!single_wave_adapter(0x1414, 0x2c02, kSingleWaveUmd));
    ir::Function f;
    Program g;
    f.stage = static_cast<uint8_t>(g.stage = HwStage::CS);
    f.wave = true;
    f.form = 1;
    f.wave_size = 64;
    f.threads[0] = f.threads[1] = 8;
    f.blocks.resize(3);
    auto& loop = f.blocks[1];
    loop.offset = 4;
    loop.term = ir::TermK::Branch;
    loop.target = 4;
    loop.cond = ir::Val::scc();
    f.lds_dwords = 64;
    ir::Stmt store, note, load;
    store.op = ir::Opc::LdsStore;
    store.lane = true;
    store.a = ir::Val::imm(4);
    store.c = ir::Val::imm(17);
    note.op = ir::Opc::Note;
    load.op = ir::Opc::LdsLoad;
    load.lane = true;
    load.a = ir::Val::imm(4);
    load.dst = ir::Val::v(0);
    loop.stmts = {store, note, load};
    f.blocks[2].offset = 8;
    f.blocks[2].term = ir::TermK::End;
    auto check = [&](bool specialized) {
        EmitInfo info;
        const auto source = emit_hlsl(f, {}, g, &info);
        expect(!source.empty() && info.order_sites == 2 && info.sites >= 2 && source.find(" XL_SYNC\n") != std::string::npos,
               "single-wave loop orders the read after the write and the next write after the read");
        expect(info.barrier_loops == 1 && (info.gloops == 0) == specialized && (source.find("xl_xa[2]") == std::string::npos) == specialized,
               "single-wave loop termination applies only to a measured, full, paired group");
    };
    g.single_wave_loops = true;
    check(true);
    f.threads[1] = 16;
    check(false);
    f.threads[1] = 8;
    g.single_wave_loops = false;
    check(false);
}

// Dword buffers (translator 118, gate T3): the declarations and accesses the emitter writes for kind 11, the signed
// form (int elements, gate M3) and its refusal, and negative controls: each check must catch a mutation of the text.
static ir::Function dword_function(bool both_signs) {
    ir::Function f;
    f.stage = static_cast<uint8_t>(HwStage::CS);
    f.threads[0] = f.threads[1] = f.threads[2] = 1;
    f.blocks.resize(1);
    f.blocks[0].term = ir::TermK::End;
    ir::Resource r;
    r.root_type = 3;
    r.cls = 1, r.kind = 12, r.stride = 16, r.table_index = 0, r.written = true;   // a structured UAV
    f.resources.push_back(r);
    r.kind = 11, r.stride = 0, r.table_index = 1;                                // a raw UAV with signed min
    f.resources.push_back(r);
    r.cls = 2, r.kind = 13, r.table_index = 0, r.written = false, r.cb_bytes = 64;  // a table constant buffer
    f.resources.push_back(r);
    auto st = [&](ir::Opc op, int res, ir::Val dst, ir::Val a, ir::Val b, uint32_t imm, ir::Val c = {}, uint8_t aux = 0) {
        ir::Stmt s;
        s.op = op, s.res = res, s.dst = dst, s.a = a, s.b = b, s.imm = imm, s.c = c, s.aux = aux;
        f.blocks[0].stmts.push_back(s);
    };
    using ir::Val;
    st(ir::Opc::BufLoad, 0, Val::v(0), Val::imm(0), Val::imm(8), 4);              // constant address: folded to [3u]
    st(ir::Opc::BufLoad, 0, Val::v(1), Val::v(2), Val::v(3), 4);                  // by element: (v2 * 16 + v3 + 4) >> 2
    st(ir::Opc::BufStore, 0, {}, Val::v(2), Val::imm(12), 0, Val::v(0));
    st(ir::Opc::BufAtomic, 1, Val::v(4), Val::imm(0), Val::v(3), 0, Val::v(1), (uint8_t)ir::Atomic::MinS);
    st(ir::Opc::BufAtomic, 1, {}, Val::imm(0), Val::imm(4), 0, Val::v(1), (uint8_t)ir::Atomic::Add);
    if (both_signs) st(ir::Opc::BufAtomic, 1, {}, Val::imm(0), Val::imm(4), 0, Val::v(1), (uint8_t)ir::Atomic::MaxU);
    st(ir::Opc::BufLoad, 1, Val::v(5), Val::imm(0), Val::v(3), 0);
    st(ir::Opc::BufStore, 1, {}, Val::imm(0), Val::imm(16), 0, Val::v(5));
    st(ir::Opc::CbLoad, 2, Val::v(6), Val::imm(20), {}, 0);                       // [5u]
    st(ir::Opc::CbLoad, 2, Val::v(7), Val::v(3), {}, 8);                          // [(v3 + 8u) >> 2]
    st(ir::Opc::DescWord, 0, Val::v(8), {}, {}, 2, {}, 4);                        // NUM_RECORDS of the structured view
    st(ir::Opc::DescWord, 1, Val::v(9), {}, {}, 2, {}, 4);                        // NUM_RECORDS of the raw view
    return f;
}
static void dword_emit_test() {
    ir::Function f = dword_function(false);
    std::string error;
    expect(raw_buffers(f, error) && error.empty(), "dword buffers: raw_buffers accepts one sign of min/max", error);
    expect(f.resources[0].kind == 11 && f.resources[0].stride == 16 && !f.resources[0].signed_dwords &&
           f.resources[1].kind == 11 && f.resources[1].signed_dwords && f.resources[2].kind == 11 && f.resources[2].cls == 0,
           "dword buffers: structured, raw and table constant buffers become kind 11; signed min -> int elements (M3)");
    Program g;
    g.stage = HwStage::CS;
    const std::string hlsl = emit_hlsl(f, {}, g);
    // The checks, as one function of the text, so the mutations below run through the same code.
    auto failures = [](const std::string& s) {
        std::vector<std::string> bad;
        auto has = [&](const char* t) { return s.find(t) != std::string::npos; };
        if (has("ByteAddressBuffer")) bad.push_back("a ByteAddressBuffer declaration");
        if (!has("RWStructuredBuffer<uint>")) bad.push_back("no RWStructuredBuffer<uint>");
        if (!has("RWStructuredBuffer<int>")) bad.push_back("no RWStructuredBuffer<int> for the signed resource");
        if (!has("StructuredBuffer<uint>") || !has("t0, space")) bad.push_back("the constant buffer is no StructuredBuffer<uint> at t0");
        if (!has("[3u]")) bad.push_back("constant address 8 + 4 not folded to dword 3");
        if (!has("[(v2 * 16u + (v3 + 4u)) >> 2]") && !has("* 16u + (v3 + 4u)) >> 2]")) bad.push_back("element address not >> 2");
        if (!has("[5u]")) bad.push_back("constant buffer dword 5");
        if (!has("+ 8u) >> 2]")) bad.push_back("constant buffer computed address not >> 2");
        if (!has("InterlockedMin(") || !has("{ int xl_o")) bad.push_back("the signed min without an int old value");
        if (!has("(uint)")) bad.push_back("int elements read without a cast to uint");
        if (!has("= (int)")) bad.push_back("int elements stored without a cast");
        if (!has("e / 4u")) bad.push_back("structured NUM_RECORDS not dwords / (16 / 4) (S1)");
        if (!has("min(e, 0x3fffffffu) * 4u")) bad.push_back("raw NUM_RECORDS not min(dwords, 0x3fffffff) * 4 (S1)");
        return bad;
    };
    const auto bad = failures(hlsl);
    std::string all;
    for (auto& b : bad) all += b + "; ";
    expect(bad.empty(), "dword buffers: emitted declarations and accesses", all + "\n" + hlsl);
    // Negative controls: each mutation of the text must fail the checks.
    auto replaced = [&](std::string s, const std::string& from, const std::string& to) {
        for (size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
        return s;
    };
    const std::pair<const char*, const char*> mutations[] = {
        {" >> 2]", "]"},                                        // the shift dropped
        {"RWStructuredBuffer<int>", "RWStructuredBuffer<uint>"},  // uint on the signed resource
        {"int xl_o", "uint xl_o"},
        {"[3u]", "[11u]"},                                      // a byte index for a dword index
        {"StructuredBuffer<uint>", "ByteAddressBuffer"},
        {"e / 4u", "e"},                                        // NUM_RECORDS in dwords, not elements
    };
    int caught = 0;
    for (auto& m : mutations) caught += replaced(hlsl, m.first, m.second) != hlsl && !failures(replaced(hlsl, m.first, m.second)).empty();
    expect(caught == (int)std::size(mutations), "dword buffers: every mutation of the emitted text is caught",
           std::to_string(caught) + " of " + std::to_string(std::size(mutations)));
    // M3: signed and unsigned min/max on one resource is refused by name; with the scan removed (control) it would pass.
    ir::Function both = dword_function(true);
    error.clear();
    expect(!raw_buffers(both, error) && error == "signed and unsigned min/max atomics on one buffer",
           "dword buffers: signed and unsigned min/max on one buffer are refused (M3)", error);
    // Fable audit S1: NUM_RECORDS of a structured buffer whose stride is not a multiple of 4 is refused by name (the
    // dword view drops the tail, so whole elements are not recoverable); stride 8 (control) still translates, and the
    // emitter refuses the form itself when handed such a resource directly (backstop).
    const char* odd = "NUM_RECORDS of a structured buffer whose stride is not a multiple of 4";
    for (uint32_t stride : {6u, 8u, 2u, 12u}) {
        ir::Function g6 = dword_function(false);
        g6.resources[0].stride = stride;
        error.clear();
        const bool ok = raw_buffers(g6, error);
        const bool refuse = stride % 4 != 0;
        expect(ok == !refuse && (refuse ? error == odd : error.empty()),
               "dword buffers: NUM_RECORDS of a structured buffer refused exactly when its stride is not on 4 bytes (S1)",
               std::to_string(stride) + ": " + error);
        if (refuse) {
            g6.resources[0].kind = 11;   // past raw_buffers: the emitter's own refusal
            EmitInfo ei;
            const std::string text = emit_hlsl(g6, {}, g, &ei);
            expect(text.empty() && ei.error == odd, "dword buffers: the emitter refuses an odd-stride NUM_RECORDS too (S1)",
                   std::to_string(stride) + ": " + ei.error);
        }
    }
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--dxc-identity-child")) return dxc_identity_child();
    {
        OfflinePipeline packet{};
        GraphicsState state;
        std::string error;
        packet.kind = 6;
        packet.topology = 1;  // input assembly says points, independently of mesh output
        for (unsigned primitive = 0; primitive < 4; ++primitive) {
            packet.mesh_prim = primitive;
            const unsigned expected[] = {0, 2, 3, 0};
            expect(decode_graphics_state(packet, state, error) && state.mesh_topology == expected[primitive] &&
                   state.topology == 1, "mesh output topology comes from the shader packet", error);
        }
        packet.kind = 4;
        packet.mesh_prim = 2;
        expect(decode_graphics_state(packet, state, error) && !state.mesh_topology,
               "a vertex pipeline has no mesh output topology", error);
    }
    immediate_slots_test();
    mesh_barrier_test();
    single_wave_loop_test();
    dword_emit_test();
    if (argc == 3 && !strcmp(argv[1], "--cache-test")) return cache_test(argv[2]);
    // 1. fixed vectors
    for (auto& v : kVectors) {
        Inst in = decode(v.words, 0);
        std::string text = squeeze(to_string(in));
        expect(text == v.text, "vector", std::string("want \"") + v.text + "\" got \"" + text + "\"");
        expect(in.words == v.words.size(), "vector length", v.text);
    }
    // 2. every opcode of the table
    size_t table = 0, skipped = 0;
    for (int i = 0; i < (int)Op::v_nop_xbox_data; i++) {
        const OpInfo& oi = info((Op)i);
        std::vector<uint32_t> w;
        if (!encode(oi, w)) {
            skipped++;
            continue;
        }
        // Mesa lists two names for one number in a few places (v_interp_p2_f16 / _hi_): the first decodes.
        Inst in = decode(w, 0);
        const OpInfo& got = info(in.op);
        bool same = got.fmt == oi.fmt && got.code == oi.code;
        // a VOP3 number below 0x200 may name a VOP1/VOP2/compare opcode in its three-operand form
        expect(same, "table round trip", std::string(oi.name) + " decoded as " + got.name);
        expect(in.words == w.size(), "table length", oi.name);
        table++;
    }
    // VOP2, VOP1 and compare opcodes in three-operand form: VOP2 at +0x100, VOP1 at +0x180, compares at +0
    for (int i = 0; i < (int)Op::v_nop_xbox_data; i++) {
        const OpInfo& oi = info((Op)i);
        uint32_t c3;
        if (oi.fmt == Fmt::VOP2) c3 = 0x100 + oi.code;
        else if (oi.fmt == Fmt::VOP1 && oi.code != 0) c3 = 0x180 + oi.code;
        else if (oi.fmt == Fmt::VOPC) c3 = oi.code;
        else continue;
        std::vector<uint32_t> w = {0x35u << 26 | c3 << 16 | 1, 0x104u << 18 | 0x103u << 9 | 0x102};
        Inst in = decode(w, 0);
        expect(in.op == (Op)i && in.vop3 && in.words == 2, "three-operand form", oi.name);
    }
    // 3. operand numbering (LLVM AMDGPUAsmGFX10 "Operands")
    {
        Operand o;
        struct { uint16_t enc; uint32_t bits; const char* text; } k[] = {
            {128, 0, "0"}, {129, 1, "1"}, {192, 64, "64"}, {193, 0xffffffff, "-1"}, {208, 0xfffffff0, "-16"},
            {240, 0x3f000000, "0.5"}, {241, 0xbf000000, "-0.5"}, {242, 0x3f800000, "1.0"}, {243, 0xbf800000, "-1.0"},
            {244, 0x40000000, "2.0"}, {245, 0xc0000000, "-2.0"}, {246, 0x40800000, "4.0"}, {247, 0xc0800000, "-4.0"}};
        for (auto& c : k) {
            o.enc = c.enc;
            expect(o.const_bits() == c.bits && operand_to_string(o) == c.text, "constant operand", c.text);
        }
        o.enc = 106, o.width = 2;
        expect(operand_to_string(o) == "vcc", "vcc");
        o.enc = 126;
        expect(operand_to_string(o) == "exec", "exec");
        o.enc = 125, o.width = 1;
        expect(operand_to_string(o) == "null", "null");
        o.enc = 256 + 7, o.width = 4;
        expect(operand_to_string(o) == "v[7:10]", "vgpr range");
    }
    {   // branch targets are relative to the next instruction, in words
        std::vector<uint32_t> w = {0xBF800000, 0xBF820002, 0xBF800000, 0xBF85FFFC};
        expect(decode(w, 1).target == 16 && decode(w, 3).target == 0, "branch target");
        // SDWA and DPP words: one extra word, the real first operand inside
        // (hand-encoded from the layouts) v_mov_b32 v3, v5 dst_sel:BYTE_1 src0_sel:WORD_0
        std::vector<uint32_t> sdwa = {0x7E0602F9, 0x06040105};
        Inst s = decode(sdwa, 0);
        expect(s.has_sdwa && s.words == 2 && s.src[0].enc == 256 + 5 && s.sdwa_dst_sel == 1 && s.sdwa_src_sel[0] == 4, "sdwa");
        expect(squeeze(to_string(s)) == "v_mov_b32 v3, v5 dst_sel:BYTE_1 src0_sel:WORD_0", "sdwa text", to_string(s));
        // v_add_nc_u32 v7, v9, v4 quad_perm:[1,0,3,2]
        std::vector<uint32_t> dpp = {0x4A0E08FA, 0xFF00B109};
        Inst d = decode(dpp, 0);
        expect(d.has_dpp && d.words == 2 && d.dpp_ctrl == 0xB1 && !d.dpp_bound_ctrl && d.src[0].enc == 256 + 9, "dpp");
        expect(squeeze(to_string(d)) == "v_add_nc_u32 v7, v9, v4 quad_perm:[1,0,3,2]", "dpp text", to_string(d));
        // unknown words never crash and take one word
        std::vector<uint32_t> junk = {0xC7FFFFFF, 0xFFFFFFFF};
        expect(decode(junk, 0).op == Op::unknown && decode(junk, 0).words == 1, "unknown word");
    }
    // 4. zlib: a stored block and a fixed-Huffman block ("hello hello hello" by a standard deflater)
    {
        const uint8_t stored[] = {0x78, 0x01, 0x01, 0x03, 0x00, 0xfc, 0xff, 'a', 'b', 'c', 0x02, 0x4d, 0x01, 0x27};
        std::vector<uint8_t> out;
        expect(inflate_zlib(stored, out, 3) && out.size() == 3 && !memcmp(out.data(), "abc", 3), "inflate stored");
        const uint8_t fixed[] = {0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x90, 0x00, 0x3a, 0x2e, 0x06, 0x7d};
        expect(inflate_zlib(fixed, out, 17) && std::string(out.begin(), out.end()) == "hello hello hello", "inflate fixed");
        uint8_t bad[sizeof fixed];
        memcpy(bad, fixed, sizeof fixed);
        bad[sizeof bad - 1] ^= 1;  // checksum
        expect(!inflate_zlib(bad, out, 17), "inflate checksum");
    }
    // 5. the container reader refuses what is not a container, without reading outside it
    {
        Container c;
        expect(!read_container(std::vector<uint8_t>{1, 2, 3}, c) && !c.error.empty(), "tiny file");
        std::vector<uint8_t> f(64, 0);
        memcpy(f.data(), "DXBC", 4);
        f[28] = 0xff, f[29] = 0xff, f[30] = 0xff, f[31] = 0x7f;  // absurd part count
        expect(!read_container(f, c) && !c.error.empty(), "part table outside");
    }
    // 6. lowering tests: SCC preservation/modelling across descriptor & pointer edits, overlapping wave-model
    //    compares (64-bit, 16-bit, op_sel+neg, SDWA, v_cmp_class, v_cmpx, wave32), and s_getpc_b64 refusal.
    {
        auto sop2 = [](uint32_t op, uint32_t dst, uint32_t s0, uint32_t s1) -> uint32_t {
            return (2u << 30) | (op << 23) | (dst << 16) | (s1 << 8) | s0;
        };
        auto sop1 = [](uint32_t op, uint32_t dst, uint32_t s0) -> uint32_t {
            return (0x17du << 23) | (dst << 16) | (op << 8) | s0;
        };
        auto sopc = [](uint32_t op, uint32_t s0, uint32_t s1) -> uint32_t {
            return (0x17eu << 23) | (op << 16) | (s1 << 8) | s0;
        };
        auto push_sload4 = [](std::vector<uint32_t>& w, uint32_t sdata, uint32_t sbase) {
            w.push_back((0x3du << 26) | (2u << 18) | (sdata << 6) | (sbase / 2u));
            w.push_back(125u << 25);  // soffset = null, offset = 0
        };
        auto push_vop3_cmp = [](std::vector<uint32_t>& w, uint32_t op, uint32_t sdst, uint32_t s0, uint32_t s1, uint32_t opsel = 0, uint32_t neg = 0) {
            w.push_back((0x35u << 26) | (op << 16) | (opsel << 11) | sdst);
            w.push_back((neg << 29) | (s1 << 9) | s0);
        };
        auto push_vopc_sdwa = [](std::vector<uint32_t>& w, uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t vsrc1, uint32_t src0_sel, uint32_t src1_sel = 6) {
            w.push_back((0x3eu << 25) | (op << 17) | (vsrc1 << 9) | 0xf9u);
            w.push_back((src1_sel << 24) | (1u << 23) | (src0_sel << 16) | (1u << 15) | (sdst << 8) | ssrc0);
        };
        constexpr uint32_t kEndpgm = 0xBF810000u;

        auto fixture = [](const std::vector<uint32_t>& words, bool wave32, bool output) {
            Program g;
            g.stage = HwStage::CS;
            g.wave32 = wave32;
            g.threads[0] = 64, g.threads[1] = 1, g.threads[2] = 1;
            // 10 user SGPRs: s[4:5] = descriptor table (SRV t0, 4-dword buffer), s[6:9] = 4 root constants; tid.xy in v0,v1
            g.pgm_rsrc2 = (10u << 1) | (1u << 7) | (1u << 11);
            g.root_layout.push_back({0, 0, 4, 0, 6, 0});
            g.root_layout.push_back({3, 0, 2, 0, 4, 1});
            g.used.push_back({static_cast<uint8_t>(output ? 3 : 0), 3, 0, 0, 4, 4, 4, 1});
            g.code = {reinterpret_cast<const uint8_t*>(words.data()), words.size() * sizeof(uint32_t)};
            return g;
        };
        auto run_lower = [&](const std::vector<uint32_t>& words, bool wave, bool wave32, std::string& hlsl, std::string& err) {
            Program g = fixture(words, wave32, false);
            ir::Function f;
            size_t ninst = 0;
            bool needs_wave = false;
            hlsl.clear(), err.clear();
            bool ok = lower_program(g, wave, f, ninst, err, needs_wave);
            if (ok) {
                Container c;
                hlsl = emit_hlsl(f, c, g);
                size_t pos0 = hlsl.find("// +0x0");
                if (pos0 != std::string::npos) hlsl = hlsl.substr(pos0);
            }
            return ok;
        };

        // Root views past their run (translator 132, T1 of xl-scratch\rootfar\SPEC-fable.md): a root SRV read with a dword
        // load whose descriptor is the root address with word 2 = -1 and word 3 = a raw-buffer control word is routed
        // (xl_rf<i>: in the room through the host view, past it through the directory); every other form keeps the direct
        // path with its reason (Binding::root_far); option 0 gives the text before 132 (no route, no reason). A compute
        // program with option 2 stands for the graphics stages (option 1 routes MS / VS / PS only: the Stage reason).
        {
            constexpr uint32_t kControls = 0x31016facu;   // DST_SEL xyzw, FORMAT 0x16, RESOURCE_LEVEL, OOB_SELECT 3
            struct Form {
                const char* name;
                uint8_t want, option;
                uint32_t records = 0xffffffffu, controls = kControls, stride = 0, resource_type = 0;
                bool idxen = false, edit_high = false, store = false, scalar = false;
            };
            const Form forms[] = {
                {"routed", RootFarRouted, 2},
                {"option 1 in a compute program", RootFarStage, 1},
                {"option 0", RootFarNone, 0},
                {"NUM_RECORDS not -1", RootFarNumRecords, 2, 0x1000u},
                {"ADD_TID set", RootFarControls, 2, 0xffffffffu, kControls | 1u << 23},
                {"OOB_SELECT not 3", RootFarControls, 2, 0xffffffffu, kControls & ~(3u << 28)},
                {"no FORMAT", RootFarControls, 2, 0xffffffffu, kControls & ~(0x7fu << 12)},
                {"address high edited", RootFarAddress, 2, 0xffffffffu, kControls, 0, 0, false, true},
                {"element index (idxen)", RootFarIndexed, 2, 0xffffffffu, kControls, 0, 0, true},
                {"structured", RootFarStructured, 2, 0xffffffffu, kControls, 16},
                {"written (root UAV)", RootFarWritten, 2, 0xffffffffu, kControls, 0, 3, false, false, true},
                {"scalar load before the address", RootFarAccess, 2, 0xffffffffu, kControls, 0, 0, false, false, false, true},
                {"root CBV", RootFarCbv, 2, 0xffffffffu, kControls, 0, 2, false, false, false, true},
            };
            auto program = [&](const Form& form, std::vector<uint32_t>& w) {
                w.clear();
                push_sload4(w, 0, 4);                            // the output UAV's descriptor: s[0:3] from the table s[4:5]
                w.push_back(sop1(3, 10, 255)), w.push_back(form.records);    // s_mov_b32 s10, NUM_RECORDS
                w.push_back(sop1(3, 11, 255)), w.push_back(form.controls);   // s_mov_b32 s11, word 3
                if (form.edit_high) w.push_back(sop2(0x10, 9, 9, 255)), w.push_back(0x00010000u);   // s_or_b32 s9, s9, 1 << 16
                w.push_back((0x1au << 25) | (2u << 17) | 130u);  // v_lshlrev_b32 v2, 2, v0: the byte offset
                if (form.scalar) {
                    // s_buffer_load_dword s12, s[8:11], -16 (a scalar dword load before the view's address: lower.cpp Access)
                    w.push_back((0x3du << 26) | (0x08u << 18) | (12u << 6) | (8u / 2u)), w.push_back(125u << 25 | 0x1ffff0u);
                    w.push_back(0xbf8cc07fu);
                    w.push_back(0x7e000200u | (1u << 17) | 12u);   // v_mov_b32 v1, s12
                } else if (form.store) {
                    // buffer_store_dword v0, v2, s[8:11], 0 offen
                    w.push_back(0xe0000000u | (0x1cu << 18) | (1u << 12)), w.push_back(0x80000000u | (2u << 16) | (0u << 8) | 2u);
                    w.push_back(0x7e000200u | (1u << 17) | 256u);  // v_mov_b32 v1, v0
                } else {
                    // buffer_load_dword v1, v2, s[8:11], 0 offen (idxen: v2 as the element index)
                    w.push_back(0xe0000000u | (0x0cu << 18) | (form.idxen ? 1u << 13 : 1u << 12));
                    w.push_back(0x80000000u | (2u << 16) | (1u << 8) | 2u);
                    w.push_back(0xbf8c0000u);                      // s_waitcnt 0
                }
                w.insert(w.end(), {0xe0702000u, 0x80000100u, kEndpgm});   // buffer_store_dword v1, v0 idxen (the output)
                Program g;
                g.stage = HwStage::CS;
                g.wave32 = true;
                g.threads[0] = 64, g.threads[1] = 1, g.threads[2] = 1;
                g.pgm_rsrc2 = (10u << 1) | (1u << 7);
                g.root_layout.push_back({1, 0, 2, 0, 8, 0});      // the root view: s[8:9] = its address
                g.root_layout.push_back({3, 0, 2, 0, 4, 1});      // the output table: s[4:5]
                g.used.push_back({static_cast<uint8_t>(form.resource_type), 1, 0, 0, form.stride, 4, 8, 0});
                g.used.push_back({3, 3, 0, 0, 4, 4, 4, 1});
                g.code = {reinterpret_cast<const uint8_t*>(w.data()), w.size() * sizeof(uint32_t)};
                return g;
            };
            std::string routed_text;
            for (const Form& form : forms) {
                std::vector<uint32_t> words;
                const Program g = program(form, words);
                Options o;
                o.root_far = form.option;
                const Translation t = translate_program({}, g, o);
                const Binding* view = nullptr;
                for (const Binding& b : t.refl.bindings)
                    if (b.root_type == 1) view = &b;
                const bool has_route = t.hlsl.find("xl_rf0(") != std::string::npos;
                expect(t.ok && view && view->root_far == form.want && has_route == (form.want == RootFarRouted),
                       "root far (132): the route or the direct path's reason", std::string(form.name) + ": " + t.error + " " +
                       (view ? root_far_name(view->root_far) : "no root view"));
                if (form.want == RootFarRouted && t.ok) {
                    routed_text = t.hlsl;
                    expect(t.hlsl.find("register(b0, space94)") != std::string::npos && t.hlsl.find("uint xl_root_far(uint64_t addr)") != std::string::npos &&
                           t.hlsl.find("xl_rf0_room - 4u") != std::string::npos && t.hlsl.find("xl_lookup(addr, false)") != std::string::npos &&
                           t.refl.global_window,
                           "root far (132): the routed form declares the room constants at b<param> space 94 and reads past them through the directory",
                           t.hlsl);
                }
                if (form.option == 0 && t.ok)
                    expect(t.hlsl.find("xl_rf") == std::string::npos && t.hlsl.find("xl_root_far") == std::string::npos &&
                           t.hlsl.find("space94") == std::string::npos && !t.refl.global_window,
                           "root far (132): option 0 gives the direct form with no trace of the route", t.hlsl);
            }
        }

        // README.md 11.24, chain1 audit M1 / M2: an admitted f16 tile program (tile_hybrid) takes the hybrid form with its
        // g-loop only while the text has the measured structure (one g-loop, tile_hybrid_sites order sites); any other
        // text keeps the paired form, byte-identical to the program without tile_hybrid (never the wave model).
        // The program: one wave64 group, a loop of 4 rounds that writes a lane's dword to LDS, s_barrier, reads the
        // neighbour's (lane ^ 1), s_barrier, adds; the sum is stored. The barriers in the loop make the hybrid form's
        // g-loop; a measured paired group (single_wave_loops) needs none.
        {
            std::vector<uint32_t> w;
            push_sload4(w, 0, 4);
            auto vop2 = [&](unsigned op, unsigned dst, unsigned src0, unsigned src1) { w.push_back((op << 25) | (dst << 17) | (src1 << 9) | src0); };
            auto ds = [&](unsigned op, unsigned addr, unsigned data, unsigned dst) {
                w.insert(w.end(), {0xd8000000u | (op << 18), addr | (data << 8) | (dst << 24)});
            };
            vop2(0x1a, 1, 130, 0);                 // v_lshlrev_b32 v1, 2, v0: lane * 4
            vop2(0x1d, 3, 132, 1);                 // v_xor_b32 v3, 4, v1: the neighbour's dword
            w.push_back(0x7e000200u | (2u << 17) | 256u);  // v_mov_b32 v2, v0
            w.push_back(sop1(3, 20, 128));         // s_mov_b32 s20, 0
            const size_t head = w.size();
            ds(0x0d, 1, 2, 0);                     // ds_write_b32 v1, v2
            w.push_back(0xbf8cc07fu);              // s_waitcnt lgkmcnt(0)
            w.push_back(0xbf8a0000u);              // s_barrier
            ds(0x36, 3, 0, 5);                     // ds_read_b32 v5, v3
            w.push_back(0xbf8cc07fu);
            w.push_back(0xbf8a0000u);
            vop2(0x25, 2, 261, 2);                 // v_add_nc_u32 v2, v5, v2
            w.push_back(sop2(0x00, 20, 20, 129));  // s_add_u32 s20, s20, 1
            w.push_back(sopc(0x0a, 20, 132));      // s_cmp_lt_u32 s20, 4
            w.push_back(0xbf850000u | uint16_t(head - w.size() - 1));  // s_cbranch_scc1 head
            w.insert(w.end(), {0xe0702000u, 0x80000200u, kEndpgm});      // buffer_store_dword v2, v0 idxen
            auto tile = [&](bool admitted, uint32_t sites, int model = -1) {
                Program p = fixture(w, false, true);
                p.lds_bytes = 256;
                p.single_wave_loops = true;
                p.tile_hybrid = admitted, p.tile_hybrid_sites = sites;
                Options o;
                o.force_model = model;
                return translate_program({}, p, o);
            };
            const Translation plain = tile(false, 0), forced = tile(true, 0, (int)Model::Hybrid);
            expect(plain.ok && plain.refl.model == Model::Paired && !plain.refl.gloops, "tile fixture: paired without tile_hybrid",
                   plain.error + " " + plain.refl.model_note);
            expect(forced.ok && forced.refl.model == Model::Hybrid && forced.refl.gloops == 1 && forced.refl.sites > 0,
                   "tile fixture: the hybrid text has one g-loop", forced.error + " " + forced.refl.model_note);
            const uint32_t n = forced.refl.sites;
            const Translation measured = tile(true, n);
            expect(measured.ok && measured.refl.model == Model::Hybrid && measured.refl.gloops == 1 && measured.refl.sites == n &&
                   measured.hlsl == forced.hlsl && measured.refl.model_note.find("admitted to the hybrid form") != std::string::npos,
                   "tile_hybrid with the measured site count: the hybrid form, named in the note", measured.refl.model_note);
            for (uint32_t off : {n + 1, n - 1}) {
                const Translation other = tile(true, off);
                const std::string named = "(1 g-loops, " + std::to_string(n) + " sites; measured 1 and " + std::to_string(off) + ")";
                expect(other.ok && other.refl.model == Model::Paired && !other.refl.gloops && other.hlsl == plain.hlsl &&
                       other.refl.model_note.find(named) != std::string::npos,
                       "tile_hybrid with another site count: the paired form, byte-identical, the note names both counts",
                       other.error + " " + other.refl.model_note);
            }
        }

        // Four wave32s in a 3D group. TG_SIZE follows the enabled X group ID in s10.
        // The native program writes the wave ID at each thread's unique flattened index.
        std::vector<uint32_t> tg_size;
        push_sload4(tg_size, 0, 4);
        const size_t wave_field = tg_size.size() + 1;
        tg_size.insert(tg_size.end(), {
            sop2(0x27, 12, 11, 255), (5u << 16) | 20u,  // s_bfe_u32 s12, s11, [20, 25)
            0x7e08020cu,                              // v_mov_b32 v4, s12
            0xd7460003u, (256u << 18) | (131u << 9) | 257u,  // v3 = v0 + (v1 << 3)
            0xd7460003u, (259u << 18) | (134u << 9) | 258u,  // v3 += v2 << 6
            0xd7460003u, (259u << 18) | (135u << 9) | 10u,   // v3 += group.x << 7
            0xe0702000u, 0x80000403u, kEndpgm
        });
        Program tg_program = fixture(tg_size, true, true);
        tg_program.threads[0] = tg_program.threads[1] = 8;
        tg_program.threads[2] = 2;
        tg_program.pgm_rsrc2 = (10u << 1) | (1u << 7) | (1u << 10) | (2u << 11);
        const auto automatically = translate_program({}, tg_program, {});
        expect(automatically.ok && automatically.refl.model == Model::Lane,
               "compute TG_SIZE wave number stays in the lane model", automatically.error);
        for (Model model : {Model::Lane, Model::Wave}) {
            Options options;
            options.force_model = (int)model;
            const auto translated = translate_program({}, tg_program, options);
            expect(translated.ok && translated.refl.model == model, "compute TG_SIZE wave number translates", translated.error);
            if (argc == 2 && translated.ok) {
                const char* name = model == Model::Lane ? "tg_size_lane.auto.hlsl" : "tg_size_wave.auto.hlsl";
                const auto path = std::filesystem::path(argv[1]) / name;
                FILE* output = nullptr;
                if (_wfopen_s(&output, path.c_str(), L"wb") == 0) {
                    const bool written = fwrite(translated.hlsl.data(), 1, translated.hlsl.size(), output) == translated.hlsl.size();
                    expect(fclose(output) == 0 && written, "write compute TG_SIZE GPU fixture");
                } else expect(false, "open compute TG_SIZE GPU fixture");
            }
        }
        Program missing_field = tg_program;
        missing_field.pgm_rsrc2 &= ~(1u << 10);
        const auto unknown = translate_program({}, missing_field, {});
        expect(!unknown.ok && unknown.error.find("s11 read as data") != std::string::npos,
               "compute TG_SIZE is unavailable when disabled in the packet", unknown.error);
        tg_size[wave_field] = (6u << 16) | 6u;
        const auto ordered_id = translate_program({}, tg_program, {});
        expect(!ordered_id.ok && ordered_id.error.find("outside the documented wave-number field") != std::string::npos,
               "compute TG_SIZE refuses the ordered-append term by name", ordered_id.error);

        // Translator 66: a typed Texture2D store whose value merges two paths (the HDR producer e7c9a221c8ed1615 at
        // root 1 entry 18: a float product on one path, v_mov_b32 0 on the other, then copies into the store's
        // registers). The type is the evidence of every path into the store (constants and copies neutral): float4.
        // An integer result on one path: uint4; float on one and integer on the other: no proof, so a TG_SIZE program
        // is refused by name. XS_STORE_TYPE_LOCAL=1 (the rule before: the store's own block only) must refuse the
        // float case: the control.
        auto merged_store = [&](uint32_t path_op, bool pair_copy = false, bool tg_read = true) {
            std::vector<uint32_t> w;
            w.push_back(0xf40c0402u), w.push_back(0xfa000000u);    // s_load_dwordx8 s[16:23], s[4:5], 0
            w.push_back(sop2(0x27, 12, tg_read ? 11 : 10, 255)), w.push_back((5u << 16) | 20u);
            w.push_back(0x7e10020cu);                              // v_mov_b32 v8, s12
            w.push_back(0x7e040d00u);                              // v_cvt_f32_u32 v2, v0
            w.push_back(sopc(0x0a, 10, 130));                      // s_cmp_lt_u32 s10, 2
            w.push_back(0xBF850004u);                              // s_cbranch_scc1 +4 (to the zero path)
            w.push_back(0x100604ffu), w.push_back(0x3c800000u);    // v_mul_f32 v3, 1/64, v2
            w.push_back(path_op);                                  // v4 = f(v3)
            w.push_back(0xBF820001u);                              // s_branch +1 (to the join)
            w.push_back(0x7e080280u);                              // v_mov_b32 v4, 0
            w.push_back(0x7e0a0304u), w.push_back(0x7e0c0304u), w.push_back(0x7e0e0304u);  // v5, v6, v7 = v4
            if (pair_copy) { // v_lshrrev_b64 v[4:5], 0, v[4:5]: both channel bit patterns survive.
                w.push_back((0x35u << 26) | (0x300u << 16) | 4u);
                w.push_back(((256u + 4u) << 9) | 128u);
            }
            w.push_back(0xf0201f08u), w.push_back(0x00040400u);    // image_store v[4:7], v[0:1], s[16:23] dmask:0xf dim:2D
            w.push_back(kEndpgm);
            Program g = fixture(w, true, false);
            g.used.clear();
            g.used.push_back({3, 3, 0, 0, 0, 8, 4, 1});           // u0: a texture in the table at s[4:5]
            g.pgm_rsrc2 = (10u << 1) | (1u << 7) | (1u << 10) | (1u << 11);
            return translate_program({}, g, {});
        };
        const uint32_t mul_f32 = 0x10080703u, cvt_u32_f32 = 0x7e080f03u;
        // translator 104: a store with evidence gets channel-class twins (both declarations, the bound view decides)
        const auto twinned = merged_store(mul_f32);
        expect(twinned.ok && twinned.hlsl.find("RWTexture2D<float4>") != std::string::npos &&
               twinned.hlsl.find("_i : register(u") != std::string::npos &&
               twinned.hlsl.find("= asfloat(xl_tw); else") != std::string::npos,
               "translator 104: a typed store with float evidence is declared both ways, raw words in both arms", twinned.error);
        // the evidence analysis itself (what decides where no twin is given): views with evidence keep one declaration
        _putenv_s("XS_TWINS_EVIDENCE_FIXED", "1");
        const auto merged_float = merged_store(mul_f32);
        expect(merged_float.ok && merged_float.hlsl.find("RWTexture2D<float4>") != std::string::npos &&
               merged_float.hlsl.find("RWTexture2D<uint4>") == std::string::npos,
               "translator 66: a store merging a float path and a zero path is a float4 store", merged_float.error);
        const auto copied_float = merged_store(mul_f32, true);
        expect(copied_float.ok && copied_float.hlsl.find("RWTexture2D<float4>") != std::string::npos,
               "TG_SIZE: a zero shift copies the floating-point store value", copied_float.error);
        const auto ordinary = merged_store(mul_f32, false, false);
        expect(ordinary.ok && ordinary.hlsl.find("RWTexture2D<uint4>") != std::string::npos,
               "an existing compute store keeps its integer channel check", ordinary.error);
        const auto merged_int = merged_store(cvt_u32_f32);
        expect(merged_int.ok && merged_int.hlsl.find("RWTexture2D<uint4>") != std::string::npos,
               "translator 66: a store merging an integer path and a zero path is a uint4 store", merged_int.error);
        _putenv_s("XS_STORE_TYPE_LOCAL", "1");
        const auto merged_old = merged_store(mul_f32);
        _putenv_s("XS_STORE_TYPE_LOCAL", "");
        expect(!merged_old.ok && merged_old.error.find("unproved typed Texture2D store") != std::string::npos,
               "translator 66 control: the store's own block alone proves nothing (refused by name)", merged_old.error);
        _putenv_s("XS_TWINS_EVIDENCE_FIXED", "");

        std::vector<uint32_t> high_mask;
        push_sload4(high_mask, 0, 4);
        high_mask.insert(high_mask.end(), {
            sop1(11, reg::vcc_hi, reg::zero + 5), // reverse five's bits into the independent wave32 SGPR
            0xd5010002u, (reg::vcc_hi << 18) | ((reg::zero + 29) << 9) | (reg::zero + 11),
            0xe0702000u, 0x80000200u, kEndpgm, // store selected v2 at the local ID
        });
        Options lane_mask;
        lane_mask.force_model = int(Model::Lane);
        auto high = translate_program({}, fixture(high_mask, true, true), lane_mask);
        expect(high.ok && high.refl.model == Model::Lane, "known wave32 VCC high number supplies lane bits", high.error);

        // (translator 161, README.md 5.1b) lane model, constant EXEC: lane 0 alone computes v2, v_readfirstlane takes
        // it once EXEC is -1; a branch on the known EXEC 1 is the wave's. The GPU proof is lane0_proof64_lane (bench).
        {
            auto lane0_code = [&](bool per_lane_source) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                w.push_back(sop1(3, 13, reg::zero));
                w.push_back(sop1(4, reg::exec_lo, reg::zero + 1));                     // EXEC = 1
                if (per_lane_source) w.push_back(0x7e000200u | (2u << 17) | 256u);    // v_mov_b32 v2, v0 (lane 0)
                else w.insert(w.end(), {0x7e000200u | (2u << 17) | 255u, 0x1234u});  // v_mov_b32 v2, 0x1234 (lane 0)
                w.push_back((0x16u << 25) | (2u << 17) | (2u << 9) | (reg::zero + 4));  // v_lshrrev_b32 v2, 4, v2
                w.push_back(sop1(4, 8, reg::exec_lo));                                 // s[8:9] = EXEC
                w.push_back(sop1(4, reg::exec_lo, reg::neg_first));                     // EXEC = -1
                w.push_back(0x7e000000u | (12u << 17) | (2u << 9) | 258u);             // v_readfirstlane_b32 s12, v2
                w.push_back(sop1(4, reg::exec_lo, 8));                                 // EXEC = s[8:9]
                w.push_back(0xbf880001u);                                              // s_cbranch_execz +1
                w.push_back(0x7e000000u | (13u << 17) | (2u << 9) | 258u);             // v_readfirstlane_b32 s13, v2
                w.push_back(sop1(4, reg::exec_lo, reg::neg_first));
                w.push_back(0x7e000200u | (2u << 17) | 12u);                           // v2 = s12
                w.push_back((0x25u << 25) | (2u << 17) | (2u << 9) | 13u);             // v2 += s13
                w.insert(w.end(), {0xe0702000u, 0x80000200u, kEndpgm});
                return w;
            };
            Options lane;
            lane.force_model = int(Model::Lane);
            auto ok = translate_program({}, fixture(lane0_code(false), false, true), lane);
            expect(ok.ok && ok.refl.model == Model::Lane, "5.1b: lane 0's value of a constant-EXEC write is translated", ok.error);
            expect(ok.hlsl.find("s12 = v1026;") != std::string::npos && ok.hlsl.find("s13 = v1026;") != std::string::npos,
                   "5.1b: v_readfirstlane after a constant EXEC reads lane 0's copy", "");
            expect(ok.hlsl.find("if (!exec) { next") == std::string::npos, "5.1b: the branch on the known EXEC 1 is static", "");
            auto bad = translate_program({}, fixture(lane0_code(true), false, true), lane);
            expect(!bad.ok && bad.error.find("constant lane mask wrote in some lanes only") != std::string::npos,
                   "5.1b: lane 0's value of a per-lane register is refused in the lane model", bad.error);
        }

        auto mov_v = [](uint32_t d, uint32_t s) { return 0x7e000200u | (d << 17) | s; };
        // A separately assembled W64 min-index scheduler over immutable lists.
        // Each lane has a different list length and ordering, with sentinels
        // and a value threshold. The native loop picks the global minimum;
        // the proof may choose the lane's own current index only after all
        // other observers of that minimum have been excluded.
        {
            auto make_min_loop = [&](unsigned mutation) {
                constexpr unsigned save=20,chosen=22,desc=24,data=28,outer=18;
                constexpr unsigned base=4,cursor=5,index=6,count=7,result=9,acc=10,other=11;
                std::vector<uint32_t> w;
                auto vop2=[&](unsigned op,unsigned d,unsigned a,unsigned b){w.push_back((op<<25)|(d<<17)|(b<<9)|a);};
                auto cmpv=[&](unsigned op,unsigned a,unsigned b){w.push_back((0x3eu<<25)|(op<<17)|(b<<9)|a);};
                auto branch=[&](unsigned op){size_t k=w.size();w.push_back(0xbf800000u|(op<<16));return k;};
                auto fix=[&](size_t k,size_t dst){w[k]|=uint16_t(int(dst)-int(k)-1);};
                push_sload4(w,12,4);w.push_back(0xbf8cc07fu);
                vop2(0x1a,base,130,0); // lane * 4
                vop2(0x25,base,255,base);w.push_back(256); // list starts at dword 256
                vop2(0x1b,count,131,0);vop2(0x25,count,129,count);
                w.push_back(mov_v(cursor,128));w.push_back(mov_v(result,128));
                w.push_back(sop1(4,outer,reg::exec_lo));
                cmpv(0xd4,128+61,0);const size_t entry_empty=branch(8);
                const size_t head=w.size();
                w.insert(w.end(),{0xd7470000u|index,(130u<<18)|((256+base)<<9)|(256+cursor),
                    0xe0301000u,0x80000000u|((12u/4)<<16)|(index<<8)|index,
                    sop1(0x25,save,193),mutation==7?0xbf8c3f71u:0xbf8c3f70u,
                    0xd5010000u|acc,(save<<18)|((256+index)<<9)|(mutation==2?192u:193u)});
                for(unsigned ctrl:{0xb1u,0x4eu,0x141u,0x140u}) {
                    w.push_back((0x13u<<25)|(acc<<17)|(acc<<9)|250u);
                    w.push_back(0xff040000u|((mutation==1&&ctrl==0xb1?0xe4u:ctrl)<<8)|acc);
                }
                w.insert(w.end(),{0xd7780000u|other,0x02010000u|(256+acc)});
                vop2(0x13,acc,256+acc,other);
                w.insert(w.end(),{0xd7600000u|chosen,(256+acc)|(128u<<9)});
                vop2(0x13,acc,chosen,acc);
                w.push_back(sop1(4,reg::exec_lo,save));
                w.insert(w.end(),{0xd7600000u|chosen,(256+acc)|(191u<<9),sopc(0,chosen,193)});
                const size_t sentinel=branch(5);
                w.push_back(sop1(4,save,reg::exec_lo));cmpv(0x92,chosen,index);
                const size_t empty=branch(8);
                push_sload4(w,desc,4);
                w.push_back(sop2(0x26,chosen,chosen,176)); // s_mul_i32, record stride 48
                w.push_back(0xbf8cc07fu);
                w.insert(w.end(),{0xf42c0000u|(data<<6)|(desc/2),(chosen<<25),0xbf8cc07fu});
                vop2(0x10,result,data,result); // max of record's first f32 and this lane's result
                vop2(0x08,result,242,result);
                cmpv(4,128,result);
                w.push_back(sop1(4,desc,reg::exec_lo));
                vop2(1,result,256+result,result); // cndmask of identical values, using this iteration's VCC
                if(mutation==3)vop2(0x08,cursor,242,cursor); // alters the loop's cursor before native consumption
                cmpv(0x13,242,result);
                w.push_back(sop2(0x15,desc,desc,reg::exec_lo));w.push_back(sop2(0x15,save,save,reg::exec_lo));
                const size_t finished=branch(4);
                w.push_back(sop1(4,reg::exec_lo,desc));vop2(0x25,cursor,129,cursor);
                const size_t advance=w.size();
                w.push_back(sop1(4,reg::exec_lo,save));cmpv(0xd6,mutation==4?base+256:cursor+256,count);
                w.push_back(sop1(0x3a,save,save));const size_t back=branch(5);
                const size_t exit=w.size();w.push_back(mutation==9?0xbf800000u:sop1(4,reg::exec_lo,outer));
                if(mutation==5)w.push_back(mov_v(result,chosen)); // observes abandoned scalar index
                if(mutation==6)vop2(1,result,128,result); // observes VCC left by the native wave
                if(mutation==8)w.push_back(mov_v(result,256+acc)); // observes the actual wave minimum
                w.push_back(kEndpgm);
                fix(entry_empty,exit);fix(sentinel,exit);fix(empty,advance);fix(finished,exit);fix(back,head);
                return w;
            };
            auto prove=[&](unsigned mutation,ir::Function& f,std::string& why) {
                auto words=make_min_loop(mutation);
                Program g=fixture(words,false,false);g.float_mode=0xc0;
                return lower_min_waterfall_fixture(g,f,why);
            };
            // Independent host schedule oracle: exercise different active masks,
            // lengths, repeated/minimal/maximum indices, sentinels and thresholds.
            // Values are in eighths, so the tested finite float maxima are exact.
            bool schedule_exact=true;uint32_t rng=0x91cd8a3u;
            auto random=[&](){rng=rng*1664525u+1013904223u;return rng;};
            for(unsigned trial=0;trial<256;++trial) {
                unsigned items[64][4], counts[64], cursors[64]={}, native[64]={}, reference[64]={};
                bool active[64];
                for(unsigned lane=0;lane<64;++lane){
                    active[lane]=(random()>>30)!=0;counts[lane]=1+(random()>>30);
                    for(unsigned i=0;i<4;++i){const uint32_t r=random();items[lane][i]=(r%11==0)?~0u:(r>>25)&7;}
                    if(active[lane])for(unsigned i=0;i<counts[lane];++i){const unsigned r=items[lane][i];if(r==~0u)break;
                        reference[lane]=std::max(reference[lane],r+1);if(reference[lane]>=8)break;}
                }
                for(unsigned step=0;step<256;++step) {
                    unsigned min=~0u;for(unsigned lane=0;lane<64;++lane)if(active[lane])min=std::min(min,items[lane][cursors[lane]]);
                    if(min==~0u)break;
                    for(unsigned lane=0;lane<64;++lane)if(active[lane]&&items[lane][cursors[lane]]==min){
                        native[lane]=std::max(native[lane],min+1);
                        if(native[lane]>=8||++cursors[lane]>=counts[lane])active[lane]=false;
                    }
                }
                for(unsigned lane=0;lane<64;++lane)schedule_exact&=native[lane]==reference[lane];
            }
            expect(schedule_exact,"whole-wave scheduler and individual lane order (16,384 independent lists)");
            ir::Function proof;std::string why;
            const bool ok=prove(0,proof,why);
            expect(ok,"complete W64 minimum-index schedule proof",why);
            for(unsigned m=1;m<=9;++m){ir::Function negative;std::string reason;
                expect(!prove(m,negative,reason),("minimum-index unsafe native mutation "+std::to_string(m)).c_str(),reason);}
            if(ok&&argc==2) {
                // Expose the result through a separate output. This store is
                // intentionally not in the native input whose reads must be immutable.
                ir::Resource out;out.cls=1;out.root_type=3;out.root_param=0;out.table_index=0;out.kind=11;out.stride=4;out.written=true;
                const int res=int(proof.resources.size());proof.resources.push_back(out);
                for(auto& b:proof.blocks)if(b.term==ir::TermK::End){ir::Stmt st;st.op=ir::Opc::BufStore;st.res=res;
                    st.a=ir::Val::v(0);st.b=ir::Val::imm(0);st.c=ir::Val::v(9);b.stmts.push_back(st);}
                auto words=make_min_loop(0);Program g=fixture(words,false,false);g.float_mode=0xc0;
                const auto source=emit_hlsl(proof,{},g);
                std::ofstream file(std::filesystem::path(argv[1])/"min_waterfall.auto.hlsl",std::ios::binary);
                file<<source;expect(bool(file),"write minimum-index GPU fixture");
            }
        }
        std::vector<uint32_t> vcc_pair;
        push_sload4(vcc_pair, 0, 4);
        vcc_pair.insert(vcc_pair.end(), {
            sop1(3, 20, 255), 0x11223344u, sop1(3, 21, 255), 0x55667788u,
            sop1(3, 23, reg::zero + 7),                  // old high dword, distinct from VCC_HI
            sop1(4, reg::vcc_lo, 20), sop1(4, 22, reg::vcc_lo),
            sop2(1, 12, 23, 20), mov_v(9, 12),          // use the copied high dword as a number
            0xe0702000u, 0x80000900u, kEndpgm,
        });
        auto round_trip = translate_program({}, fixture(vcc_pair, true, true), lane_mask);
        expect(round_trip.ok && round_trip.hlsl.find("s23 = t") != std::string::npos,
               "wave32 numeric VCC pair overwrites the destination high dword", round_trip.error);

        std::vector<uint32_t> predicate_pair;
        push_sload4(predicate_pair, 0, 4);
        predicate_pair.push_back(0x360200b0u);              // v1 = v0 & 48
        push_vop3_cmp(predicate_pair, 0x82, 37, 128, 257);  // stale predicate: v1 == 0
        push_vop3_cmp(predicate_pair, 0x82, 48, 128, 256);  // low predicate: lane == 0
        push_vop3_cmp(predicate_pair, 0x85, 49, 128, 257);  // high predicate: v1 != 0
        auto select_v = [](uint32_t d, uint32_t a, uint32_t b, uint32_t mask) {
            return std::array{0xd5010000u | d, (mask << 18) | (b << 9) | a};
        };
        const auto high_select = select_v(2, 139, 157, 37);
        const auto low_select = select_v(9, 258, 175, 36);
        predicate_pair.insert(predicate_pair.end(), {
            sop1(4, 36, 48), sop1(4, 37, 36), sop1(4, 36, 37), // copy and overlap in both directions
            high_select[0], high_select[1], low_select[0], low_select[1],
            sop1(3, 60, reg::exec_lo),                        // save the launch mask
            sop2(0x0e, reg::exec_lo, 36, reg::exec_lo),        // execute the low selection's lanes
            sop2(0x12, reg::exec_lo, 37, reg::exec_lo),        // toggle EXEC with the copied high predicate
            0x4a121281u,                                     // v9 += 1
            sop1(3, reg::exec_lo, 60),
            0xe0702000u, 0x80000900u, kEndpgm,
        });
        const auto predicates = translate_program({}, fixture(predicate_pair, true, true), lane_mask);
        expect(predicates.ok && predicates.refl.model == Model::Lane,
               "wave32 pair transports two independent predicates through overlapping moves", predicates.error);
        auto numeric_predicate = predicate_pair;
        numeric_predicate.insert(numeric_predicate.end() - 3, mov_v(9, 37));
        const auto invalid_read = translate_program({}, fixture(numeric_predicate, true, true), lane_mask);
        expect(!invalid_read.ok && invalid_read.error.find("s37 holds a lane mask") != std::string::npos,
               "a transported predicate still needs a proof for numeric use", invalid_read.error);

        auto guarded_pair = [&](bool uniform, bool high, bool through_vcc, bool restore_exec) {
            std::vector<uint32_t> words;
            push_sload4(words, 0, 4);
            const unsigned word = 36 + unsigned(high), other = 37 - unsigned(high);
            if (uniform && high) push_vop3_cmp(words, 0x82, other, reg::zero, 256);
            else words.push_back(sop1(3, other, reg::zero + 7));
            if (uniform) words.push_back(sop1(3, word, reg::zero + 5));
            push_vop3_cmp(words, 0xc4, 24, 144, 256);        // s24 = 16 > v0
            words.push_back(sop1(0x3c, 60, 24));            // save EXEC and narrow it to s24
            const size_t skip = words.size();
            words.push_back(0);
            if (uniform) {
                words.push_back(sopc(6, 6, reg::zero));
                words.push_back(sop2(0x0a, word, reg::neg_first, reg::zero));
            } else {
                push_vop3_cmp(words, 0x85, word, reg::zero, 256);
            }
            // Route the empty-EXEC edge through its own block so the final join
            // must carry the saved value's validity instead of treating it as a skip move.
            words.push_back(0xbf820001u);                    // s_branch join
            words[skip] = 0xbf880000u | uint32_t(words.size() - skip - 1);
            words.push_back(0xbf820000u);                    // empty EXEC: s_branch join
            const unsigned dst = through_vcc ? reg::vcc_lo : 50;
            words.push_back(sop1(4, dst, 36));
            if (through_vcc && !high) words.push_back(sop1(4, 50, reg::vcc_lo));
            if (!through_vcc) words.push_back(sop1(4, 50, 50));
            if (restore_exec) words.push_back(sop1(3, reg::exec_lo, 60));
            const auto select = select_v(9, 139, 157, through_vcc && high ? reg::vcc_hi : 50 + unsigned(high));
            words.insert(words.end(), {select[0], select[1], 0xe0702000u, 0x80000900u, kEndpgm});
            return translate_program({}, fixture(words, true, true), lane_mask);
        };
        const auto partial_vcc_lo = guarded_pair(true, false, true, true);
        expect(!partial_vcc_lo.ok && partial_vcc_lo.error.find("uniform mask (moved into VCC)") != std::string::npos,
               "wave32 refuses a VCC round trip of a partial uniform mask", partial_vcc_lo.error);
        const auto partial_vcc_hi = guarded_pair(true, true, true, true);
        expect(!partial_vcc_hi.ok && partial_vcc_hi.error.find("uniform mask (moved into VCC)") != std::string::npos,
               "wave32 refuses a partial uniform mask moved into VCC_HI", partial_vcc_hi.error);
        const auto partial_sgpr = guarded_pair(false, true, false, false);
        expect(partial_sgpr.ok && partial_sgpr.refl.model == Model::Lane,
               "wave32 pair copies preserve a partial predicate within its EXEC window", partial_sgpr.error);
        const auto outside_window = guarded_pair(false, true, false, true);
        expect(!outside_window.ok && outside_window.error.find("s51 in v_cndmask_b32") != std::string::npos,
               "wave32 pair copies refuse a partial predicate outside its EXEC window", outside_window.error);

        // These scalar instructions project only a lane bit in the lane model.
        // Every b64 form overwrites s23. Its b32 counterpart leaves s23 live.
        const uint32_t mask_write[][2] = {
            {sop1(0x04, 22, reg::exec_lo), sop1(0x03, 22, reg::exec_lo)},
            {sop2(0x0f, 22, reg::exec_lo, reg::exec_lo), sop2(0x0e, 22, reg::exec_lo, reg::exec_lo)},
            {sop1(0x08, 22, reg::exec_lo), sop1(0x07, 22, reg::exec_lo)},
            {sop2(0x0b, 22, reg::exec_lo, reg::zero), sop2(0x0a, 22, reg::exec_lo, reg::zero)},
            {sop1(0x24, 22, reg::exec_lo), sop1(0x3c, 22, reg::exec_lo)},
            {sop1(0x3a, 22, reg::exec_lo), sop1(0x47, 22, reg::exec_lo)},
        };
        for (const auto& op : mask_write) {
            std::vector<uint32_t> words = {sop1(3, 23, reg::zero + 7), sopc(6, reg::zero, reg::zero),
                                           op[0], mov_v(9, 23), kEndpgm};
            std::string hlsl, error;
            const std::string instruction = to_string(decode(std::span<const uint32_t>(op, 2), 0, true), true);
            expect(!run_lower(words, false, true, hlsl, error) && error.find("s23 read as data") != std::string::npos,
                   ("wave32 mask pair invalidates its high dword: " + instruction).c_str(), error);
            words[2] = op[1];
            expect(run_lower(words, false, true, hlsl, error), ("wave32 b32 mask write preserves s23: " + instruction).c_str(), error);
        }
        for (const auto* op : {mask_write[4], mask_write[5]}) {
            const std::vector<uint32_t> words = {sop1(3, 23, reg::zero + 7), op[0], mov_v(9, 23), kEndpgm};
            std::string hlsl, error;
            expect(!run_lower(words, true, true, hlsl, error) && error.find("s23 read as data") != std::string::npos,
                   "wave32 software EXEC operations also invalidate the unwritten high dword", error);
        }
        std::vector<uint32_t> vcc_high_write = {sop1(3, reg::vcc_hi, reg::zero + 7),
                                                sop1(4, reg::vcc_lo, reg::exec_lo), mov_v(9, reg::vcc_hi), kEndpgm};
        std::string mask_hlsl, mask_error;
        expect(!run_lower(vcc_high_write, false, true, mask_hlsl, mask_error) && mask_error.find("vcc_hi read as a number") != std::string::npos,
               "wave32 mask pair write to VCC invalidates VCC_HI", mask_error);
        vcc_high_write[1] = sop1(3, reg::vcc_lo, reg::exec_lo);
        expect(run_lower(vcc_high_write, false, true, mask_hlsl, mask_error), "wave32 mask write to VCC_LO preserves VCC_HI", mask_error);

        // Keep 64 rows live, with a different value in each lane and group. Fold
        // them only after the last row is written so an aliased row is observable.
        std::vector<uint32_t> bank;
        push_sload4(bank, 0, 4);
        bank.insert(bank.end(), {0xd7460001u, (256u << 18) | (134u << 9) | 10u}); // group X * 64 + lane
        for (unsigned i = 0; i < 64; ++i)
            bank.push_back(0x4a000000u | ((2u + i) << 17) | (1u << 9) | (reg::zero + i));
        for (unsigned i = 1; i < 64; ++i)
            bank.push_back(0x4a000000u | (2u << 17) | (2u << 9) | (256u + 2 + i));
        bank.insert(bank.end(), {0x34000082u | (66u << 17), // v66 = lane * 4
                                 0xd8340000u, (2u << 8) | 66u,
                                 0xd8d80000u, (2u << 24) | 66u});
        bank.insert(bank.end(), {0xe0702000u, 0x80000201u, kEndpgm});
        Options bank_options;
        bank_options.force_model = int(Model::Wave);
        auto bank_program = fixture(bank, false, true);
        bank_program.lds_bytes = 256;
        auto shared_bank = translate_program({}, bank_program, bank_options);
        expect(shared_bank.ok && shared_bank.hlsl.find("groupshared uint v65[64]") != std::string::npos,
               "single software wave fits its register rows in group memory", shared_bank.error);
        bank_program.threads[0] = 128;
        auto two_waves = translate_program({}, bank_program, bank_options);
        expect(two_waves.ok && two_waves.hlsl.find("groupshared uint v65") == std::string::npos,
               "two software waves keep independent register rows", two_waves.error);
        bank_program.threads[0] = 64;
        bank_program.lds_bytes = 32768;
        auto full_group = translate_program({}, bank_program, bank_options);
        expect(full_group.ok && full_group.hlsl.find("groupshared uint v65") == std::string::npos,
               "native LDS takes precedence over register row placement", full_group.error);

        // A 4 x 1 x 8 group stages a four-texel row through individual LDS words
        // and replicates each value into a volume. The table supplies both formats.
        std::vector<uint32_t> volume = {
            0xf40c0202, 0xfa000000, 0xf40c0402, 0xfa000020, // load two 8-word descriptors
            0xf0001108, 0x00020600,                        // v6 = Texture2D[v0,v1]
            0xd7460009, (256u << 18) | (130u << 9) | 258u, // v9 = (z << 2) + x
            (0x1au << 25) | (9u << 17) | (9u << 9) | 130u,
            0xbf8c0000, 0xd8340000, 0x00000609,            // store v6 in LDS at v9
            0xd8d80000, 0x14000009,                        // read the same word into v20
        };
        for (unsigned dst = 21; dst <= 23; ++dst)
            volume.push_back(0x7e000200u | (dst << 17) | (256 + 20));
        volume.insert(volume.end(), {0xf0201f10, 0x00041400, kEndpgm});
        Program volume_program = fixture(volume, true, false);
        volume_program.root_layout = {{3, 0, 2, 0, 4, 1}};
        volume_program.offline = true;
        volume_program.pgm_rsrc2 = (10u << 1) | (1u << 7) | (2u << 11);
        volume_program.threads[0] = 4;
        volume_program.threads[2] = 8;
        volume_program.lds_bytes = 128;
        volume_program.used = {{0, 3, 0, 0, 0, 8, 4, 1}, {3, 3, 8, 1, 0, 8, 4, 1}};
        Options volume_options;
        volume_options.force_model = int(Model::Wave);
        auto vt = translate_program({}, volume_program, volume_options);
        expect(vt.ok && vt.refl.bindings.size() == 2 &&
               vt.refl.bindings[0].checked_float_view && vt.refl.bindings[1].checked_float_view,
               "LDS input and replicated volume store require both channel proofs", vt.error);
        volume[volume.size() - 4] = 0x7e000200u | (23u << 17) | reg::zero;
        auto separate = translate_program({}, volume_program, volume_options);
        expect(separate.ok && separate.refl.bindings.size() == 2 &&
               !separate.refl.bindings[0].checked_float_view && !separate.refl.bindings[1].checked_float_view &&
               separate.refl.bindings[0].channel_class == 1 && separate.refl.bindings[1].channel_class == 2,
               "independent volume channels select input and output declarations separately", separate.error);
        const auto retry = translate_program({}, volume_program, volume_options, true);
        expect(retry.ok && retry.refl.bindings.size() == 2 && !retry.refl.bindings[1].channel_class &&
               !retry.refl.bindings[1].volume_format && !retry.refl.bindings[1].float_typed,
               "an automatic compiler retry retains the checked uint volume in the software-wave model", retry.error);
        {
            // Translator 111 (black107): a Texture3D store WITH evidence is a volume twin (107) that reflects its
            // evidence class (Binding::volume_evidence), so that the device serves it on a view of that class without
            // the exact packing proof, as 106 served its single declaration (xstest --volume-packing, evidence cases).
            // Here the stored word comes from v_cvt_f32_u32 in the store's block (float evidence) instead of the LDS
            // read. Under 107 the evidence was lost and the RGBA16F grading LUT bakes were refused (every frame black).
            std::vector<uint32_t> evidence(volume.begin(), volume.end());
            const auto read = std::find(evidence.begin(), evidence.end(), 0xd8d80000u);
            expect(read != evidence.end() && read + 1 != evidence.end(), "volume fixture has its LDS read");
            if (read != evidence.end() && read + 1 != evidence.end()) {
                *read = 0x7e000000u | (20u << 17) | (6u << 9) | (256u + 6u);   // v_cvt_f32_u32 v20, v6
                *(read + 1) = 0xbf800000u;                                      // s_nop 0
                Program evidence_program = volume_program;
                evidence_program.code = {reinterpret_cast<const uint8_t*>(evidence.data()), evidence.size() * sizeof(uint32_t)};
                const auto ev = translate_program({}, evidence_program, volume_options);
                const bool reflected = ev.ok && ev.refl.bindings.size() == 2 && ev.refl.bindings[1].channel_class &&
                                       ev.refl.bindings[1].volume_format && ev.refl.bindings[1].volume_evidence == 2;
                expect(reflected, "a Texture3D store with float evidence is a volume twin that reflects float evidence",
                       ev.error);
                // the store without evidence (the `separate` program above) takes the selector with no evidence
                expect(separate.ok && separate.refl.bindings[1].volume_format != 0 &&
                       separate.refl.bindings[1].volume_evidence == 0,
                       "a Texture3D store without evidence takes the volume selector without evidence", separate.error);
                // translator 114 (vol32): one volume twin, room left: its 8-bit UNORM selector sits right below its format
                // bit (first_volume_unorm8_bit(1) = 30, format bit 31), and the emitted store selects xl_unorm_8888 by it
                expect(separate.ok && separate.refl.bindings[1].volume_format == 32 &&
                       separate.refl.bindings[1].volume_unorm8 == 31 &&
                       separate.hlsl.find("else if ((xl_channel_class & 1073741824u) != 0u) value = xl_unorm_8888(value);") !=
                           std::string::npos &&
                       separate.hlsl.find("float4 xl_unorm_8888(float4 value)") != std::string::npos,
                       "a volume twin gets its 8-bit UNORM selector below its format bit (translator 114)", separate.error);
            }
        }
        for (const auto* result : {&vt, &separate}) if (argc == 2 && result->ok) {
            const auto path = std::filesystem::path(argv[1]) /
                              (result == &vt ? "lds_volume.auto.hlsl" : "volume_class.auto.hlsl");
            FILE* output = nullptr;
            if (_wfopen_s(&output, path.c_str(), L"wb") == 0) {
                const bool written = fwrite(result->hlsl.data(), 1, result->hlsl.size(), output) == result->hlsl.size();
                expect(fclose(output) == 0 && written, "write LDS volume GPU fixture");
            } else expect(false, "open LDS volume GPU fixture");
        }

        // (translator 109, AUDIT-fable S1/S4/S5/S6 of gbcull) The level proof of a gather at a level must REFUSE what it
        // cannot prove: the emitter truncates the level ((uint)xl_gl), so a proof that accepted a fractional or NaN-able
        // level would make a silently wrong level that every GPU fixture still passes. One wave64 offline compute program:
        // the image descriptor from the table at s[4:5], the sampler's words built by the code (border/clamp, MaxLOD 12,
        // point mip filter), u = v = float(tid.x), the level in v4 (offsets in v1), then image_gather4_l(_o).
        {
            constexpr uint32_t kOneHalf = 0x3fc00000u;
            auto mov_lit = [](uint32_t v, uint32_t bits) { return std::vector<uint32_t>{0x7e0002ffu | (v << 17), bits}; };
            const uint32_t cvt_i32_v4 = 0x7e080b00u;                      // v_cvt_f32_i32 v4, v0
            const uint32_t save_exec = sop1(4, 30, 126), restore_exec = sop1(4, 126, 30);  // s_mov_b64 s[30:31] <-> exec
            const uint32_t cmpx_lanes = 0x7daa0080u;                      // v_cmpx_ne_u32 exec, 0, v0
            std::vector<std::unique_ptr<std::vector<uint32_t>>> code_kept;  // (a Program's code is a view of these words)
            auto program = [&](const std::vector<uint32_t>& level_code, bool offset = false, uint32_t word1 = 12u << 20) {
                code_kept.push_back(std::make_unique<std::vector<uint32_t>>());
                std::vector<uint32_t>& w = *code_kept.back();
                w = {0xf40c0402u, 0xfa000000u};                            // s_load_dwordx8 s[16:23], s[4:5], 0
                for (uint32_t v : {sop1(3, 24, 255), 0x12u, sop1(3, 25, 255), word1, sop1(3, 26, 255), 1u << 26, sop1(3, 27, 128)})
                    w.push_back(v);                                        // s[24:27]: sampler words
                w.insert(w.end(), {0x7e040d00u, 0x7e060302u});             // v2 = float(v0), v3 = v2
                w.insert(w.end(), level_code.begin(), level_code.end());
                if (offset) w.insert(w.end(), {0xf1500108u, (6u << 21) | (4u << 16) | (8u << 8) | 1u});  // image_gather4_l_o v[8:11], v[1:4]
                else w.insert(w.end(), {0xf1100108u, (6u << 21) | (4u << 16) | (8u << 8) | 2u});         // image_gather4_l v[8:11], v[2:4]
                w.push_back(kEndpgm);
                Program g = fixture(w, false, false);
                g.offline = true;
                g.used.clear();
                g.used.push_back({0, 3, 0, 0, 0, 8, 4, 1});                // t0: a texture in the table at s[4:5]
                g.loads.push_back({0, 0, 2, 0, 0});
                return g;
            };
            auto lowered = [&](const Program& g, bool wave, std::string& err) {
                ir::Function f;
                size_t n = 0;
                bool needs_wave = false;
                return lower_program(g, wave, f, n, err, needs_wave);
            };
            auto refuses = [&](const char* name, const std::vector<uint32_t>& code, const char* why, bool wave = false,
                               bool offset = false, uint32_t word1 = 12u << 20) {
                std::string err;
                const bool ok = lowered(program(code, offset, word1), wave, err);
                expect(!ok && err.find(why) != std::string::npos, name, ok ? "translated" : err);
            };
            auto translates = [&](const char* name, const std::vector<uint32_t>& code, bool wave = false, bool offset = false,
                                  uint32_t word1 = 12u << 20) {
                std::string err;
                expect(lowered(program(code, offset, word1), wave, err), name, err);
            };
            auto cat = [](std::initializer_list<std::vector<uint32_t>> parts) {
                std::vector<uint32_t> w;
                for (auto& p : parts) w.insert(w.end(), p.begin(), p.end());
                return w;
            };
            const char* whole = "level is not proven a whole number";
            translates("gather level: a converted integer", {cvt_i32_v4});
            refuses("gather level: a constant 1.5 refuses", mov_lit(4, kOneHalf), whole);
            refuses("gather level: a whole number times 0.5 refuses", {cvt_i32_v4, 0x100808f0u}, whole);  // v_mul_f32 v4, 0.5, v4
            // ceil(log2(x)) - 1 is NaN for x < 0 (and the log is not followed): refused; the title's max(0, ..) makes it
            // nonnan (v_max_f32 returns the other operand of a NaN): translates
            const std::vector<uint32_t> log_ceil = {0x7e084f02u, 0x7e084504u, 0x060808f3u};  // v4 = ceil(log2(v2)) - 1
            refuses("gather level: ceil(log2 x) - 1 without the max refuses", log_ceil, whole);
            translates("gather level: max(0, ceil(log2 x) - 1) (the title's form)", cat({log_ceil, {0x20080880u}}));
            // a whole level written under a narrowed EXEC, a fractional older definition, EXEC restored by s_mov before the
            // gather: lanes the narrowing left out read 1.5
            refuses("gather level: a restored EXEC region does not hide an older fractional definition",
                    cat({mov_lit(4, kOneHalf), {save_exec, cmpx_lanes, cvt_i32_v4, restore_exec}}), whole);
            // the same written before the narrowing (the region's straight start, an s_mov save): every lane wrote it
            translates("gather level: a write on the straight start of a restore region replaces the older definition",
                       cat({mov_lit(4, kOneHalf), {save_exec, cvt_i32_v4, cmpx_lanes, restore_exec}}));
            // s_and_saveexec changes EXEC itself: its region has no straight start
            refuses("gather level: an s_and_saveexec region has no straight start",
                    cat({mov_lit(4, kOneHalf), {0x7d8a0080u, sop1(0x24, 30, 106), cvt_i32_v4, restore_exec}}), whole);
            // a definition behind a back edge (v4 += 1.0 in a loop of four): not decided
            refuses("gather level: a definition behind a back edge refuses",
                    {0x7e080280u, sop1(3, 40, 132), 0x060808f2u, sop2(1, 40, 40, 129), sopc(7, 40, 128), 0xbf85fffcu}, whole);
            // v_writelane writes one lane whatever EXEC is: a candidate the facts do not follow
            refuses("gather level: v_writelane into the level refuses",
                    cat({{cvt_i32_v4}, {sop1(3, 40, 255), kOneHalf, 0xd7610004u, (133u << 9) | 40u}}), whole);
            // output modifiers and sub-dword / cross-lane forms are not followed (the same values without them translate)
            refuses("gather level: clamp refuses", {0xd5858004u, 256u}, whole);
            refuses("gather level: omod refuses", {0xd5850004u, 256u | (1u << 27)}, whole);
            translates("gather level: the VOP3 form without modifiers", {0xd5850004u, 256u});
            refuses("gather level: an SDWA copy refuses", {0x7e0a0b00u, 0x7e0802f9u, 0x00060605u}, whole);
            translates("gather level: a plain copy", {0x7e0a0b00u, 0x7e080305u});
            refuses("gather level: a DPP copy refuses (wave model)", {0x7e0a0b00u, 0x7e0802fau, 0xff00e405u}, whole, true);
            // a join of two whole definitions (the title's shape: stage 08fc4c3c0b2195b8 +0xB7C / +0xBF4 into +0xC84)
            translates("gather level: a join of two whole definitions",
                       {cvt_i32_v4, sopc(6, 6, 128), 0xbf840002u, 0x7e0a0d00u, 0x7e080305u});
            // S6: MinLOD above MaxLOD (the console unit's order when they cross is not measured)
            refuses("gather level: MIN_LOD above MAX_LOD refuses", {cvt_i32_v4}, "MIN_LOD above MAX_LOD", false, false,
                    (4u << 8) | (2u << 20));
            translates("gather level: MIN_LOD 1, MAX_LOD 4", {cvt_i32_v4}, false, false, (1u << 8) | (4u << 20));
            // S4: every definition of the offsets a lane can read: an in-block EXEC restore brings back lanes that kept an
            // older offset of (-16, 0) (the block's last writer alone said (2, 2))
            refuses("gather level: offsets of lanes an EXEC restore re-enabled",
                    cat({{cvt_i32_v4}, mov_lit(1, 0x30u), {save_exec, cmpx_lanes}, mov_lit(1, 0x202u), {restore_exec}}),
                    "outside [-8, 7]", false, true);
            translates("gather level: offsets in range on every path",
                       cat({{cvt_i32_v4}, mov_lit(1, 0x3f3fu), {save_exec, cmpx_lanes}, mov_lit(1, 0x202u), {restore_exec}}), false, true);
            // S5: one step budget for the whole proof: v4 = max(v4, v4) n times reads each definition twice per level
            auto doubling = [&](int n) {
                std::vector<uint32_t> w = {cvt_i32_v4};
                for (int i = 0; i < n; i++) w.push_back(0x20080904u);  // v_max_f32 v4, v4, v4
                return w;
            };
            translates("gather level: a short chain of sums", doubling(8));
            refuses("gather level: a proof past its step budget refuses by name", doubling(20), "exceeded its budget");
        }
        // (translator 109, AUDIT-fable M1 of gbcull) the order of lower_program's attempts: a cross-lane refusal a retry of the
        // lane model reached never ends the retries early (a later attempt may translate the program in the lane model),
        // and it is the verdict (with needs_wave) only when they all fail
        {
            const std::string path = "s40 read as data but it holds different things on different paths";
            const std::string mask = "s40 holds a lane mask and is read as a number";
            using Step = RetryOrder::Step;
            RetryOrder lane(false);
            expect(lane.refused(0, path, false, true, true) == Step::Next, "retry order: a path refusal goes on to the retries");
            expect(lane.refused(1, mask, true, false, true) == Step::Next,
                   "retry order: a cross-lane refusal of the guarded attempt goes on to the correlated attempt");
            expect(lane.refused(2, path, false, true, true) == Step::Split, "retry order: the correlated attempt splits");
            expect(lane.refused(3, "something else", false, false, true) == Step::Fail, "retry order: another refusal ends it");
            std::string err;
            bool needs_wave = false;
            lane.verdict(err, needs_wave);
            expect(err == mask && needs_wave && lane.retry_verdict(), "retry order: the cross-lane refusal is the verdict", err);
            RetryOrder plain(false);
            plain.refused(0, path, false, true, true);
            plain.refused(1, path, false, true, true);
            for (unsigned a = 2; a < 5; a++) plain.refused(a, path, false, true, true);
            plain.verdict(err, needs_wave);
            expect(err == path && !needs_wave && !plain.retry_verdict(), "retry order: otherwise the first refusal", err);
            RetryOrder wave(true);
            wave.refused(0, path, false, true, true);
            wave.refused(1, mask, true, false, true);
            wave.verdict(err, needs_wave);
            expect(err == path && !needs_wave && !wave.retry_verdict(), "retry order: the wave model keeps its first refusal", err);
            RetryOrder other(false);
            expect(other.refused(0, mask, true, false, true) == Step::Fail, "retry order: a first refusal that is no path refusal ends it");
            other.verdict(err, needs_wave);
            expect(err == mask && needs_wave && !other.retry_verdict(), "retry order: attempt 0's own needs_wave", err);
        }

        // GPU fixtures use fixed encodings so the cases survive changes to the console compiler's register allocation.
        if (argc == 2) {
            auto emit = [&](const char* name, const std::vector<uint32_t>& words, int model,
                            bool wave32 = false, uint32_t lds_bytes = 0, bool pixel = false) {
                Options options;
                options.force_model = model;
                Program program = fixture(words, wave32, true);
                program.lds_bytes = lds_bytes;
                if (pixel) {
                    program.stage = HwStage::PS;
                    program.float_mode = 0xc0;
                    program.top_user_dword = 1;
                    program.root_layout = {{0, 0, 1, 0, 0, 0}};
                    program.used.clear();
                }
                Translation t = translate_program({}, program, options);
                expect(t.ok, name, t.error);
                if (!t.ok) return;
                std::string path = std::string(argv[1]) + "/" + name + ".auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    bool written = fwrite(t.hlsl.data(), 1, t.hlsl.size(), file) == t.hlsl.size();
                    expect(fclose(file) == 0 && written, "write GPU fixture", path);
                } else {
                    expect(false, "open GPU fixture", path);
                }
            };
            auto mov_v = [](uint32_t dst, uint32_t src) { return 0x7e000200u | (dst << 17) | src; };
            // Alternate between a null 1D SRV and mip 2 of a 69-wide texture.
            // Two independent waterfall walks of v3 select the same image.
            std::vector<uint32_t> width_code;
            push_sload4(width_code, 0, 4);
            width_code.insert(width_code.end(), {sop1(3, 40, 7), sop1(3, 41, 128),
                (0x1bu << 25) | (3u << 17) | 129u, (0x25u << 25) | (3u << 17) | (3u << 9) | 129u,
                sop1(3, 24, 126), sop1(3, 126, 24)});
            auto width_loop = [&](bool image) {
                auto& w = width_code;
                w.push_back(sop1(3, 25, 126));
                size_t head = w.size();
                w.insert(w.end(), {0x7e000400u | (26u << 17) | 259u,
                    0x7c000000u | (0xd2u << 17) | (3u << 9) | 26u, sop2(0x1e, 26, 26, 133),
                    (0x3du << 26) | ((image ? 3u : 2u) << 18) | ((image ? 48u : 32u) << 6) | 20u,
                    26u << 25, 0xbf8cc07fu});
                if (image) {
                    w.insert(w.end(), {0xf0001100u, 0x000c0800u}); // image_load v8, v0, s[48:55], 1D
                } else {
                    w.insert(w.end(), {sop2(0x27, 27, 33, 255), 0x2001eu, sop2(0, 27, 27, 129),
                        sop2(0x0e, 34, 34, 255), 0x3fffu, sop2(0x2f, 34, 34, 27),
                        sop2(0x27, 35, 35, 255), 0x4000cu, sop2(0x20, 34, 34, 35),
                        sopc(0, 33, 128), sop2(0x0a, 34, 128, 34), mov_v(9, 34)});
                }
                w.push_back(sop1(0x47, 25, 25));
                w.push_back(0xbf850000u | uint16_t(head - w.size() - 1));
                w.push_back(sop1(3, 126, 24));
            };
            width_loop(false);
            const size_t second_loop = width_code.size();
            width_loop(true);
            width_code.insert(width_code.end(), {0xe0702000u, 0x80000900u, kEndpgm});
            auto width_result = [&](int model = int(Model::Lane)) {
                Program p = fixture(width_code, true, true);
                p.offline = true;
                Options options;
                options.force_model = model;
                return translate_program({}, p, options);
            };
            const auto width = width_result();
            expect(width.ok && width.hlsl.find(".GetDimensions(") != std::string::npos, "heap image prefix width", width.error);
            expect(width.ok && width.hlsl.find("if (exec) { Texture1D<") != std::string::npos &&
                   width.hlsl.find("if (exec) { Texture1D<", width.hlsl.find(".GetDimensions(")) != std::string::npos,
                   "inactive lanes never index the heap in either width waterfall", width.error);
            if (width.ok) {
                std::ofstream file(std::filesystem::path(argv[1]) / "heap_width.auto.hlsl", std::ios::binary);
                file << width.hlsl;
                expect(bool(file), "write heap width fixture");
            }
            for (int m : {int(Model::Wave), int(Model::Paired), int(Model::Hybrid)}) {
                const auto result = width_result(m);
                expect(result.ok, "heap width wave form", result.error);
                if (result.ok) {
                    std::ofstream file(std::filesystem::path(argv[1]) /
                        (std::string("heap_width_") + model_name((Model)m) + ".auto.hlsl"), std::ios::binary);
                    file << result.hlsl;
                    expect(bool(file), "write heap width wave fixture");
                }
            }
            width_code.insert(width_code.end() - 3, mov_v(5, 34));
            expect(!width_result().ok, "the last subgroup's scalar width cannot escape the waterfall");
            for (int m : {int(Model::Wave), int(Model::Paired), int(Model::Hybrid)})
                expect(!width_result(m).ok, "wave width: the last subgroup's scalar cannot escape");
            width_code.erase(width_code.end() - 4);
            width_code.insert(width_code.begin() + second_loop, mov_v(3, 129));
            expect(!width_result().ok, "width proof needs the same per-lane heap index");
            for (int m : {int(Model::Wave), int(Model::Paired), int(Model::Hybrid)})
                expect(!width_result(m).ok, "wave width: both loops need the same per-lane heap index");
            emit("vcc_pair32", vcc_pair, int(Model::Lane), true);
            emit("predicate_pair32", predicate_pair, int(Model::Lane), true);
            emit("high_mask", high_mask, (int)Model::Lane, true);
            // Saturating NC integer ALU. Across 64 lanes a wraps from
            // 0xffffffe0 to 31; against 16 this exercises both endpoints,
            // in-range and under/overflow, with a destination alias.
            std::vector<uint32_t> clamp_u32;
            push_sload4(clamp_u32, 0, 4);
            clamp_u32.insert(clamp_u32.end(), {mov_v(1, 255), 0xffffffe0u,
                (0x25u << 25) | (1u << 17) | (1u << 9) | 256u,
                mov_v(2, 257), 0xd5258002u, (144u << 9) | 258u,
                0xe0702000u, 0x80000200u,
                0xd5268002u, (144u << 9) | 257u,
                0xe0702100u, 0x80000200u,
                0xd5278002u, (144u << 9) | 257u,
                0xe0702200u, 0x80000200u,
                0xd5260002u, (144u << 9) | 257u,
                0xe0702300u, 0x80000200u, kEndpgm});
            emit("clamp_u32", clamp_u32, int(Model::Lane));
            {
                Options fallback;
                fallback.force_model = int(Model::Wave);
                auto gated = translate_program({}, fixture(clamp_u32, false, true), fallback, true);
                expect(!gated.ok && gated.error.find("wave dispatch GPU time not measured") != std::string::npos,
                       "unmeasured integer clamp wave retry stays gated", gated.error);
            }
            // (translator 109) s_flbit_i32_b64: zeros before the first one from bit 63 (RDNA2 ISA 12.3), -1 for none;
            // a high dword with a one, a zero high dword (32 + the low count), zero, bit 63 set, a zero low dword.
            // Root constants k0..k3 arrive in s6..s9 (the bench gives 0x1000 + k); the reference (gpu_proofs.hlsli flbit64)
            // walks the bits itself.
            std::vector<uint32_t> flbit;
            push_sload4(flbit, 0, 4);
            flbit.insert(flbit.end(), {
                sop2(30, 10, 6, 131), sop2(32, 11, 7, 132),          // s[10:11] = (k1 >> 4):(k0 << 3)
                sop1(22, 20, 10),                                    // s20 = flbit64(s[10:11])
                sop1(3, 22, 8), sop1(3, 23, 128), sop1(22, 21, 22),  // s21 = flbit64(0:k2)
                sop1(3, 22, 128), sop1(22, 24, 22),                  // s24 = flbit64(0) = -1
                sop1(3, 22, 9), sop1(3, 23, 255), 0x80000001u, sop1(22, 25, 22),  // s25 = flbit64(0x80000001:k3) = 0
                sop1(3, 22, 128), sop1(3, 23, 9), sop1(22, 26, 22),  // s26 = flbit64(k3:0)
                sop2(30, 21, 21, 135), sop2(30, 25, 25, 142), sop2(30, 26, 26, 149),
                sop2(16, 20, 20, 21), sop2(16, 20, 20, 25), sop2(16, 20, 20, 26), sop2(18, 20, 20, 24),
                0x7e000200u | (2u << 17) | 20u,                      // v_mov_b32 v2, s20
                0xe0702000u, 0x80000200u, kEndpgm,
            });
            emit("flbit64", flbit, (int)Model::Lane);
            emit("flbit64_wave", flbit, (int)Model::Wave);
            emit("register_bank", bank, (int)Model::Wave, false, 256);
            std::vector<uint32_t> lds;
            push_sload4(lds, 0, 4);
            auto lit = [&](unsigned dst, uint32_t value) {
                lds.insert(lds.end(), {mov_v(dst, 255), value});
            };
            auto vop2 = [&](unsigned op, unsigned dst, unsigned src0, unsigned src1) {
                lds.push_back((op << 25) | (dst << 17) | (src1 << 9) | src0);
            };
            auto ds = [&](unsigned op, unsigned addr, unsigned offset, unsigned data, unsigned dst) {
                lds.insert(lds.end(), {0xd8000000u | (op << 18) | offset, addr | (data << 8) | (dst << 24)});
            };
            auto lds_output = [&](unsigned row, unsigned vgpr) {
                lds.insert(lds.end(), {0xe0702000u | (row * 256), 0x80000000u | (vgpr << 8)});
            };
            vop2(0x1a, 1, 130, 0); // v1 = lane * 4
            lit(2, 0x12345678);
            ds(0x0d, 1, 0, 2, 0); // seed each dword
            lds.push_back(0xbf8a0000u); // s_barrier between waves
            vop2(0x1b, 3, 159, 0); // lane & 31
            vop2(0x1a, 3, 130, 3); // (lane & 31) * 4
            vop2(0x16, 4, 132, 0); // lane >> 4
            vop2(0x1b, 4, 130, 4); // (lane >> 4) & 2
            vop2(0x1a, 6, 144, 4); // a distinct high-half value for the second wave
            vop2(0x25, 4, 259, 4); // address of the low or high half
            lit(2, 0x81d380bf);
            ds(0x1f, 4, 0, 2, 0);
            lds.push_back(0xbf8a0000u);
            ds(0x36, 3, 0, 0, 5);
            lds_output(0, 5);       // both software waves updated the same dword
            lds.push_back(0xbf8a0000u);
            vop2(0x1d, 2, 262, 2); // distinguish both halves when checking the read offset
            ds(0xa1, 4, 0, 2, 0);
            lds.push_back(0xbf8a0000u);
            ds(0x3b, 3, 2, 0, 5); // sign-extended half at an immediate byte offset
            lds_output(1, 5);
            lit(5, 0x76543210);
            ds(0xa4, 3, 0, 0, 5); // signed byte into low half
            lds_output(2, 5);
            ds(0xa7, 3, 2, 0, 5); // half into high, retaining signed byte
            lds_output(3, 5);
            ds(0xa6, 3, 2, 0, 3); // address and destination overlap
            lds_output(4, 3);
            lds.push_back(kEndpgm);
            emit("lds_sub_proof", lds, (int)Model::Wave, true, 256);
            // Sub-dword accesses at the end of the LDS allocation (RDNA2 ISA 3.6.1): 256 declared bytes are one
            // 1 KiB block, so bytes 256..1023 are real LDS and everything from 1024 on reads 0 and drops writes.
            lds.clear();
            push_sload4(lds, 0, 4);
            vop2(0x1a, 1, 130, 0);  // v1 = lane * 4
            const uint32_t seeds[4] = {0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff01u};
            for (unsigned k = 0; k < 4; k++) {
                lit(2, seeds[k]);
                ds(0x0d, 1, 256 * k, 2, 0);  // dwords 64k .. 64k + 63
            }
            lds.push_back(0xbf8a0000u);
            vop2(0x1a, 3, 129, 0);  // v3 = lane * 2
            lit(4, 1022);
            vop2(0x25, 3, 260, 3);  // v3 = 1022 + 2 lane: lane 0 writes the last halfword, the others nothing
            lit(2, 0xbeef);
            ds(0x1f, 3, 0, 2, 0);
            lit(4, 1023);
            vop2(0x25, 5, 260, 0);  // v5 = 1023 + lane: lane 0 writes the last byte
            lit(2, 0x5a);
            ds(0x1e, 5, 0, 2, 0);
            lds.push_back(0xbf8a0000u);
            ds(0x3c, 3, 0, 0, 6);  // ds_read_u16 at 1022 + 2 lane
            lds_output(0, 6);
            lit(4, 1020);
            vop2(0x25, 5, 260, 0);
            ds(0x3a, 5, 0, 0, 6);  // ds_read_u8 at 1020 + lane
            lds_output(1, 6);
            vop2(0x1a, 7, 129, 0);
            lit(4, 980);
            vop2(0x25, 7, 260, 7);
            ds(0x3b, 7, 20, 0, 6);  // ds_read_i16 at 980 + 2 lane + 20
            lds_output(2, 6);
            lit(4, 1020);
            vop2(0x25, 9, 260, 1);
            lit(8, 0x1234);
            ds(0xa7, 9, 0, 0, 8);  // ds_read_u16_d16_hi at 1020 + 4 lane, the low half kept
            lds_output(3, 8);
            lds.push_back(kEndpgm);
            emit("lds_sub_bounds", lds, (int)Model::Wave, true, 256);
            // One native wave: full, sparse across the two halves,
            // empty EXEC, wraparound and inactive VGPR preservation.
            lds.clear();
            push_sload4(lds, 0, 4);
            lit(1, 0);
            lit(2, 0xffffffe0u);
            lit(4, 0x13579bdfu);
            lit(5, 0x2468ace0u);
            lds.push_back(sop1(4, 126, 129)); // only lane zero seeds LDS
            ds(0x0d, 1, 8, 2, 0);
            lds.push_back(sop1(4, 126, 193)); // all 64 lanes
            ds(0x3e, 0, 8, 0, 3);
            lds.push_back(sop2(0x1f, 126, 129, 191)); // bit 63
            lds.push_back(sop2(0x11, 126, 126, 133)); // lanes 0,2,63
            ds(0x3e, 0, 8, 0, 4);
            lds.push_back(sop1(4, 126, 128)); // empty EXEC
            ds(0x3e, 0, 8, 0, 5);
            lds.push_back(sop1(4, 126, 193));
            ds(0x36, 1, 8, 0, 6);
            lds_output(0, 3);
            lds_output(1, 4);
            lds_output(2, 5);
            lds_output(3, 6);
            lds.push_back(kEndpgm);
            emit("lds_append_wave", lds, (int)Model::Wave, false, 256);
            emit("lds_append_paired", lds, (int)Model::Paired, false, 256);
            Program ap = fixture(lds, false, true);
            ap.lds_bytes = 256;
            Options append_options;
            append_options.force_model = int(Model::Wave);
            auto append_gate = translate_program({}, ap, append_options, true);
            expect(!append_gate.ok && append_gate.error.find("GPU time not measured") != std::string::npos,
                   "ds_append stays refused in the runtime until timing", append_gate.error);
            append_options.force_model = int(Model::Hybrid);
            auto hybrid_append = translate_program({}, ap, append_options);
            expect(!hybrid_append.ok && hybrid_append.error.find("single host wave") != std::string::npos,
                   "ds_append does not split a native wave's atomic across host waves", hybrid_append.error);
            append_options.force_model = int(Model::Wave);
            ap.threads[0] = 63;
            auto partial_append = translate_program({}, ap, append_options);
            expect(!partial_append.ok && partial_append.error.find("partial native wave") != std::string::npos,
                   "ds_append partial native wave refused", partial_append.error);
            ap.threads[0] = 64;
            for (uint32_t mutation : {0x20000u, 1u, 0x400u}) {
                auto changed = lds;
                auto op = std::find(changed.begin(), changed.end(), 0xd8f80008u);
                if (op != changed.end()) *op |= mutation;
                Program invalid = fixture(changed, false, true);
                invalid.lds_bytes = 256;
                const auto refused_append = translate_program({}, invalid, append_options);
                expect(!refused_append.ok && refused_append.error.find("ds_append") != std::string::npos,
                       "ds_append GDS, unaligned or outside LDS refused", refused_append.error);
            }
            // Parallel permutation of the distinct halves of a W64 lane
            // mask, interleaved with independent vector work.
            auto mask_perm_program = [&](unsigned mutation, bool numeric=false,bool low_first=false) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                w.push_back(sop1(3,12,139)); // old numeric low = 11
                w.push_back(sop1(3,13,140)); // old numeric high = 12
                w.push_back(0x7c000000u | (0xc4u<<17) | (numeric?144u:176u)); // vcc = threshold > lane
                w.push_back(sop1(4,40,106));
                const unsigned from=low_first?41:40,to=low_first?13:12;
                w.push_back(sop1(3,low_first?12:13,low_first?40:41));
                w.push_back(sop2(0x12,from,from,to));
                w.push_back(mov_v(9,129)); // independent lane work
                if (mutation==1) w.push_back(mov_v(9,from)); // observes intermediate
                if (mutation==2) w.push_back(sopc(0,from,128)); // SCC / intermediate
                w.push_back(sop2(0x12,to,from,to));
                if (mutation!=3) w.push_back(sop2(0x12,from,from,to));
                if (mutation==4) w.push_back(mov_v(9,low_first?40:41)); // orphan remains live
                if (mutation==5) w.push_back(0xbf840001u); // final SCC observed
                w.push_back(sop1(4,40,106));
                if (numeric) {
                    w.push_back(sop1(4,60,126)); // save every lane
                    w.push_back(0x7c000000u | (0xd4u<<17) | 136u); // EXEC = lane < 8
                    w.push_back(sop2(0x1e,30,10,152)); // group.x << 24
                    w.insert(w.end(),{sop2(0x10,31,10,255),0x80000000u});
                    w.push_back(sop2(0x11,12,12,30)); // exact numeric pair OR mask
                    w.push_back(sop1(4,126,60)); // observe bits outside previous EXEC
                }
                w.insert(w.end(), {0xd5010002u, (12u<<18)|(129u<<9)|128u});
                w.insert(w.end(), {sop2(0x1e,24,10,134),(0x25u<<25)|24u,
                    0xe0702000u,0x80000200u,kEndpgm});
                return w;
            };
            emit("mask_permutation", mask_perm_program(0), int(Model::Lane));
            emit("mask_numeric_or", mask_perm_program(0,true), int(Model::Lane));
            for (unsigned m=1;m<=5;++m) {
                Options opt; opt.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(mask_perm_program(m),false,true),opt);
                expect(!r.ok, ("mask permutation mutation "+std::to_string(m)).c_str(),r.error);
            }
            emit("mask_permutation_low_first",mask_perm_program(0,false,true),int(Model::Lane));
            for(unsigned m=1;m<=5;++m){Options o;o.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(mask_perm_program(m,false,true),false,true),o);
                expect(!r.ok,("low-first mask permutation mutation "+std::to_string(m)).c_str(),r.error);}
            // A native parallel copy can be all word/pair moves, without XOR.
            auto mask_copy_only=[&](unsigned mutation){
                std::vector<uint32_t> w;push_sload4(w,0,4);
                w.push_back(sop1(4,14,145));
                w.push_back(0x7c000000u|(0xc4u<<17)|176u);w.push_back(sop1(4,40,106));
                w.push_back(sop1(3,12,40));
                w.push_back(sop1(4,44,14));
                w.push_back(mov_v(9,129));
                if(mutation==1)w.push_back(mov_v(9,12));
                if(mutation==3)w.push_back(sop1(3,41,128));
                if(mutation!=2)w.push_back(sop1(3,13,41));
                w.push_back(sop1(4,40,44));
                w.insert(w.end(),{0xd5010002u,(12u<<18)|(129u<<9)|128u,
                    sop2(0x1e,24,10,134),(0x25u<<25)|24u,0xe0702000u,0x80000200u,kEndpgm});return w;
            };
            emit("mask_copy_only",mask_copy_only(0),int(Model::Lane));
            for(unsigned m=1;m<=3;++m){Options o;o.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(mask_copy_only(m),false,true),o);
                expect(!r.ok,"unsafe pure mask parallel copy",r.error);}
            auto mask_xor_pair=[&](unsigned mutation,bool opaque=false){
                auto w=mask_perm_program(0);w.resize(w.size()-5); // trigger established half-permutation retry first
                w.push_back(0x7c000000u|(0xc4u<<17)|176u);w.push_back(sop1(4,40,106));
                w.push_back(0x7c000000u|(0xc4u<<17)|136u);
                w.push_back(sop1(4,62,opaque?0:145));
                if(opaque)w.push_back(sop1(4,42,2));
                w.push_back(sop2(0x13,40,40,62));
                if(mutation==1)w.push_back(mov_v(9,40));
                w.push_back(sop2(0x13,62,40,62));
                if(mutation!=2)w.push_back(sop2(0x13,40,40,62));
                w.push_back(sop2(0x13,106,106,62));
                w.push_back(sop2(0x13,62,106,62));
                w.push_back(sop2(0x13,106,106,62));
                if(mutation==3){w.push_back(mov_v(2,131));w.push_back(0xbf840002u);}
                w.insert(w.end(),{0xd5010002u,(106u<<18)|(129u<<9)|128u,
                    sop2(0x1e,24,10,134),(0x25u<<25)|24u,0xe0702000u,opaque?0x800a0200u:0x80000200u,kEndpgm});return w;
            };
            emit("mask_xor_pair",mask_xor_pair(0),int(Model::Lane));
            emit("mask_xor_pair_opaque",mask_xor_pair(0,true),int(Model::Lane));
            for(unsigned m=1;m<=3;++m){Options o;o.force_model=int(Model::Lane);auto r=translate_program({},fixture(mask_xor_pair(m,true),false,true),o);
                expect(!r.ok,("unsafe whole-pair XOR permutation "+std::to_string(m)).c_str(),r.error);}
            // A still-conflicting pair may be copied as opaque native
            // words, but any attempted numerical read remains refused.
            auto mask_perm_conflict = [&](bool observe) {
                auto w=mask_perm_program(0);
                // Between the initial descriptor load and mask formation:
                // s28:29 is descriptor or number on two full-EXEC paths.
                size_t at=2;
                std::vector<uint32_t> branch={sop1(3,20,10),sopc(0,20,128),0xbf840002u,
                    sop1(4,28,0),0xbf820001u,sop1(4,28,140),sop1(3,20,128)};
                w.insert(w.begin()+at,branch.begin(),branch.end());
                auto end=std::find(w.begin()+at+branch.size()+5,w.end(),sop2(0x12,40,40,12));
                // find the second low-word XOR into s40 (the swap ends)
                if(end!=w.end()) end=std::find(end+1,w.end(),sop2(0x12,40,40,12));
                if(end!=w.end()) {
                    const std::vector<uint32_t> extra={sop2(0x12,40,40,28),
                        sop2(0x12,28,40,28),sop2(0x12,40,40,28),sop1(3,41,29),
                        sop1(4,42,40)};
                    const size_t pos=end-w.begin()+1;
                    w.insert(w.begin()+pos,extra.begin(),extra.end());
                    if(observe) w.insert(w.begin()+pos+extra.size(),mov_v(9,42));
                }
                return w;
            };
            emit("mask_permutation_conflict",mask_perm_conflict(false),int(Model::Lane));
            {
                Options opt; opt.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(mask_perm_conflict(true),false,true),opt);
                expect(!r.ok,"opaque conflict copied by permutation still refuses a numerical read",r.error);
            }
            // A native saved accumulator is only needed outside the
            // lanes evaluated by this iteration. Two scalar paths,
            // two loop iterations, an inner EXEC save/restore, and a
            // deliberately unrelated descriptor-valued saved pair.
            auto accumulator_program = [&](unsigned mutation) {
                std::vector<uint32_t> w;
                push_sload4(w,0,4);
                w.insert(w.end(),{mov_v(2,255),0x13579bdfu,sop1(4,60,126)});
                auto cmpx=[&](unsigned n){w.push_back(0x7c000000u|(0xd4u<<17)|(128u+n));};
                cmpx(48);
                w.push_back(sop1(4,22,126));
                push_vop3_cmp(w,0xc4,64,160,256); // accumulator: lane < 32
                w.push_back(sop1(3,29,128)); // two iterations
                const size_t loop=w.size();
                w.push_back(sop1(4,100,0)); // stale descriptor on the bypass
                w.push_back(sopc(0,10,128)); // group 0 takes the saved copy
                size_t to_bypass=w.size();w.push_back(0xbf840000u);
                if(mutation!=1)w.push_back(sop1(4,100,64));
                cmpx(16);
                if(mutation==2)w.push_back(sop1(4,64,128)); // clobber old accumulator after saving it
                size_t to_join=w.size();w.push_back(0xbf820000u);
                w[to_bypass]|=uint32_t(w.size()-to_bypass-1);
                if(mutation==3)cmpx(16); // bypass is no longer full outer
                w[to_join]|=uint32_t(w.size()-to_join-1);
                w.push_back(sop1(4,70,126)); // inner EXEC region
                cmpx(8);
                w.push_back(sop1(4,126,70));
                if(mutation==4)w.push_back(sop1(4,22,126)); // outer name overwritten
                w.push_back(sop2(0x15,64,100,126));
                if(mutation==5)w.push_back(0xbf840001u); // SCC observed
                w.push_back(sop2(0x1e,30,29,130)); // 4*iteration
                w.push_back(sop2(0x01,30,136,30)); // 8 - 4*iteration
                push_vop3_cmp(w,0xc4,106,30,256);
                w.push_back(sop2(0x11,64,64,106));
                w.push_back(sop1(4,126,22));
                w.push_back(sop2(0,29,29,129));
                w.push_back(sopc(0,29,130));
                size_t back=w.size();w.push_back(0xbf840000u|uint16_t(int(loop)-int(back)-1));
                w.push_back(sop2(0x15,106,64,128)); // mask only on outer
                w.insert(w.end(),{0xd5010002u,(106u<<18)|(129u<<9)|128u});
                if(mutation==6)w.push_back(sop1(4,126,60)); // widened before a second mask read
                if(mutation==6)w.insert(w.end(),{0xd5010002u,(106u<<18)|(129u<<9)|128u});
                w.push_back(sop1(4,126,60));
                w.insert(w.end(),{sop2(0x1e,24,10,134),(0x25u<<25)|24u,
                    0xe0702000u,0x80000200u,kEndpgm});
                return w;
            };
            emit("loop_accumulator_restore",accumulator_program(0),int(Model::Lane));
            for(unsigned m:{1u,2u,3u,4u,5u,6u}) {
                Options opt;opt.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(accumulator_program(m),false,true),opt);
                expect(!r.ok,("unproven accumulator mutation "+std::to_string(m)).c_str(),r.error);
            }
            // Compiler scheduling may put independent VALU work
            // between the low and high W64 mask spills and restores.
            auto spill_gap_program = [&](unsigned mutation,unsigned gaps,bool narrow=false,bool scalar=false) {
                std::vector<uint32_t> w;
                push_sload4(w,0,4);
                auto cmp=[&](unsigned n){w.push_back(0x7c000000u|(0xc4u<<17)|(128u+n));};
                auto write=[&](unsigned lane,unsigned word){
                    w.insert(w.end(),{0xd761005au,((128u+lane)<<9)|word});
                };
                auto read=[&](unsigned lane,unsigned word){
                    w.insert(w.end(),{0xd7600000u|word,((128u+lane)<<9)|(256u+90u)});
                };
                if(narrow){w.push_back(sop1(4,60,126));w.push_back(0x7c000000u|(0xd4u<<17)|176u);}
                cmp(narrow?32u:48u);write(mutation==6?63:3,106);
                if(gaps&1)w.push_back(scalar?sop1(3,65,mutation==7?reg::vcc_lo:129):mov_v(9,129));
                if(mutation==1)cmp(16); // source changed between halves
                if(mutation==2)w.push_back(mov_v(9,256+90)); // ordinary spill VGPR observer
                if(mutation==3)w.push_back(0xbf820000u); // branch/leader between halves
                write(mutation==6?0:mutation==4?5:4,107);
                cmp(8); // destroy VCC so only the saved pair supplies the result
                read(mutation==6?63:3,106);
                if(gaps&2)w.push_back(scalar?sop1(3,mutation==8?reg::vcc_hi:65,129):mov_v(9,130));
                if(mutation==5)w.insert(w.end(),{0xd5010009u,(106u<<18)|(129u<<9)|128u});
                read(mutation==6?0:4,107);
                if(narrow)w.push_back(sop1(4,126,60));
                w.insert(w.end(),{0xd5010002u,(106u<<18)|((scalar?65u:129u)<<9)|128u});
                w.insert(w.end(),{sop2(0x1e,24,10,134),(0x25u<<25)|24u,
                    0xe0702000u,0x80000200u,kEndpgm});
                return w;
            };
            emit("mask_spill_gap_save",spill_gap_program(0,1),int(Model::Lane));
            emit("mask_spill_gap_restore",spill_gap_program(0,2),int(Model::Lane));
            emit("mask_spill_gap_both",spill_gap_program(0,3),int(Model::Lane));
            emit("mask_spill_gap_narrow",spill_gap_program(0,3,true),int(Model::Lane));
            for(unsigned m=1;m<=6;++m){
                Options opt;opt.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(spill_gap_program(m,3),false,true),opt);
                expect(!r.ok,("interleaved mask spill mutation "+std::to_string(m)).c_str(),r.error);
            }
            emit("mask_spill_gap_scalar",spill_gap_program(0,3,false,true),int(Model::Lane));
            for(unsigned m=7;m<=8;++m){Options o;o.force_model=int(Model::Lane);
                auto t=translate_program({},fixture(spill_gap_program(m,3,false,true),false,true),o);
                expect(!t.ok,"unsafe scalar spill gap mutation",t.error);}
            auto ordinary_mask_vcc_gap=[&](unsigned mutation){
                auto w=spill_gap_program(0,3);w.resize(w.size()-5);
                auto cmp=[&](unsigned n){w.push_back(0x7c000000u|(0xc4u<<17)|(128u+n));};
                auto write=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd761005au,((128u+lane)<<9)|r});};
                auto read=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd7600000u|r,((128u+lane)<<9)|346u});};
                cmp(8);w.push_back(sop1(4,66,106));cmp(48);w.push_back(sop1(4,64,106));
                write(3,64);w.push_back(sop1(4,mutation==1?64:106,66));write(4,65);
                w.push_back(sop1(4,64,66));read(3,64);w.push_back(sop1(4,mutation==2?64:106,66));read(4,65);
                w.insert(w.end(),{0xd5010002u,(64u<<18)|(129u<<9)|128u,
                    sop2(0x1e,24,10,134),(0x25u<<25)|24u,0xe0702000u,0x80000200u,kEndpgm});return w;
            };
            emit("mask_spill_gap_vcc",ordinary_mask_vcc_gap(0),int(Model::Lane));
            for(unsigned m=1;m<=2;++m){Options o;o.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(ordinary_mask_vcc_gap(m),false,true),o);expect(!r.ok,"unsafe VCC gap mutation",r.error);}
            // Both independently proven native primitives can occur in
            // one shader; only its last retry enables them together.
            auto spill_perm_combo = [&](unsigned mutation){
                auto a=spill_gap_program(mutation==1?1:0,3);a.resize(a.size()-5);
                auto b=mask_perm_program(mutation==2?1:0);a.insert(a.end(),b.begin()+2,b.end());
                return a;
            };
            emit("spill_perm_combo",spill_perm_combo(0),int(Model::Lane));
            for(unsigned m=1;m<=2;++m){Options o;o.force_model=int(Model::Lane);
                auto t=translate_program({},fixture(spill_perm_combo(m),false,true),o);
                expect(!t.ok,"combined spill/permutation unsafe mutation",t.error);}
            // A pair with exact numeric dwords but a partial mask-bit
            // projection must not copy that projection into a spill slot.
            auto numeric_spill = [&](unsigned mutation,bool high) {
                auto w=spill_gap_program(0,3);
                w.resize(w.size()-5); // retain the first mask's native use
                w.insert(w.end(),{sop1(3,80,133),sop1(3,81,135),
                    sop1(4,64,reg::exec_lo),sopc(0,10,128),
                    sop2(0x0b,24,reg::neg_first,reg::zero),
                    sop2(0x0f,reg::exec_lo,reg::exec_lo,24),
                    sop1(4,62,reg::exec_lo)}); // stable name for the empty edge
                const size_t skip=w.size();w.push_back(0xbf880000u);
                w.push_back(sopc(0,10,128));
                w.push_back(sop2(0x0b,80,reg::neg_first,reg::zero));
                if(mutation==2)w.push_back(sop1(3,80,0)); // opaque descriptor, not numeric
                w.push_back(0xbf820001u);
                w[skip]|=uint32_t(w.size()-skip-1);w.push_back(0xbf820000u);
                w.push_back(sop1(4,reg::exec_lo,64));
                auto write=[&](unsigned l,unsigned r){w.insert(w.end(),{0xd761005au,((128u+l)<<9)|r});};
                auto read=[&](unsigned l,unsigned r){w.insert(w.end(),{0xd7600000u|r,((128u+l)<<9)|(256u+90u)});};
                write(11,80);write(mutation==1?13:12,81);
                w.push_back(sop1(4,80,reg::zero));read(11,80);read(12,81);
                if(mutation==3)w.insert(w.end(),{0xd5010002u,(80u<<18)|(129u<<9)|128u});
                else w.push_back(mov_v(2,high?81:80));
                w.insert(w.end(),{sop2(0x1e,24,10,134),(0x25u<<25)|24u,
                    0xe0702000u,0x80000200u,kEndpgm});
                return w;
            };
            emit("numeric_spill_low",numeric_spill(0,false),int(Model::Lane));
            emit("numeric_spill_high",numeric_spill(0,true),int(Model::Lane));
            for(unsigned m=1;m<=3;++m){Options opt;opt.force_model=int(Model::Lane);
                auto r=translate_program({},fixture(numeric_spill(m,m==1),false,true),opt);
                expect(!r.ok,("unsafe partial numeric spill mutation "+std::to_string(m)).c_str(),r.error);}
            auto pc_vcc_program = [&](unsigned mutation) {
                auto w=spill_gap_program(0,3);
                w.resize(w.size()-5); // the previous interleaved pair is live
                size_t pc=w.size();w.push_back(sop1(0x1f,reg::vcc_lo,0));
                w.insert(w.end(),{sop2(0,reg::vcc_lo,reg::vcc_lo,reg::literal),0u});
                if(mutation==1)w.push_back(mov_v(9,reg::vcc_lo));
                if(mutation==2)w.insert(w.end(),{0xd5010009u,(106u<<18)|(129u<<9)|128u});
                if(mutation==3)w.push_back(sop1(3,reg::vcc_hi,reg::zero));
                w.push_back(sop1(4,32,reg::vcc_lo));
                w.insert(w.end(),{sop1(3,34,reg::literal),256u,sop1(3,35,reg::literal),0x31016facu,
                    0x34020082u,0xe0301000u,0x80080201u, // v1 = lane*4; raw table read v2
                    sop2(0x1e,24,10,134),(0x25u<<25)|24u,0xe0702000u,0x80000200u,kEndpgm});
                size_t table=w.size();w[pc+2]=mutation==4?0x7fffff00u:uint32_t((table-pc-1)*4);
                for(unsigned j=0;j<64;++j)w.push_back(0x12345678u+17u*j);
                return w;
            };
            emit("pc_vcc_table",pc_vcc_program(0),int(Model::Lane));
            for(unsigned m=1;m<=4;++m) {Options o;o.force_model=int(Model::Lane);
                auto t=translate_program({},fixture(pc_vcc_program(m),false,true),o);
                expect(!t.ok,("unsafe PC VCC read mutation "+std::to_string(m)).c_str(),t.error);}
            // A partial mask is valid outside the original EXEC. Saving
            // that exclusion before narrowing EXEC must preserve its
            // negative name. Both group paths are exercised on the GPU.
            auto exclusion_program = [&](unsigned mutation, bool local_vcc = false) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                auto cmpx_gt = [&](unsigned n) { w.push_back(0x7c000000u | (0xd4u << 17) | (128u + n)); };
                if (local_vcc) {
                    w.insert(w.end(), {mov_v(2, 255), 0x13579bdfu, sop1(4, 60, 126)});
                    cmpx_gt(48); // only these lanes ever have valid s64/VCC
                }
                w.push_back(sop1(4, 70, 126));
                w.push_back(sopc(0, 10, 128));  // group.x == 0
                size_t to_valid = w.size();
                w.push_back(0xbf840000u);
                w.push_back(sop1(4, 102, 0));  // opaque descriptor, not a lane mask
                size_t to_join = w.size();
                w.push_back(0xbf820000u);
                w[to_valid] |= uint32_t(w.size() - to_valid - 1);
                w.push_back(sop1(4, 102, 70));
                cmpx_gt(32);
                w[to_join] |= uint32_t(w.size() - to_join - 1);
                w.push_back(sop1(4, 88, 126)); // save the exclusion
                cmpx_gt(16);
                if (mutation == 2) w.push_back(sop1(4, 88, 128)); // destroy saved exclusion
                if (mutation != 1) w.push_back(sop1(4, 126, 88));
                w.push_back(sop2(0x15, 64, 102, 126)); // s64 = partial & ~exec
                w.push_back(sop1(4, 126, 70)); // restore original group mask
                if (local_vcc) {
                    w.push_back(sop2(0x15, 106, 64, 128)); // partial VCC = s64 & ~0
                    if (mutation == 3) w.push_back(sop1(4, 126, 60)); // widened EXEC
                    if (mutation == 4) w.push_back(0xbf840002u); // scalar SCC observation skips select
                    if (mutation == 5) w.push_back(0xbf860002u); // scalar VCCZ observation skips select
                    w.insert(w.end(), {0xd5010002u, (106u << 18) | (129u << 9) | 128u});
                    w.push_back(sop1(4, 126, 60)); // store all lanes, inactive ones retain sentinel
                } else {
                    w.insert(w.end(), {0xd5010002u, (64u << 18) | (129u << 9) | 128u});
                }
                w.insert(w.end(), {sop2(0x1e, 24, 10, 134), (0x25u << 25) | 24u,
                    0xe0702000u, 0x80000200u, kEndpgm});
                return w;
            };
            emit("copied_exclusion", exclusion_program(0), int(Model::Lane));
            for (unsigned mutation : {1u, 2u}) {
                auto mutant = exclusion_program(mutation);
                Options opt; opt.force_model = int(Model::Lane);
                auto rejected = translate_program({}, fixture(mutant, false, true), opt);
                expect(!rejected.ok, "unrestored or overwritten exclusion fails closed", rejected.error);
            }
            emit("local_vcc_exclusion", exclusion_program(0, true), int(Model::Lane));
            for (unsigned mutation : {3u, 4u, 5u}) {
                const auto mutant = exclusion_program(mutation, true);
                Options opt; opt.force_model = int(Model::Lane);
                auto rejected = translate_program({}, fixture(mutant, false, true), opt);
                expect(!rejected.ok, "partial VCC rejects widened EXEC, SCC or VCCZ", rejected.error);
            }
            // Translator 52, unread_on_edge: the title's light-record shape. s40/s41 are loaded only on the arm that
            // takes the record (here group.x < 2: root constants k1, k2); the other arm sets the guard to 0, and
            // s_orn2 / s_andn2 make the guard 0 whatever s41 holds there, so the read of s40 after the guard is
            // never reached with the other arm's value. Lane model, GPU fixture over both arms; two variants where
            // the other arm's value does reach a read must be refused.
            auto unread_program = [&](uint32_t else_guard, bool read_at_end) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                auto sopp = [](uint32_t op, size_t at, size_t target) {
                    return (0x17fu << 23) | (op << 16) | (uint32_t)((int32_t)target - (int32_t)at - 1) & 0xffffu;
                };
                w.push_back(sopc(0x0a, 10, 130));  // s_cmp_lt_u32 group.x, 2
                const size_t to_else = w.size();
                w.push_back(0);
                w.insert(w.end(), {sop1(3, 40, 7), sop1(3, 41, 8), sop2(0x10, 42, 41, 40), sop2(0x0b, 24, 193, 128)});
                const size_t to_join = w.size();
                w.push_back(0);
                const size_t else_at = w.size();
                w.push_back(sop1(4, 24, else_guard));  // s_mov_b64 s[24:25], 0 (or -1: the variant that must be refused)
                const size_t join_at = w.size();
                w.insert(w.end(), {sopc(0x00, 41, 128), sop2(0x0b, 26, 193, 128), sop2(0x17, 24, 26, 24), sop2(0x15, 24, 126, 24)});
                const size_t to_end = w.size();
                w.push_back(0);
                w.push_back(sop2(0x1e, 40, 40, 133));  // s40 <<= 5
                w.push_back(mov_v(1, 40));
                w.insert(w.end(), {sop2(0x1e, 24, 10, 134), (0x25u << 25) | 24u});  // v0 += group.x * 64
                w.insert(w.end(), {0xe0702000u, 0x80000000u | (1u << 8)});
                const size_t end_at = w.size();
                if (read_at_end) w.push_back(mov_v(2, 40));  // the variant that reads s40 on every path
                w.push_back(kEndpgm);
                w[to_else] = sopp(0x04, to_else, else_at);
                w[to_join] = sopp(0x02, to_join, join_at);
                w[to_end] = sopp(0x04, to_end, end_at);
                return w;
            };
            emit("unread_proof", unread_program(128, false), (int)Model::Lane);
            for (auto [guard, at_end, what] : {std::tuple{193u, false, "unread_proof refused when the other arm's guard is -1"},
                                               std::tuple{128u, true, "unread_proof refused when s40 is read on every path"}}) {
                Options options;
                options.force_model = (int)Model::Lane;
                const std::vector<uint32_t> w = unread_program(guard, at_end);
                Translation t = translate_program({}, fixture(w, false, true), options);
                // (the old refusals: "undefined on some paths" for a value, "different things on different paths" for
                // the entry value the fixture's s40/s41 hold before the arm)
                expect(!t.ok && (t.error.find("undefined on some paths") != std::string::npos ||
                                 t.error.find("different things on different paths") != std::string::npos),
                       what, t.ok ? "translated" : t.error);
            }
            enum class GuardedRead { Table, Number, Condition };
            enum class GuardDefect { None, Inverted, Nonuniform, VccWrite, ExecWrite, BackEdge, Join };
            auto guarded_program = [&](GuardedRead read, GuardDefect defect = GuardDefect::None) {
                std::vector<uint32_t> w;
                auto branch = [&] { w.push_back(0); return w.size() - 1; };
                auto link = [&](uint32_t op, size_t at) {
                    w[at] = 0xbf800000u | (op << 16) | uint32_t(w.size() - at - 1);
                };
                push_sload4(w, 0, 4);
                if (defect == GuardDefect::ExecWrite) w.push_back(sop1(4, 28, reg::exec_lo));
                w.push_back(sopc(0x0a, 10, 130)); // group.x < 2
                const size_t to_else = branch();
                const size_t getpc = w.size();
                if (read == GuardedRead::Table) {
                    w.push_back(sop1(0x1f, 40, 0)); // PC of the embedded record, adjusted at the load
                } else if (read == GuardedRead::Number) {
                    w.push_back(sop1(3, 40, 7));    // numeric s40 on this arm
                } else {
                    w.push_back(sopc(1, 7, 128));   // SCC = k1 != 0
                }
                if (read == GuardedRead::Number) w.push_back(sop1(3, 24, reg::scc));
                else if (defect != GuardDefect::ExecWrite) w.push_back(sop1(4, reg::vcc_lo, 193));
                const size_t to_join = branch();
                link(4, to_else);
                if (read == GuardedRead::Table) {
                    w.push_back(sop1(4, 40, 0));   // descriptor pair, not an address for the scalar load
                } else if (read == GuardedRead::Number) {
                    w.push_back(sop1(3, 40, 0));   // opaque descriptor word, not an integer
                } else {
                    w.push_back(sop2(0x12, 32, 0, 129)); // opaque descriptor edit whose SCC is unavailable
                }
                if (read == GuardedRead::Number) w.push_back(sop1(3, 24, reg::scc));
                else if (defect == GuardDefect::ExecWrite) w.push_back(sop1(4, reg::exec_lo, 128));
                else w.push_back(sop1(4, reg::vcc_lo, 128));
                link(2, to_join);
                if (defect == GuardDefect::VccWrite) w.push_back(0x7d8a0080u); // v_cmp_ne_u32 vcc, 0, v0
                if (defect == GuardDefect::ExecWrite) w.push_back(sop1(0x25, 26, 28)); // restore EXEC implicitly
                if (defect == GuardDefect::Join) {
                    w.push_back(sopc(0, 10, 130));
                    const size_t unchanged = branch();
                    w.push_back(sop2(0x11, reg::vcc_lo, reg::vcc_lo, 129)); // VCC |= 1
                    link(4, unchanged); // other arm carries VCC unchanged to the test
                }
                if (read == GuardedRead::Number) {
                    // The guard comes after another branch and consumes the saved SCC.
                    w.push_back(sopc(0, 10, 129));
                    const size_t to_second = branch();
                    w.push_back(sop1(3, 30, 145));
                    const size_t to_merge = branch();
                    link(5, to_second);
                    w.push_back(sop1(3, 30, 159));
                    link(2, to_merge);
                    w.push_back(sopc(0, 24, 128));
                }
                if (defect == GuardDefect::Nonuniform)
                    w.push_back(sop2(0x13, reg::vcc_lo, reg::vcc_lo, 129)); // SCC from VCC ^ 1
                const size_t to_end = branch();
                size_t table_offset = 0, scc_end = 0;
                if (read == GuardedRead::Table) {
                    w.push_back(0xf40c0c14u); // s_load_dwordx8 s[48:55], s[40:41], immediate
                    table_offset = branch();
                    w.push_back(mov_v(1, 48));
                } else if (read == GuardedRead::Number) {
                    w.push_back(sop2(0x12, 40, 40, 30));
                    w.push_back(mov_v(1, 40));
                } else {
                    scc_end = branch();
                    w.push_back(mov_v(1, 177));
                }
                w.insert(w.end(), {sop2(0x1e, 22, 10, 134), (0x25u << 25) | 22u, 0xe0702000u, 0x80000100u});
                const size_t past_loop = defect == GuardDefect::BackEdge ? branch() : 0;
                const uint32_t guard = read == GuardedRead::Number || defect == GuardDefect::Nonuniform ? 5u :
                                       defect == GuardDefect::ExecWrite ? 8u : 6u;
                link(guard ^ uint32_t(defect == GuardDefect::Inverted), to_end);
                if (scc_end) link(4, scc_end);
                if (past_loop) {
                    w.push_back(sop1(4, reg::vcc_lo, 193));
                    w.push_back(sopc(0, 10, 130));
                    const auto back = uint16_t(int(to_end) - int(w.size()) - 1);
                    w.push_back(0xbf850000u | back); // group 2 takes the back edge with the guard changed
                    link(2, past_loop);
                }
                w.push_back(kEndpgm);
                if (table_offset) {
                    w[table_offset] = (125u << 25) | uint32_t((w.size() - getpc - 1) * 4);
                    w.insert(w.end(), {0x1234abcd, 1, 2, 3, 4, 5, 6, 7});
                }
                return w;
            };
            for (auto [read, name] : {std::pair{GuardedRead::Table, "guarded_table"},
                                     std::pair{GuardedRead::Number, "guarded_number"},
                                     std::pair{GuardedRead::Condition, "guarded_scc"}}) {
                emit(name, guarded_program(read), int(Model::Lane));
                // (translator 109) the same proof in the wave model: the number form; the table and SCC forms decide
                // their guard by a lane-model fact about the mask (README.md "Guarded scalar reads in the wave model")
                // and stay refused there
                if (read == GuardedRead::Number) {
                    emit((std::string(name) + "_wave").c_str(), guarded_program(read), int(Model::Wave));
                    // (AUDIT-fable M1 of gbcull) translated in the wave model only by its guarded retry: the software wave
                    // model takes it only by the caller's explicit choice (DXC's forced retry is refused by name)
                    Options retry;
                    retry.force_model = int(Model::Wave);
                    const Translation r = translate_program({}, fixture(guarded_program(read), false, true), retry, true);
                    expect(!r.ok && r.error.find("translator 109 path proof") != std::string::npos,
                           "a guarded wave-model read stays out of the software wave model", r.ok ? "translated" : r.error);
                } else {
                    Options wave;
                    wave.force_model = int(Model::Wave);
                    const Translation w = translate_program({}, fixture(guarded_program(read), false, true), wave);
                    expect(!w.ok, "the wave model does not take a mask fact of the lane model", std::string(name) + ": translated");
                }
                auto mutated = guarded_program(read, GuardDefect::Inverted);
                const char* why = read == GuardedRead::Condition ? "SCC read after" : "different things on different paths";
                for (Model model : {Model::Lane, Model::Wave}) {
                    Options options;
                    options.force_model = int(model);
                    Translation t = translate_program({}, fixture(mutated, false, true), options);
                    expect(!t.ok && t.error.find(why) != std::string::npos,
                           "inverted guard refuses the reachable undefined read", std::string(name) + ": " + (t.ok ? "translated" : t.error));
                }
            }
            auto refuse_guard = [&](const char* name, const Program& program) {
                Options options;
                options.force_model = int(Model::Lane);
                const Translation t = translate_program({}, program, options);
                expect(!t.ok && t.error.find("different things on different paths") != std::string::npos,
                       name, t.ok ? "translated" : t.error);
            };
            // A stale descriptor word affects only a comparison consumed by
            // a zero mask. VCC itself is then fully overwritten by an
            // unrelated less-than comparison. Its old taint must not survive
            // that definition; removing the overwrite or reading a tainted
            // scalar in the new comparison must retain the refusal.
            auto swept_vcc = [&](unsigned mutation) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                w.push_back(sop1(4, 60, reg::exec_lo));
                w.push_back(sopc(0x0a, 10, 129));
                const size_t to_else = w.size();
                w.push_back(0xbf840000u);
                w.push_back(sop1(3, 40, 7));
                w.push_back(sop1(4, 56, reg::neg_first));
                const size_t to_join = w.size();
                w.push_back(0xbf820000u);
                w[to_else] |= uint32_t(w.size() - to_else - 1);
                w.push_back(sop1(3, 40, 0)); // opaque descriptor word
                w.push_back(sop1(4, 56, 128)); // annihilate its compare
                w[to_join] |= uint32_t(w.size() - to_join - 1);
                w.insert(w.end(), {0x9393ff28u, 0x00080000u, 0xb19300ffu});
                push_vop3_cmp(w, 0x82, reg::vcc_lo, 19, 256);
                w.push_back(sop2(0x0b, 58, reg::neg_first, 128));
                w.push_back(sop2(0x11, 58, 58, reg::vcc_lo));
                w.push_back(sop2(0x0f, 56, 58, 56));
                w.push_back(sop2(0x0f, reg::exec_lo, 56, reg::exec_lo));
                const size_t first_skip = w.size();
                w.push_back(0xbf880000u);
                w.insert(w.end(), {mov_v(3, 135), 0xe0702000u, 0x80000300u});
                w[first_skip] |= uint32_t(w.size() - first_skip - 1);
                w.push_back(sop1(4, reg::exec_lo, 60));
                if (mutation != 1)
                    push_vop3_cmp(w, 0xc1, reg::vcc_lo, mutation == 2 ? 19 : reg::zero, 256);
                w.push_back(sop2(0x0f, reg::exec_lo, reg::vcc_lo, reg::exec_lo));
                const size_t second_skip = w.size();
                w.push_back(0xbf880000u);
                w.insert(w.end(), {0xd7460001u, (256u << 18) | (134u << 9) | 10u,
                    mov_v(3, 170), 0xe0702200u, 0x80000301u});
                w[second_skip] |= uint32_t(w.size() - second_skip - 1);
                w.push_back(kEndpgm);
                return w;
            };
            emit("swept_vcc", swept_vcc(0), int(Model::Lane));
            for (unsigned mutation : {1u, 2u}) {
                Options o;
                o.force_model = int(Model::Lane);
                const auto w = swept_vcc(mutation);
                expect(!translate_program({}, fixture(w, false, true), o).ok,
                       "stale or newly tainted VCC cannot authorize a scalar path");
            }
            // The packed interpolation operand 0x46 names attribute 6,
            // channel 1, not s70. A stale s70 mask can be dead after its
            // guarded numerical use even when that attribute is read.
            auto interpolated_taint = [&](bool real_read) {
                std::vector<uint32_t> w = {mov_v(3, 129), mov_v(4, 128),
                    sop1(4, 60, reg::exec_lo), sopc(0, 0, 128)};
                const size_t to_else = w.size();
                w.push_back(0xbf840000u);
                w.push_back(sop1(3, 70, 129));
                w.push_back(sop1(4, 56, reg::neg_first));
                const size_t to_join = w.size();
                w.push_back(0xbf820000u);
                w[to_else] |= uint32_t(w.size() - to_else - 1);
                w.push_back(sop1(4, 70, reg::exec_lo));
                w.push_back(sop1(4, 56, 128));
                w[to_join] |= uint32_t(w.size() - to_join - 1);
                w.insert(w.end(), {0x9393ff46u, 0x00080000u, 0xb19300ffu});
                push_vop3_cmp(w, 0x82, reg::vcc_lo, 19, 259);
                w.push_back(sop2(0x0b, 58, reg::neg_first, 128));
                w.push_back(sop2(0x11, 58, 58, reg::vcc_lo));
                w.push_back(sop2(0x0f, 56, 58, 56));
                w.push_back(sop2(0x0f, reg::exec_lo, 56, reg::exec_lo));
                const size_t skip = w.size();
                w.push_back(0xbf880000u);
                w.push_back(mov_v(4, 242));
                w[skip] |= uint32_t(w.size() - skip - 1);
                w.push_back(sop1(4, reg::exec_lo, 60));
                push_vop3_cmp(w, 0xc1, reg::vcc_lo, reg::zero, 259);
                if (real_read) w.push_back(mov_v(4, 70));
                w.insert(w.end(), {0xd7420012u, 0x00020046u, 0xd75a0013u, 0x044a0246u,
                    0x7e261713u, mov_v(5, 128), mov_v(6, 242),
                    0xf800080fu, 0x06050413u, kEndpgm});
                Program p = fixture(w, false, true);
                p.stage = HwStage::PS;
                p.offline_gfx = true;
                p.col_format = 9; // SPI_SHADER_32_ABGR, full floating color export
                p.float_mode = 0xc0;
                p.top_user_dword = 1;
                p.root_layout = {{0, 0, 1, 0, 0, 0}};
                p.used.clear();
                p.ps_input_addr = 2; // perspective center I,J at v0,v1
                p.ps_in.push_back({0, 1, 2, 6, 0, 0, 0, 0});
                p.ps_cntl[6] = 1u << 19;
                Options o;
                o.force_model = int(Model::Lane);
                Container c;
                c.isg.push_back({"TEXCOORD", 0, 0, 1, 1, 2});
                return translate_program(c, p, o);
            };
            const auto interp_taint = interpolated_taint(false);
            expect(interp_taint.ok, "interpolation attribute is not a scalar demand", interp_taint.error);
            expect(!interpolated_taint(true).ok, "a real scalar read cannot be treated as interpolation metadata");
            if (interp_taint.ok) {
                const std::string path = std::string(argv[1]) + "/interp_taint.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(interp_taint.hlsl.data(), 1, interp_taint.hlsl.size(), file) == interp_taint.hlsl.size();
                    expect(fclose(file) == 0 && written, "write interpolation taint GPU fixture", path);
                } else {
                    expect(false, "open interpolation taint GPU fixture", path);
                }
            }
            // Repeated zero-guard scalar predicate construction can leave
            // an old scalar's taint in VCC. A full in-quad DPP compare
            // overwrites all of VCC before it is selected again.
            auto dpp_guard_taint = [&](unsigned mutation) {
                std::vector<uint32_t> w={mov_v(3,129),mov_v(4,128),
                    sop1(4,60,reg::exec_lo),sopc(0,0,128)};
                size_t otherwise=w.size();w.push_back(0xbf840000u);
                w.push_back(sop1(3,70,129));w.push_back(sop1(4,56,reg::neg_first));
                size_t join=w.size();w.push_back(0xbf820000u);
                w[otherwise]|=uint32_t(w.size()-otherwise-1);
                w.push_back(sop1(4,70,reg::exec_lo));w.push_back(sop1(4,56,128));
                w[join]|=uint32_t(w.size()-join-1);
                auto chain=[&](unsigned tmp,bool set){
                    w.insert(w.end(),{0x9380ff46u|(tmp<<16),0x00080000u,0xb18000ffu|(tmp<<16)});
                    push_vop3_cmp(w,0x82,reg::vcc_lo,tmp,259);
                    w.push_back(sop2(0x0b,58,reg::neg_first,128));
                    w.push_back(sop2(0x11,58,58,reg::vcc_lo));
                    w.push_back(sop2(0x0f,56,58,56));
                    w.push_back(sop2(0x0f,reg::exec_lo,56,reg::exec_lo));
                    size_t skip=w.size();w.push_back(0xbf880000u);
                    w.push_back(mov_v(4,set?242:128));
                    w[skip]|=uint32_t(w.size()-skip-1);
                    w.push_back(sop1(4,reg::exec_lo,60));
                };
                chain(19,true);
                w.push_back(sop1(4,56,mutation==2?reg::neg_first:128));
                chain(25,false);
                w.push_back(mov_v(3,242));
                w.insert(w.end(),{0x7c0806fau,mutation==1?0xf74c4e03u:0xff4c4e03u});
                auto out=select_v(5,128,242,reg::vcc_lo);w.push_back(out[0]);w.push_back(out[1]);
                if(mutation==3)w.push_back(mov_v(5,70));
                w.insert(w.end(),{mov_v(6,128),mov_v(7,242),0xf800080fu,0x07060504u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;
                p.col_format=9;p.float_mode=0xc0;p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            const auto dpp_taint=dpp_guard_taint(0);
            expect(dpp_taint.ok,"full DPP compare discharges previous predicate taint",dpp_taint.error);
            for(unsigned m=1;m<=3;++m)expect(!dpp_guard_taint(m).ok,"unsafe DPP predicate observer must refuse");
            if(dpp_taint.ok){std::ofstream f(std::filesystem::path(argv[1])/"dpp_guard_taint.auto.hlsl",std::ios::binary);
                f<<dpp_taint.hlsl;expect(bool(f),"write DPP guard fixture");}
            // Both native mask words are dead on the missing edge.
            // The lower scalar is also dead on the loaded edge, but
            // the high dword is observed through the record guard.
            auto dead_mask_pair_guard=[&](unsigned mutation){
                std::vector<uint32_t> w={mov_v(4,128),sop1(4,60,reg::exec_lo),sop1(3,36,129),sopc(0x0c,0,128)};
                size_t other=w.size();w.push_back(0xbf840000u);
                w.push_back(sop2(0,70,0,133));w.push_back(sop2(0x12,71,0,255));w.push_back(0x3f800000u);w.push_back(sop1(4,52,reg::neg_first));
                size_t join=w.size();w.push_back(0xbf820000u);w[other]|=uint32_t(w.size()-other-1);
                w.push_back(sop1(4,70,reg::exec_lo));w.push_back(sop1(4,52,mutation==1?reg::neg_first:reg::zero));
                w[join]|=uint32_t(w.size()-join-1);
                w.push_back(sopc(1,36,128));w.push_back(sop2(0x0b,64,reg::neg_first,128));
                w.push_back(sop2(0x0f,52,64,52));w.push_back(sop2(0x0f,52,52,reg::exec_lo));
                size_t skip=w.size();w.push_back(0xbf840000u);w.push_back(mov_v(4,71));w[skip]|=uint32_t(w.size()-skip-1);
                if(mutation==2)w.push_back(mov_v(4,70));
                if(mutation==3)w.push_back(mov_v(4,71));
                if(mutation==4){w.push_back(sop2(0x0f,reg::vcc_lo,70,reg::exec_lo));w.push_back(0x02080081u);}
                w.insert(w.end(),{mov_v(5,128),mov_v(6,128),mov_v(7,242),0xf800080fu,0x07060504u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();Options o;o.force_model=int(Model::Lane);
                return translate_program({},p,o);
            };
            auto pair_guard=dead_mask_pair_guard(0);expect(pair_guard.ok,"dead native mask pair / live high numerical guard",pair_guard.error);
            if(pair_guard.ok){std::ofstream f(std::filesystem::path(argv[1])/"dead_mask_pair_guard.auto.hlsl",std::ios::binary);f<<pair_guard.hlsl;expect(bool(f),"write dead pair guard");}
            for(unsigned m=1;m<=4;++m)expect(!dead_mask_pair_guard(m).ok,"dead mask pair rejects observed half or guard");
            // Both halves of a W64 mask can be spilled around independent
            // vector work in a PS. The varying predicate is later recovered
            // from the spill; a different VCC must not substitute for it.
            auto pixel_spill_gap=[&](unsigned mutation){
                std::vector<uint32_t> w;
                push_vop3_cmp(w,0x01,40,256,reg::literal);w.push_back(0x43000000u); // x < 128
                auto write=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd761005au,((128u+lane)<<9)|r});};
                auto read=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd7600000u|r,((128u+lane)<<9)|346u});};
                write(3,40);
                w.push_back(mov_v(6,240)); // independent VALU (green=0.5)
                if(mutation==1){push_vop3_cmp(w,0x01,40,256,reg::literal);w.push_back(0x42800000u);} // source clobber
                if(mutation==2)w.push_back(mov_v(9,346)); // VGPR observer
                if(mutation==3)w.push_back(0xbf820000u); // block boundary
                write(mutation==4?5:4,41);
                push_vop3_cmp(w,0x01,40,256,reg::literal);w.push_back(0x42800000u); // overwrite predicate
                read(3,40);read(4,41);
                auto sel=select_v(5,128,242,40);w.insert(w.end(),{sel[0],sel[1],mov_v(7,128),mov_v(8,242),0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);
                return translate_program({},p,o);
            };
            auto pixel_spill=pixel_spill_gap(0);
            expect(pixel_spill.ok,"pixel interleaved mask spill",pixel_spill.error);
            if(pixel_spill.ok){std::ofstream f(std::filesystem::path(argv[1])/"pixel_spill_gap.auto.hlsl",std::ios::binary);f<<pixel_spill.hlsl;expect(bool(f),"write PS spill fixture");}
            for(unsigned m=1;m<=4;++m)expect(!pixel_spill_gap(m).ok,"PS interleaved mask spill rejects unsafe gap");
            // The native low and high READLANE halves ignore EXEC.
            // Restoring a different saved EXEC between them is not an
            // observer of the destination pair or the spill register.
            auto pixel_exec_spill=[&](unsigned mutation,bool quad=false){
                std::vector<uint32_t> w;
                if(quad)w.insert(w.end(),{sop1(4,62,reg::exec_lo),sop1(0x0a,reg::exec_lo,reg::exec_lo)});
                push_vop3_cmp(w,0x01,40,256,reg::literal);w.push_back(0x43000000u);
                auto write=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd761005au,((128u+lane)<<9)|r});};
                auto read=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd7600000u|r,((128u+lane)<<9)|346u});};
                write(3,40);write(4,41);
                w.push_back(sop1(4,60,reg::exec_lo));
                push_vop3_cmp(w,0x01,40,256,reg::literal);w.push_back(0x42800000u);
                w.push_back(sop2(0x0f,reg::exec_lo,reg::exec_lo,40));
                read(3,40);
                if(mutation==3)w.push_back(0xbf820000u);
                w.push_back(sop1(4,reg::exec_lo,mutation==1?40:60));
                if(mutation==2)write(4,61);
                read(mutation==4?5:4,41);
                if(quad)w.push_back(sop1(4,reg::exec_lo,62));
                auto sel=select_v(5,128,242,40);w.insert(w.end(),{sel[0],sel[1],mov_v(6,240),mov_v(7,128),mov_v(8,242),0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            auto exec_spill=pixel_exec_spill(0);expect(exec_spill.ok,"pixel spill pair across independent EXEC restore",exec_spill.error);
            if(exec_spill.ok){std::ofstream f(std::filesystem::path(argv[1])/"pixel_exec_spill.auto.hlsl",std::ios::binary);f<<exec_spill.hlsl;expect(bool(f),"write EXEC spill fixture");}
            for(unsigned m=1;m<=4;++m)expect(!pixel_exec_spill(m).ok,"EXEC spill rejects unsafe restore gap");
            auto quad_exec_spill=pixel_exec_spill(0,true);expect(quad_exec_spill.ok,"quad spill pair across independent EXEC restore",quad_exec_spill.error);
            if(quad_exec_spill.ok){std::ofstream f(std::filesystem::path(argv[1])/"pixel_exec_spill_quad.auto.hlsl",std::ios::binary);f<<quad_exec_spill.hlsl;expect(bool(f),"write quad EXEC spill fixture");}
            for(unsigned m=1;m<=4;++m)expect(!pixel_exec_spill(m,true).ok,"quad EXEC spill rejects unsafe restore gap");
            // Two pairs restored in low-A, low-B, high-A, high-B order.
            // Both delayed high words must remain scheduled, independently.
            auto pixel_read_spills=[&](unsigned mutation){
                std::vector<uint32_t> w;
                auto cmp=[&](unsigned r,uint32_t x){push_vop3_cmp(w,0x01,r,256,reg::literal);w.push_back(x);};
                auto write=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd761005au,((128u+lane)<<9)|r});};
                auto read=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd7600000u|r,((128u+lane)<<9)|346u});};
                cmp(40,0x43000000u);cmp(42,0x42800000u);write(3,40);write(4,41);write(5,42);write(6,43);
                cmp(40,0x42000000u);cmp(42,0x41800000u);
                read(3,40);read(mutation==2?4:5,mutation==1?41:42);
                if(mutation==3)w.push_back(0xbf820000u);
                if(mutation==4)write(4,43);
                read(4,41);read(6,43);
                auto a=select_v(5,128,242,40),b=select_v(6,128,242,42);w.insert(w.end(),{a[0],a[1],b[0],b[1],mov_v(7,128),mov_v(8,242),0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            auto read_spills=pixel_read_spills(0);expect(read_spills.ok,"interleaved independent pixel restores",read_spills.error);
            if(read_spills.ok){std::ofstream f(std::filesystem::path(argv[1])/"pixel_read_spills.auto.hlsl",std::ios::binary);f<<read_spills.hlsl;expect(bool(f),"write interleaved READLANE fixture");}
            for(unsigned m=1;m<=4;++m)expect(!pixel_read_spills(m).ok,"independent pixel restore rejects unsafe overlap");
            // High-first native READLANE pairs with independent crossed
            // restores, both source cells and both destination words proved.
            auto pixel_reverse_spills=[&](unsigned mutation,bool quad=false){
                std::vector<uint32_t> w;
                if(quad)w.insert(w.end(),{sop1(4,62,reg::exec_lo),sop1(0x0a,reg::exec_lo,reg::exec_lo)});
                auto cmp=[&](unsigned r,uint32_t x){push_vop3_cmp(w,0x01,r,256,reg::literal);w.push_back(x);};
                auto write=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd761005au,((128u+lane)<<9)|r});};
                auto read=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd7600000u|r,((128u+lane)<<9)|346u});};
                cmp(40,0x43000000u);cmp(42,0x42800000u);write(3,40);write(4,41);write(5,42);write(6,43);
                cmp(40,0x42000000u);cmp(42,0x41800000u);
                read(4,41);read(mutation==2?3:6,mutation==1?40:43);
                if(mutation==3)w.push_back(0xbf820000u);
                if(mutation==4)write(3,43);
                if(mutation==5)w.push_back(mov_v(9,40));
                read(3,40);read(5,42);
                if(quad)w.push_back(sop1(4,reg::exec_lo,62));
                auto a=select_v(5,128,242,40),b=select_v(6,128,242,42);w.insert(w.end(),{a[0],a[1],b[0],b[1],mov_v(7,128),mov_v(8,242),0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            for(bool quad:{false,true}){
                auto r=pixel_reverse_spills(0,quad);expect(r.ok,"high-first pixel restore pairs",r.error);
                if(r.ok){std::ofstream f(std::filesystem::path(argv[1])/(quad?"pixel_reverse_spills_quad.auto.hlsl":"pixel_reverse_spills.auto.hlsl"),std::ios::binary);f<<r.hlsl;expect(bool(f),"write high-first restore fixture");}
                for(unsigned m=1;m<=5;++m){auto bad=pixel_reverse_spills(m,quad);expect(!bad.ok,("high-first restore mutation "+std::to_string(m)).c_str(),bad.error);}
            }
            // The missing scalar definition is guarded after a loop.
            // A native backedge does not by itself observe the old word;
            // the finite abstract entry must include all loop arrivals.
            auto pixel_guard_loop=[&](unsigned mutation){
                std::vector<uint32_t> w={sopc(0,0,128)};
                size_t to_else=w.size();w.push_back(0xbf840000u);
                w.insert(w.end(),{sop1(3,40,reg::literal),0x3f800000u,sop1(3,20,129)});
                size_t to_join=w.size();w.push_back(0xbf820000u);
                w[to_else]|=uint32_t(w.size()-to_else-1);w.push_back(sop1(3,20,128));
                w[to_join]|=uint32_t(w.size()-to_join-1);
                w.push_back(sop1(3,10,130));w.push_back(mov_v(6,128));
                size_t head=w.size();w.push_back(0x060c0cf0u); // v6 += 0.5
                if(mutation==1)w.push_back(mov_v(9,40));
                if(mutation==2)w.push_back(sop1(3,20,129));
                // The first loop visit cannot observe s40 (counter=2).
                // A later backedge weakens that fact; it may read s40.
                if(mutation==4){
                    w.push_back(sopc(0,10,129));size_t no_read=w.size();w.push_back(0xbf840000u);
                    w.push_back(mov_v(9,40));w[no_read]|=uint32_t(w.size()-no_read-1);
                }
                w.insert(w.end(),{sop2(1,10,10,129),sopc(1,10,128)});
                w.push_back(0xbf850000u|uint16_t(head-w.size()-1));
                w.push_back(mov_v(5,128));w.push_back(sopc(0,20,128));
                size_t skip=w.size();w.push_back(mutation==3?0xbf840000u:0xbf850000u);
                w.push_back(mov_v(5,40));w[skip]|=uint32_t(w.size()-skip-1);
                w.insert(w.end(),{mov_v(7,128),mov_v(8,242),0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            auto loop_guard=pixel_guard_loop(0);expect(loop_guard.ok,"isolated scalar validity through a native loop",loop_guard.error);
            if(loop_guard.ok){std::ofstream f(std::filesystem::path(argv[1])/"pixel_guard_loop.auto.hlsl",std::ios::binary);f<<loop_guard.hlsl;expect(bool(f),"write guarded loop fixture");}
            for(unsigned m=1;m<=4;++m){auto r=pixel_guard_loop(m);expect(!r.ok,("loop guard mutation "+std::to_string(m)).c_str(),r.error);}
            // W64 pixel SALU can transfer a complete mask by its
            // individually scheduled high/low words. The old mask's
            // orphan word is dead, its neighbor is an exact number.
            auto pixel_mask_permutation=[&](unsigned mutation,bool low_first){
                std::vector<uint32_t> w={sop1(3,12,240),sop1(3,13,240),mov_v(5,128),mov_v(6,128),mov_v(7,128),mov_v(8,242)};
                push_vop3_cmp(w,0x01,40,256,reg::literal);w.push_back(0x42800000u);
                unsigned from=low_first?41:40,to=low_first?13:12;
                w.push_back(sop1(3,low_first?12:13,mutation==6?from:low_first?40:41));
                w.push_back(sop2(0x12,from,from,to));
                w.push_back(mov_v(10,129));
                if(mutation==1)w.push_back(mov_v(10,from));
                if(mutation==2)w.push_back(sopc(0,from,128));
                w.push_back(sop2(0x12,to,from,to));
                if(mutation!=3)w.push_back(sop2(0x12,from,from,to));
                if(mutation==4)w.push_back(mov_v(10,low_first?40:41));
                if(mutation==5)w.push_back(0xbf840001u);
                w.push_back(mov_v(6,from));
                w.push_back(sop1(4,40,reg::zero));
                auto a=select_v(5,128,242,12);w.insert(w.end(),{a[0],a[1],0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=0;p.root_layout.clear();p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            for(bool low_first:{false,true}){
                auto r=pixel_mask_permutation(0,low_first);expect(r.ok,"pixel exact mask permutation",r.error);
                if(r.ok){std::ofstream f(std::filesystem::path(argv[1])/(low_first?"pixel_perm_low.auto.hlsl":"pixel_perm_high.auto.hlsl"),std::ios::binary);f<<r.hlsl;expect(bool(f),"write pixel permutation fixture");}
                for(unsigned m=1;m<=6;++m){auto bad=pixel_mask_permutation(m,low_first);expect(!bad.ok,("pixel permutation mutation "+std::to_string(m)).c_str(),bad.error);}
            }
            // Independent scalar OR and vector compare between the
            // halves of a native full-mask spill. Neither is reordered.
            auto pixel_logic_spill=[&](unsigned mutation){
                std::vector<uint32_t> w;
                auto cmp=[&](unsigned r,uint32_t x){push_vop3_cmp(w,0x01,r,256,reg::literal);w.push_back(x);};
                auto write=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd761005au,((128u+lane)<<9)|r});};
                auto read=[&](unsigned lane,unsigned r){w.insert(w.end(),{0xd7600000u|r,((128u+lane)<<9)|346u});};
                cmp(40,0x42800000u);cmp(44,0x42000000u);cmp(46,0x43000000u);
                write(3,40);
                w.push_back(sop2(0x11,mutation==1?40:44,mutation==2?40:44,46));
                cmp(48,0x42c00000u);
                if(mutation==4)w.push_back(0xbf820000u);
                if(mutation==5)w.push_back(sop1(3,50,reg::scc));
                if(mutation==6)w.push_back(mov_v(90,128));
                write(mutation==3?5:4,41);
                cmp(40,0x41800000u);read(3,40);read(4,41);
                auto a=select_v(5,128,242,40),b=select_v(6,128,240,44);
                w.insert(w.end(),{a[0],a[1],b[0],b[1],mov_v(7,128),mov_v(8,242),0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=0;p.root_layout.clear();p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            auto logic_spill=pixel_logic_spill(0);expect(logic_spill.ok,"pixel independent scalar-OR spill gap",logic_spill.error);
            if(logic_spill.ok){std::ofstream f(std::filesystem::path(argv[1])/"pixel_logic_spill.auto.hlsl",std::ios::binary);f<<logic_spill.hlsl;expect(bool(f),"write scalar logic spill fixture");}
            for(unsigned m=1;m<=6;++m){auto bad=pixel_logic_spill(m);expect(!bad.ok,("scalar logic spill mutation "+std::to_string(m)).c_str(),bad.error);}
            // Two guarded record uses: a stale view on the first skipped
            // arm must not survive the second arm that overwrites it. At
            // the second join, the only edge still tainted has guard zero.
            auto isolated_read = [&](bool bad_guard) {
                std::vector<uint32_t> w = {mov_v(4, 128), mov_v(5, 128),
                    sopc(0, 0, 128)};
                auto branch = [&] { w.push_back(0); return w.size() - 1; };
                auto link = [&](uint32_t op, size_t at) {
                    w[at] = 0xbf800000u | (op << 16) | uint32_t(w.size() - at - 1);
                };
                const size_t first_else = branch();
                w.push_back(sop1(3, 40, 242));
                w.push_back(sop1(4, 58, reg::neg_first));
                const size_t first_join = branch();
                link(4, first_else);
                w.push_back(sop1(4, 40, reg::exec_lo));
                w.push_back(sop1(4, 58, reg::zero));
                link(2, first_join);
                w.push_back(sop2(0x0f, 58, 58, reg::exec_lo));
                const size_t first_skip = branch();
                w.push_back(mov_v(4, 40));
                link(4, first_skip);
                w.push_back(sopc(0, 0, 129));
                const size_t second_else = branch();
                w.insert(w.end(), {sop1(3, 40, reg::literal), 0x40000000u});
                w.push_back(sop1(4, 58, reg::neg_first));
                const size_t second_join = branch();
                link(4, second_else);
                w.push_back(sop1(4, 58, bad_guard ? reg::neg_first : reg::zero));
                link(2, second_join);
                w.push_back(sop2(0x0f, 58, 58, reg::exec_lo));
                const size_t second_skip = branch();
                w.push_back(mov_v(5, 40));
                link(4, second_skip);
                w.insert(w.end(), {mov_v(6, 128), mov_v(7, 242),
                    0xf800080fu, 0x07060504u, kEndpgm});
                Program p = fixture(w, false, true);
                p.stage = HwStage::PS;
                p.float_mode = 0xc0;
                p.top_user_dword = 1;
                p.root_layout = {{0, 0, 1, 0, 0, 0}};
                p.used.clear();
                Options o;
                o.force_model = int(Model::Lane);
                return translate_program({}, p, o);
            };
            const auto isolated = isolated_read(false);
            expect(isolated.ok, "a candidate-specific proof discards the redefined branch", isolated.error);
            expect(!isolated_read(true).ok, "a nonzero guard on the stale branch remains an undefined read");
            if (isolated.ok) {
                const std::string path = std::string(argv[1]) + "/isolated_read.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(isolated.hlsl.data(), 1, isolated.hlsl.size(), file) == isolated.hlsl.size();
                    expect(fclose(file) == 0 && written, "write isolated candidate GPU fixture", path);
                } else {
                    expect(false, "open isolated candidate GPU fixture", path);
                }
            }
            for (auto [defect, name] : {
                     std::pair{GuardDefect::Nonuniform, "guarded read refuses a nonuniform mask"},
                     std::pair{GuardDefect::VccWrite, "guarded read refuses a VCC rewrite"},
                     std::pair{GuardDefect::ExecWrite, "guarded read refuses an implicit EXEC rewrite"},
                     std::pair{GuardDefect::BackEdge, "guarded read refuses a mask changed on a back edge"},
                     std::pair{GuardDefect::Join, "guarded read refuses a join of zero and nonzero masks"}}) {
                const auto words = guarded_program(GuardedRead::Table, defect);
                refuse_guard(name, fixture(words, false, true));
            }
            // A comparison can be recomputed after SCC is overwritten. The false
            // arm stores its own result without reading the other arm's SGPR.
            auto repeated_comparison = [&](bool table, bool rewrite, bool invert, bool split = false, bool popcount = false) {
                std::vector<uint32_t> w;
                auto branch = [&] { w.push_back(0); return w.size() - 1; };
                auto link = [&](uint32_t op, size_t at) {
                    w[at] = 0xbf800000u | (op << 16) | uint32_t(w.size() - at - 1);
                };
                push_sload4(w, 0, 4);
                w.insert(w.end(), {sop2(0x1e, 22, 10, 134), (0x25u << 25) | 22u});
                w.push_back(sopc(0x0a, 10, 130)); // group.x < 2
                const size_t to_else = branch();
                const size_t getpc = w.size();
                w.push_back(table ? sop1(0x1f, 40, 0) : sop1(3, 40, 7));
                const size_t to_join = branch();
                link(4, to_else);
                if (split) {
                    w.push_back(sop1(3, 40, 7));
                    w.push_back(sop1(3, 41, 8));
                } else {
                    w.push_back(table ? sop1(4, 40, 0) : sop1(3, 40, 0));
                }
                link(2, to_join);
                w.push_back(sopc(0, 8, 128)); // overwrite SCC
                if (rewrite) w.push_back(sop1(3, 10, 128));
                w.push_back(sopc(0x0a, 10, 130));
                const size_t to_other_store = branch();
                size_t table_offset = 0;
                if (table) {
                    w.push_back(0xf40c0c14u); // s_load_dwordx8 s[48:55], s[40:41], immediate
                    table_offset = branch();
                }
                w.push_back(mov_v(1, table ? 48u : 40u));
                const size_t to_store = branch();
                link(invert ? 5 : 4, to_other_store);
                w.push_back(mov_v(1, split ? 40u : 177u)); // other definition, or 49
                link(2, to_store);
                if (popcount) {
                    // (translator 109) a cross-lane operation after the proven read: s_bcnt1_i32_b64 s30, exec; v1 += s30
                    w.push_back(sop1(0x10, 30, reg::exec_lo));
                    w.push_back((0x25u << 25) | (1u << 17) | (1u << 9) | 30u);
                }
                w.insert(w.end(), {0xe0702000u, 0x80000100u, kEndpgm});
                if (table) {
                    w[table_offset] = (125u << 25) | uint32_t((w.size() - getpc - 1) * 4);
                    w.insert(w.end(), {0x1234abcd, 1, 2, 3, 4, 5, 6, 7});
                }
                return w;
            };
            for (bool table : {false, true}) {
                const auto words = repeated_comparison(table, false, false);
                emit(table ? "pathsens_table" : "pathsens_number", words, int(Model::Lane));
                emit(table ? "pathsens_table_wave" : "pathsens_number_wave", words, int(Model::Wave));
                for (bool rewrite : {false, true})
                    for (Model model : {Model::Lane, Model::Wave}) {
                        const auto bad = repeated_comparison(table, rewrite, !rewrite);
                        Options options;
                        options.force_model = int(model);
                        const Translation t = translate_program({}, fixture(bad, false, true), options);
                        expect(!t.ok && t.error.find("different things on different paths") != std::string::npos,
                               rewrite ? "rewritten comparison operand refuses the reachable read" :
                                         "inverted repeated comparison refuses the reachable read",
                               t.ok ? "translated" : t.error);
                    }
            }
            {
                // (translator 109) the lane model's proof passes the path conflict and then meets a population count of
                // EXEC (cross-lane): the program goes to the wave model, whose proof passes it too (lower_program).
                // Before 109 the lane model's first refusal was the verdict and the wave model was never tried.
                const auto words = repeated_comparison(false, false, false, false, true);
                Options lane;
                lane.force_model = int(Model::Lane);
                const Translation t = translate_program({}, fixture(words, false, true), lane);
                expect(!t.ok && t.error.find("population count") != std::string::npos,
                       "the lane model names the cross-lane operation its proof reached", t.ok ? "translated" : t.error);
                Options automatic;
                const Translation a = translate_program({}, fixture(words, false, true), automatic);
                expect(a.ok && a.refl.model != Model::Lane, "a proven path read before a cross-lane operation runs in the wave IR",
                       a.ok ? model_name(a.refl.model) : a.error);
                // (AUDIT-fable M1 of gbcull) ... in a per-lane form only: lower_program marks the retry's verdict, and a
                // forced wave model that is not the caller's explicit choice (DXC's retry of a refused paired result) is
                // refused by name instead of the software wave model (GPU time per dispatch not measured)
                expect(a.ok && (a.refl.model == Model::Paired || a.refl.model == Model::Hybrid),
                       "a lane retry's cross-lane verdict ends in a per-lane form", a.ok ? model_name(a.refl.model) : a.error);
                {
                    ir::Function f;
                    size_t n = 0;
                    std::string err;
                    bool nw = false, rv = false;
                    const bool ok = lower_program(fixture(words, false, true), false, f, n, err, nw, nullptr, nullptr, false, &rv);
                    expect(!ok && nw && rv, "lower_program marks a cross-lane verdict a retry reached", ok ? "translated" : err);
                    rv = true;
                    const bool plain = lower_program(fixture(repeated_comparison(false, false, false), false, true), false, f, n,
                                                     err, nw, nullptr, nullptr, false, &rv);
                    expect(plain && !rv, "a lane retry that translates is not a cross-lane verdict", err);
                }
                Options retry;
                retry.force_model = int(Model::Wave);
                const Translation r = translate_program({}, fixture(words, false, true), retry, true);
                expect(!r.ok && r.error.find("translator 109 path proof") != std::string::npos,
                       "a path-proof program stays out of the software wave model", r.ok ? "translated" : r.error);
                emit("pathsens_popcount", words, -1);
                emit("pathsens_popcount_wave", words, int(Model::Wave));
                const auto bad = repeated_comparison(false, false, true, false, true);
                const Translation b = translate_program({}, fixture(bad, false, true), automatic);
                expect(!b.ok && b.error.find("different things on different paths") != std::string::npos,
                       "inverted comparison before a cross-lane operation refuses the reachable read", b.ok ? "translated" : b.error);
            }
            const auto split = repeated_comparison(true, false, false, true);
            emit("pathsens_split", split, int(Model::Lane));
            emit("pathsens_split_wave", split, int(Model::Wave));
            const auto split_rewrite = repeated_comparison(true, true, false, true);
            refuse_guard("split views expire when the comparison operand is written", fixture(split_rewrite, false, true));
            // On the arm without the record, the zero guard absorbs both the
            // uniform and per-lane uses of its field before EXEC can see them.
            auto masked_comparison = [&](bool zero_guard) {
                std::vector<uint32_t> w;
                auto link = [&](size_t at, uint32_t op) {
                    w[at] = 0xbf800000u | (op << 16) | uint32_t(w.size() - at - 1);
                };
                push_sload4(w, 0, 4);
                w.insert(w.end(), {sopc(0x0a, 10, 130), 0});
                const size_t to_else = w.size() - 1;
                w.insert(w.end(), {sop1(3, 40, 7), sop1(4, 42, 193), 0});
                const size_t to_join = w.size() - 1;
                link(to_else, 4);
                w.insert(w.end(), {sop1(3, 40, 0), sop1(4, 42, zero_guard ? 128u : 193u)});
                link(to_join, 2);
                w.insert(w.end(), {
                    sop2(0x27, 44, 40, 255), 0x00080000u, // extract the low byte
                    0xb1ac00ffu,                         // s_cmpk_eq_i32 s44, 255
                    0x7d04002cu,                         // v_cmp_eq_i32 vcc, s44, v0
                    sop2(0x0b, 46, 193, 128),            // expand SCC to a mask
                    sop2(0x11, 46, 46, reg::vcc_lo),
                    sop2(0x0f, 46, 46, 42),
                    sop2(0x0f, reg::exec_lo, 46, reg::exec_lo),
                    0
                });
                const size_t to_end = w.size() - 1;
                w.insert(w.end(), {mov_v(1, 40), sop2(0x1e, 22, 10, 134), (0x25u << 25) | 22u,
                                   0xe0702000u, 0x80000100u});
                link(to_end, 8);
                w.push_back(kEndpgm);
                return w;
            };
            emit("pathsens_masked_field", masked_comparison(true), int(Model::Lane));
            emit("pathsens_masked_field_wave", masked_comparison(true), int(Model::Wave));
            const auto no_zero = masked_comparison(false);
            refuse_guard("ungated cast of a record field is refused", fixture(no_zero, false, true));
            // The same load instruction has two valid PC-relative addresses.
            // It needs two lowered copies. A getpc inside the copied block must
            // still use its original address in both copies.
            auto duplicated_load = [&](bool invalid_pointer) {
                std::vector<uint32_t> w;
                auto link = [&](size_t at, uint32_t op) {
                    w[at] = 0xbf800000u | (op << 16) | uint32_t(w.size() - at - 1);
                };
                push_sload4(w, 0, 4);
                w.insert(w.end(), {sopc(0x0a, 10, 130), 0});
                const size_t to_else = w.size() - 1;
                const size_t first_pc = w.size();
                w.insert(w.end(), {sop1(0x1f, 40, 0), 0});
                const size_t to_join = w.size() - 1;
                link(to_else, 4);
                const size_t second_pc = w.size();
                w.push_back(invalid_pointer ? sop1(4, 40, 0) : sop1(0x1f, 40, 0));
                link(to_join, 2);
                w.insert(w.end(), {0xf4000c14u, 0}); // s_load_dword s48, s[40:41], offset
                const size_t copy_pc = w.size();
                w.insert(w.end(), {sop1(0x1f, 44, 0), 0xf4000c56u, 0});
                w.insert(w.end(), {mov_v(1, 48), (0x25u << 25) | (1u << 17) | (1u << 9) | 49u,
                                   sop2(0x1e, 22, 10, 134), (0x25u << 25) | 22u,
                                   0xe0702000u, 0x80000100u, kEndpgm});
                const size_t data = w.size();
                w[first_pc + 4] = (125u << 25) | uint32_t((data - first_pc - 1) * 4);
                w[copy_pc + 2] = (125u << 25) | uint32_t((data + 2 - copy_pc - 1) * 4);
                expect(second_pc == first_pc + 2, "duplicated load table records are two dwords apart");
                w.insert(w.end(), {0x1234abcdu, 0u, 0x4567def0u});
                return w;
            };
            emit("pathsens_duplicate", duplicated_load(false), int(Model::Lane));
            emit("pathsens_duplicate_wave", duplicated_load(false), int(Model::Wave));
            const auto invalid_pointer = duplicated_load(true);
            refuse_guard("duplicated load still refuses an invalid predecessor", fixture(invalid_pointer, false, true));
            // A guarded record also supplies the half operands in a six-target pixel shader.
            // Root constant zero takes the arm whose s[40:41] was never a program address.
            std::vector<uint32_t> mrt = {
                sopc(0, 0, 128), 0xbf850003u,                  // if (k0 == 0) goto the other arm
                sop1(0x1f, 40, 0), sop1(4, reg::vcc_lo, 193),  // getpc; VCC = -1
                0xbf820002u,
                0xbf800000u, sop1(4, reg::vcc_lo, 128),         // no record address; VCC = 0
                mov_v(4, reg::literal), 0x3f400000u,            // skipped depth = 0.75
                0xbf860008u,                                  // VCC == 0 skips the guarded load and median
                0xf40c0c14u, 0u,                               // s_load_dwordx8 s[48:55], s[40:41], record offset
                mov_v(5, 48), mov_v(6, 49), mov_v(7, 50),
                0xd7570008u, (263u << 18) | (262u << 9) | 261u,
                0x7e081708u,                                  // v_cvt_f32_f16 v4, v8
                mov_v(2, 128), mov_v(3, 242),                  // zero and 1.0 float
            };
            for (unsigned rt = 0; rt < 6; ++rt) {
                const float green = float(rt) * 0.125f;
                uint32_t bits;
                memcpy(&bits, &green, sizeof bits);
                mrt.insert(mrt.end(), {mov_v(1, reg::literal), bits, 0xf800000fu | (rt << 4), 0x03020104u});
            }
            mrt.insert(mrt.end(), {0xf8000881u, 4u, kEndpgm});  // export depth with DONE
            mrt[11] = (125u << 25) | uint32_t((mrt.size() - 3) * 4);
            mrt.insert(mrt.end(), {0x3400, 0x3a00, 0x3800, 0, 0, 0, 0, 0});
            emit("guarded_mrt", mrt, int(Model::Lane), false, 0, true);
            std::vector<uint32_t> pixel_pair = {
                mov_v(0, 128), sopc(1, 0, 128), sop1(3, 93, reg::scc), // s93 = root constant != 0
                sopc(0, 0, 128), sop1(3, 55, reg::scc), sop1(3, 99, reg::scc), // opposite stale values
            };
            push_vop3_cmp(pixel_pair, 0x82, 92, 128, 256);
            pixel_pair.insert(pixel_pair.end(), {
                sop1(4, 54, 92),                                 // use high word of direct copy
                sop1(4, 98, 92),                                 // park the predicate and SCC value
                sopc(0, 0, 128), sop1(3, 93, reg::scc), sop1(3, 92, 128), // clobber the original pair
                sop1(4, 92, 98),
                sopc(1, 55, 128), sop2(0x0a, 12, 242, 128), mov_v(1, 12),
                sopc(1, 93, 128), sop2(0x0a, 13, 242, 128), mov_v(2, 13),
            });
            const auto pixel_select = select_v(3, 128, 242, 92);
            pixel_pair.insert(pixel_pair.end(), {pixel_select[0], pixel_select[1], mov_v(4, 242),
                                                   0xf800080fu, 0x04030201u, kEndpgm});
            emit("pixel_pair32", pixel_pair, int(Model::Lane), true, 0, true);
            // SNORM16 compressed colour export: both signed half words of
            // the root constant, plus the positive and negative endpoints.
            std::vector<uint32_t> snorm_export{mov_v(0, 0), mov_v(1, reg::literal), 0x80007fffu,
                0xf8000c0fu, 0x00000100u, kEndpgm};
            Program snorm_ps = fixture(snorm_export, false, true);
            snorm_ps.stage = HwStage::PS;
            snorm_ps.offline_gfx = true;
            snorm_ps.col_format = 6;
            snorm_ps.float_mode = 0xc0;
            snorm_ps.top_user_dword = 1;
            snorm_ps.root_layout = {{0, 0, 1, 0, 0, 0}};
            snorm_ps.used.clear();
            Options snorm_options;
            snorm_options.force_model = int(Model::Lane);
            auto snorm = translate_program({}, snorm_ps, snorm_options);
            expect(snorm.ok, "SNORM16 compressed colour export", snorm.error);
            if (snorm.ok) {
                std::ofstream file(std::filesystem::path(argv[1]) / "snorm_export.auto.hlsl", std::ios::binary);
                file << snorm.hlsl;
                expect(bool(file), "write SNORM16 export fixture");
            }
            // A packed temporary has no modeled high entry bits. An SDWA
            // write initializes its low half; only that half is read before
            // a full overwrite, after a temporary EXEC switch is restored.
            auto sdwa_entry = [&](bool high, bool restore, bool clobber, bool tail=false, bool late_read=false) {
                std::vector<uint32_t> w = {
                    mov_v(28, reg::literal), 0x3800u,             // half 0.5
                    mov_v(3, reg::literal), 0x40000000u,         // float 2
                    sop1(4, 14, reg::exec_lo),                  // save exact mask
                    sop1(4, reg::exec_lo, 14),
                    0x7e3602f9u, 0x0004141cu,                   // SDWA low half, preserve high
                    sop1(4, reg::exec_lo, reg::zero),
                };
                if (clobber) w.push_back(sop1(4, 14, reg::zero));
                if (restore) w.push_back(sop1(4, reg::exec_lo, 14));
                w.insert(w.end(), {0xcc200022u | (high ? 1u << 12 : 0), 0x92023703u});
                if (!tail) w.push_back(mov_v(27,128));
                else {
                    w.push_back(0xbf820000u); // new block after the final selected-half use
                    if(late_read)w.push_back(mov_v(4,256+27));
                }
                w.insert(w.end(),{mov_v(0,128),mov_v(1,128),mov_v(2,242),
                    0xf800080fu,0x02010022u,kEndpgm});
                Program p = fixture(w, false, true);
                p.stage = HwStage::PS;
                p.float_mode = 0xc0;
                p.top_user_dword = 1;
                p.root_layout = {{0, 0, 1, 0, 0, 0}};
                p.used.clear();
                Options o;
                o.force_model = int(Model::Lane);
                return translate_program({}, p, o);
            };
            auto sdwa = sdwa_entry(false, true, false);
            expect(sdwa.ok, "dead preserved half of a pixel temporary", sdwa.error);
            expect(!sdwa_entry(true, true, false).ok, "SDWA preserved high-half read requires an entry value");
            expect(!sdwa_entry(false, false, false).ok, "SDWA preserve proof requires identical EXEC");
            expect(!sdwa_entry(false, true, true).ok, "SDWA restore cannot reuse overwritten mask");
            if (sdwa.ok) {
                const std::string path = std::string(argv[1]) + "/sdwa_entry.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(sdwa.hlsl.data(), 1, sdwa.hlsl.size(), file) == sdwa.hlsl.size();
                    expect(fclose(file) == 0 && written, "write SDWA entry GPU fixture", path);
                } else {
                    expect(false, "open SDWA entry GPU fixture", path);
                }
            }
            const auto sdwa_tail=sdwa_entry(false,true,false,true);
            expect(sdwa_tail.ok,"SDWA preserved half dies without full write",sdwa_tail.error);
            expect(!sdwa_entry(true,true,false,true).ok,"tail cannot observe preserved high half");
            expect(!sdwa_entry(false,false,false,true).ok,"tail requires identical EXEC at selected-half read");
            expect(!sdwa_entry(false,true,true,true).ok,"tail rejects clobbered EXEC save");
            expect(!sdwa_entry(false,true,false,true,true).ok,"tail rejects additional full read after branch");
            if(sdwa_tail.ok){
                std::ofstream file(std::filesystem::path(argv[1])/"sdwa_tail.auto.hlsl",std::ios::binary);
                file<<sdwa_tail.hlsl;
                expect(bool(file),"write SDWA tail GPU fixture");
            }
            // A freshly allocated native packed temporary has no value in
            // its preserved low half. Every path observes only the high
            // conversion, then overwrites the entire dword at the join.
            auto sdwa_conversion=[&](unsigned mutation,bool mesh=false){
                std::vector<uint32_t> w;
                if(mesh){
                    w.insert(w.end(),{sop1(3,reg::m0,reg::literal),0x1003u,0xbf900009u,
                        0xd7650000u,(128u<<9)|reg::neg_first,0xd7660000u,(256u<<9)|reg::neg_first,
                        0x7da80083u}); // first three mesh lanes, same EXEC through the conversion
                    push_vop3_cmp(w,0xc2,40,256,129);
                }else{push_vop3_cmp(w,0x01,40,256,reg::literal);w.push_back(0x43000000u);}
                auto s=select_v(16,128,240,40);w.insert(w.end(),{s[0],s[1]});
                w.insert(w.end(),{0x7e0014f9u|(39u<<17),(6u<<16)|(2u<<11)|(5u<<8)|16u});
                w.push_back(sopc(0,mesh?8:0,128));size_t other=w.size();w.push_back(0xbf850000u);
                w.insert(w.end(),{0x7e0016f9u|(2u<<17),((mutation==1?4u:5u)<<16)|(6u<<8)|39u});
                w.insert(w.end(),{mov_v(17,reg::literal),0x100u});
                w.insert(w.end(),{(0x3eu<<25)|(0x8fu<<17)|(17u<<9)|0xf9u,(6u<<24)|(5u<<16)|(1u<<15)|(44u<<8)|39u});
                auto c=select_v(4,128,242,44);w.insert(w.end(),{c[0],c[1]});
                if(mutation==2)w.push_back(mov_v(5,256+39));
                if(mutation==4)w.push_back(sop1(4,reg::exec_lo,reg::neg_first));
                size_t join=w.size();w.push_back(0xbf820000u);w[other]|=uint32_t(w.size()-other-1);
                w.insert(w.end(),{mov_v(2,242),mov_v(4,128)});w[join]|=uint32_t(w.size()-join-1);
                w.insert(w.end(),{mov_v(16,reg::literal),0x3e800000u});
                if(mutation==3)w.push_back(0xbf820001u);
                if(mutation==5)w.insert(w.end(),{0x7e0014f9u|(39u<<17),(6u<<16)|(2u<<11)|(4u<<8)|16u});
                w.push_back(0x7e001400u|(39u<<17)|(256u+16u));
                w.push_back(0x7e001600u|(3u<<17)|(256u+39u));
                if(mesh){
                    // Position and one colour parameter on three vertices; one triangle in lane 0.
                    push_vop3_cmp(w,0xc2,40,256,129);auto x=select_v(20,241,240,40);w.insert(w.end(),{x[0],x[1]});
                    push_vop3_cmp(w,0xc2,40,256,130);auto y=select_v(21,241,240,40);w.insert(w.end(),{y[0],y[1]});
                    w.insert(w.end(),{mov_v(22,240),mov_v(23,242),mov_v(5,242),0xf80008cfu,0x17161514u,
                        0xf800020fu,0x05040302u,sop1(4,reg::exec_lo,reg::neg_first),0x7da80081u,
                        mov_v(24,reg::literal),0x00200400u,0xf8000941u,24u,kEndpgm});
                }else w.insert(w.end(),{mov_v(5,242),0xf800080fu,0x05040302u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=mesh?HwStage::MS:HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=mesh?9:1;p.root_layout={{0,0,1,0,(uint8_t)(mesh?8:0),0}};p.used.clear();p.ps_input_addr=mesh?0:1u<<8;
                Container container;
                if(mesh){p.vs_params=1;p.out_prim=2;
                    container.osg.push_back({"SV_Position",0,1,3,0,0xf});
                    container.osg.push_back({"XLP",0,0,3,1,0xf});}
                Options o;o.force_model=int(Model::Lane);return translate_program(container,p,o);
            };
            auto conversion=sdwa_conversion(0);
            expect(conversion.ok,"SDWA conversion leaves only unobserved preserved bits",conversion.error);
            if(conversion.ok){std::ofstream f(std::filesystem::path(argv[1])/"sdwa_conversion.auto.hlsl",std::ios::binary);f<<conversion.hlsl;expect(bool(f),"write SDWA conversion fixture");}
            for(unsigned m=1;m<=5;++m)expect(!sdwa_conversion(m).ok,"SDWA conversion rejects unsafe preserved half");
            auto mesh_conversion=sdwa_conversion(0,true);
            expect(mesh_conversion.ok,"mesh SDWA conversion preserves unobserved half",mesh_conversion.error);
            if(mesh_conversion.ok){std::ofstream f(std::filesystem::path(argv[1])/"sdwa_conversion_mesh.auto.hlsl",std::ios::binary);f<<mesh_conversion.hlsl;expect(bool(f),"write mesh SDWA fixture");}
            for(unsigned m=1;m<=5;++m)expect(!sdwa_conversion(m,true).ok,"mesh SDWA conversion rejects unsafe preserved half");
            // The native word permutation keeps a complete mask in
            // s12:13, overwrites its old low word s40 with an independent
            // number, and leaves the old high word dead until overwrite.
            auto mesh_orphan_number=[&](unsigned mutation){
                std::vector<uint32_t> w={sop1(3,reg::m0,reg::literal),0x1003u,0xbf900009u,
                    0xd7650000u,(128u<<9)|reg::neg_first,0xd7660000u,(256u<<9)|reg::neg_first,0x7da80083u};
                w.insert(w.end(),{sop1(3,14,reg::literal),0x3e800000u});
                push_vop3_cmp(w,0xc2,40,256,129);
                w.push_back(sop1(3,12,40));
                if(mutation==3)w.push_back(mov_v(9,12));
                if(mutation==5)w.push_back(0xbf820000u);
                w.push_back(sop1(3,40,14));
                if(mutation==4)w.push_back(sop1(3,41,128));
                w.push_back(sop1(3,13,41));
                if(mutation==1)w.push_back(mov_v(4,41));
                auto red=select_v(2,128,242,mutation==2?40:12);w.insert(w.end(),{red[0],red[1],mov_v(3,40),mov_v(4,128),mov_v(5,242)});
                push_vop3_cmp(w,0xc2,40,256,129);auto x=select_v(20,241,240,40);w.insert(w.end(),{x[0],x[1]});
                push_vop3_cmp(w,0xc2,40,256,130);auto y=select_v(21,241,240,40);w.insert(w.end(),{y[0],y[1]});
                w.insert(w.end(),{mov_v(22,240),mov_v(23,242),0xf80008cfu,0x17161514u,0xf800020fu,0x05040302u,
                    sop1(4,reg::exec_lo,reg::neg_first),0x7da80081u,mov_v(24,reg::literal),0x00200400u,0xf8000941u,24u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::MS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=9;p.root_layout={{0,0,1,0,8,0}};p.used.clear();p.vs_params=1;p.out_prim=2;
                Container c;c.osg.push_back({"SV_Position",0,1,3,0,0xf});c.osg.push_back({"XLP",0,0,3,1,0xf});
                Options o;o.force_model=int(Model::Lane);return translate_program(c,p,o);
            };
            auto orphan_number=mesh_orphan_number(0);expect(orphan_number.ok,"mesh dead mask half beside independent number",orphan_number.error);
            if(orphan_number.ok){std::ofstream f(std::filesystem::path(argv[1])/"mesh_orphan_number.auto.hlsl",std::ios::binary);f<<orphan_number.hlsl;expect(bool(f),"write independent orphan mesh fixture");}
            for(unsigned m=1;m<=5;++m){auto r=mesh_orphan_number(m);expect(!r.ok,("independent orphan mutation "+std::to_string(m)).c_str(),r.error);}
            // Two native W64 waves: a group-uniform bound initializes
            // primitive indices, wave zero publishes a no-larger output
            // count, and the sibling wave reads it after the LDS barrier.
            auto mesh_guarded_primitive=[&](unsigned mutation,bool numeric_join=false){
                std::vector<uint32_t> w;
                auto br=[&](uint32_t op){size_t p=w.size();w.push_back(op);return p;};
                auto to=[&](size_t p,size_t k){w[p]|=uint32_t(k-p-1)&0xffffu;};
                auto readfirst=[&](unsigned s,unsigned v){w.push_back(0x7e000400u|(s<<17)|(256u+v));};
                auto dswrite=[&](unsigned addr,unsigned value,unsigned off){w.insert(w.end(),{0xd8340000u|off,(value<<8)|addr});};
                auto dsread=[&](unsigned dst,unsigned addr,unsigned off){w.insert(w.end(),{0xd8d80000u|off,(dst<<24)|addr});};
                w.insert(w.end(),{sop1(4,reg::exec_lo,mutation==9?130:129),sop1(4,8,reg::exec_lo),
                    sop2(0x0e,10,3,reg::literal),0x0f000000u});
                size_t start_other=br(0xbf850000u);
                w.push_back((0x16u<<25)|(5u<<17)|(5u<<9)|135u); // v5 = group input >> 7
                w.push_back(mov_v(30,128));dswrite(30,5,8);
                w.insert(w.end(),{0xbfa3ffe3u,0xbf8a0000u});size_t start_join=br(0xbf820000u);
                to(start_other,w.size());w.insert(w.end(),{0xbf8a0000u,mov_v(30,128)});dsread(5,30,8);
                to(start_join,w.size());
                w.insert(w.end(),{sop1(4,reg::exec_lo,reg::neg_first),
                    sop2(0x27,22,3,reg::literal),0x00040018u,sop2(0x1e,28,22,134),
                    0xd7650000u,(28u<<9)|reg::neg_first,0xd7660000u,(256u<<9)|reg::neg_first,
                    mutation==8?0xbf8cff7fu:0xbf8cc07fu});readfirst(18,5);
                w.push_back(mutation==1?sop2(1,20,192,22):sop2(0x10,20,18,192)); // 64 + group input, not wave number
                w.insert(w.end(),{sop2(0x27,30,20,reg::literal),0x00070000u,sop2(0,30,30,129),
                    sop1(3,38,131),sopc(0,38,128),mutation==2?sop2(0,39,30,129):sop2(0x0a,39,128,30)});
                // Scalar record missing on one whole-wave path; its
                // stale native word is not a host number on that path.
                w.push_back(sopc(numeric_join?12:0,4,128));size_t missing=br(0xbf840000u);
                w.insert(w.end(),{sop1(3,64,240),sop1(3,65,128),sop1(4,reg::vcc_lo,reg::neg_first)});
                size_t after_record=br(0xbf820000u);to(missing,w.size());
                w.push_back(sop1(4,reg::vcc_lo,reg::zero));
                to(after_record,w.size());
                if(numeric_join){
                    // A second independent root condition overwrites
                    // the first partial number on one path. Both
                    // incoming views are Data; the old partial path
                    // has zero lanes in the new ordinary guard.
                    w.push_back(sopc(12,4,129));size_t absent2=br(0xbf840000u);
                    w.insert(w.end(),{sop1(3,64,240),sop1(3,65,128),sop1(4,10,reg::neg_first)});
                    size_t join2=br(0xbf820000u);to(absent2,w.size());
                    w.push_back(sop1(4,10,mutation==10?reg::neg_first:reg::zero));to(join2,w.size());
                }
                w.insert(w.end(),{0xd54b0003u,(128u<<18)|(242u<<9)|64u});
                if(mutation==13)w.insert(w.end(),{mov_v(4,240),(0x1fu<<25)|(3u<<17)|(4u<<9)|242u}); // implicit destination read
                if(mutation==7)w.push_back(mov_v(2,259));
                else{auto r=select_v(2,128,259,numeric_join?10:reg::vcc_lo);w.insert(w.end(),{r[0],r[1]});}
                w.insert(w.end(),{mov_v(4,240),mov_v(6,128),mov_v(7,242)});
                push_vop3_cmp(w,0xc2,40,256,129);auto x=select_v(20,241,240,40);w.insert(w.end(),{x[0],x[1]});
                push_vop3_cmp(w,0xc2,40,256,130);auto y=select_v(21,241,240,40);w.insert(w.end(),{y[0],y[1]});
                w.insert(w.end(),{mov_v(22,240),mov_v(23,242),sop1(4,reg::exec_lo,reg::neg_first),0x7da80000u|30u});
                size_t skip_prim=br(0xbf880000u);
                // Only the sibling wave's lane zero (group index64)
                // emits the triangle. All other 64 primitives are culled,
                // so bit-exact image comparison really observes wave1.
                push_vop3_cmp(w,0xc2,40,256,192);
                w.insert(w.end(),{mov_v(24,reg::literal),0x80200400u,mov_v(25,reg::literal),0x00200400u});
                auto idx=select_v((mutation==5||numeric_join)?26:3,280,281,40);w.insert(w.end(),{idx[0],idx[1]});
                if(numeric_join)w.push_back((0x1bu<<25)|((mutation==11?27u:3u)<<17)|((mutation==12?3u:26u)<<9)|reg::neg_first);
                if(mutation==4)w.push_back(mov_v(0,128));
                to(skip_prim,w.size());w.insert(w.end(),{0xbf8a0000u,sopc(0,22,128)});
                size_t final_other=br(0xbf840000u);
                w.push_back(sop1(4,reg::exec_lo,8));size_t no_write=br(0xbf880000u);
                w.insert(w.end(),{mov_v(10,mutation==3?20:39),mov_v(11,128),mov_v(17,38)});
                dswrite(11,10,0);dswrite(11,17,4);
                if(mutation==6)dswrite(11,17,0);
                to(no_write,w.size());w.insert(w.end(),{sop1(4,reg::exec_lo,reg::neg_first),0xbfa3ffe3u,0xbf8a0000u,
                    sop2(0x1e,8,39,140),sop2(0x10,reg::m0,8,38),0xbf900009u});
                size_t final_join=br(0xbf820000u);to(final_other,w.size());
                w.insert(w.end(),{0xbf8a0000u,sop1(4,reg::exec_lo,8)});size_t no_read=br(0xbf880000u);
                w.push_back(mov_v(10,128));dsread(11,10,0);dsread(10,10,4);
                w.push_back(0xbf8cc17fu);readfirst(39,11);w.push_back(0xbf8cc07fu);readfirst(38,10);
                to(no_read,w.size());w.push_back(sop1(4,reg::exec_lo,reg::neg_first));to(final_join,w.size());
                w.push_back(0x7d280000u|38u);size_t no_vert=br(0xbf880000u);
                w.insert(w.end(),{0xf80008cfu,0x17161514u,0xf800020fu,0x07060402u});
                to(no_vert,w.size());w.insert(w.end(),{0xbf8cff0fu,sop1(4,reg::exec_lo,reg::neg_first),0x7d280000u|39u});
                size_t end_prim=br(0xbf880000u);w.insert(w.end(),{0xf8000941u,3u});to(end_prim,w.size());w.push_back(kEndpgm);
                Program p=fixture(w,false,true);p.stage=HwStage::MS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=5;p.root_layout={{0,0,1,0,4,0}};p.used.clear();p.vs_params=1;p.out_prim=2;
                p.lds_bytes=16;p.threads[0]=128;p.threads[1]=p.threads[2]=1;
                Container c;c.osg.push_back({"SV_Position",0,1,3,0,0xf});c.osg.push_back({"XLP",0,0,3,1,0xf});
                Options o;o.force_model=int(Model::Lane);return translate_program(c,p,o);
            };
            auto guarded_primitive=mesh_guarded_primitive(0);expect(guarded_primitive.ok,"mesh shared primitive guard proves masked FMA nonobservation",guarded_primitive.error);
            if(guarded_primitive.ok){std::ofstream f(std::filesystem::path(argv[1])/"mesh_guarded_primitive.auto.hlsl",std::ios::binary);f<<guarded_primitive.hlsl;expect(bool(f),"write shared primitive guard fixture");}
            for(unsigned m=1;m<=9;++m){auto bad=mesh_guarded_primitive(m);expect(!bad.ok,("shared primitive guard unsafe mutation "+std::to_string(m)).c_str(),bad.error);}
            auto number_join=mesh_guarded_primitive(0,true);expect(number_join.ok,"partial/full number join keeps exact ordinary guard",number_join.error);
            if(number_join.ok){std::ofstream f(std::filesystem::path(argv[1])/"mesh_guarded_number_join.auto.hlsl",std::ios::binary);f<<number_join.hlsl;expect(bool(f),"write guarded number join fixture");}
            for(unsigned m=10;m<=12;++m){auto bad=mesh_guarded_primitive(m,true);expect(!bad.ok,("partial number join unsafe mutation "+std::to_string(m)).c_str(),bad.error);}
            {auto bad=mesh_guarded_primitive(13);expect(!bad.ok,"masked FMA rejects implicit unclean MAC destination read",bad.error);}
            // Stale scalar lane-mask/data copy into a vector on rejected
            // pixels. The live output still sees the previous vector only on
            // non-rejected pixels. A mixed EXEC is derived from position X.
            auto dead_vector_copy = [&](unsigned mutation, bool pair, bool undef) {
                std::vector<uint32_t> w={mov_v(19,242),mov_v(20,240),mov_v(5,240),
                    mov_v(6,128),mov_v(7,128),mov_v(8,242),
                    sop1(4,60,reg::exec_lo),sopc(0,0,128)};
                size_t otherwise=w.size();w.push_back(0xbf840000u);
                if(!undef){
                w.push_back(sop1(3,70,129));w.push_back(sop1(3,71,130));
                size_t join=w.size();w.push_back(0xbf820000u);
                w[otherwise]|=uint32_t(w.size()-otherwise-1);
                w.push_back(sop1(4,70,reg::exec_lo));
                w[join]|=uint32_t(w.size()-join-1);
                } else {w[otherwise]|=0u;}
                push_vop3_cmp(w,0x01,reg::vcc_lo,256,reg::literal);w.push_back(0x43000000u); // x < 128
                w.push_back(sop2(0x0f,reg::exec_lo,reg::exec_lo,reg::vcc_lo));
                w.push_back(sop1(4,14,reg::zero));
                if(mutation!=1)w.push_back(sop2(0x11,14,14,reg::exec_lo));
                if(pair){w.push_back((0x35u<<26)|(0x300u<<16)|19u);w.push_back((70u<<9)|128u);}
                else w.push_back(mov_v(19,70));
                if(mutation==2)w.push_back(sop1(4,14,reg::zero));
                w.push_back(sop1(4,reg::exec_lo,60));
                if(mutation!=3)w.push_back(sop2(0x15,reg::exec_lo,reg::exec_lo,14));
                if(mutation==4){w.push_back(sopc(0,0,128));size_t skip=w.size();w.push_back(0xbf840000u);
                    w.push_back(sop1(4,reg::exec_lo,60));w[skip]|=uint32_t(w.size()-skip-1);}
                if(mutation==6){w.push_back((0x35u<<26)|(0x360u<<16)|72u);w.push_back((128u<<9)|275u);} // unpredicated cross-lane observer
                w.push_back(mov_v(5,275));
                if(pair)w.push_back(mov_v(6,276));
                w.push_back(sop1(4,reg::exec_lo,60));
                if(mutation==5)w.push_back(mov_v(5,275));
                if(mutation==7){ // v_swap has an implicit read of its destination
                    w.push_back(0x7e000000u|(19u<<17)|(0x65u<<9)|261u);
                }
                w.insert(w.end(),{0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);
                p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);
                return translate_program({},p,o);
            };
            for(bool undef:{false,true}) for(bool pair:{false,true}){
                auto result=dead_vector_copy(0,pair,undef);
                expect(result.ok,"dead descriptor vector lanes",result.error);
                for(unsigned m=1;m<=7;++m)expect(!dead_vector_copy(m,pair,undef).ok,"dead vector lane observer must refuse");
                if(result.ok){std::ofstream f(std::filesystem::path(argv[1])/(undef?(pair?"dead_vector_undef_pair.auto.hlsl":"dead_vector_undef_copy.auto.hlsl"):(pair?"dead_vector_pair.auto.hlsl":"dead_vector_copy.auto.hlsl")),std::ios::binary);
                    f<<result.hlsl;expect(bool(f),"write dead-vector-lane fixture");}
            }
            // A complete byte-to-f32 conversion in a narrower EXEC
            // defines the whole destination before the only observer.
            auto dead_byte_overwrite=[&](unsigned mutation,bool high){
                std::vector<uint32_t> w={mov_v(5,128),mov_v(6,240),mov_v(7,128),mov_v(8,242),
                    sop1(4,60,reg::exec_lo),sopc(0,0,128)};
                size_t otherwise=w.size();w.push_back(0xbf840000u);
                w.push_back(sop1(3,70,129));w.push_back(sop1(3,71,130));
                size_t join=w.size();w.push_back(0xbf820000u);w[otherwise]|=uint32_t(w.size()-otherwise-1);
                w.push_back(sop1(4,70,reg::exec_lo));w[join]|=uint32_t(w.size()-join-1);
                push_vop3_cmp(w,0x01,reg::vcc_lo,256,reg::literal);w.push_back(0x43000000u);
                w.push_back(sop2(0x0f,reg::exec_lo,60,reg::vcc_lo));w.push_back(mov_v(19,70));
                w.push_back(sop1(4,reg::exec_lo,60));
                push_vop3_cmp(w,0x01,reg::vcc_lo,256,reg::literal);w.push_back(0x42800000u);
                w.push_back(sop2(0x0f,reg::exec_lo,60,reg::vcc_lo));
                w.insert(w.end(),{sop1(3,14,reg::literal),0x00000907u});
                if(mutation!=1)w.push_back((high?0x7e002400u:0x7e002200u)|((mutation==3?20u:19u)<<17)|(mutation==4?275u:14u));
                if(mutation==2)w.push_back(sop1(4,reg::exec_lo,60));
                w.push_back(mov_v(5,275));w.push_back(sop1(4,reg::exec_lo,60));
                w.insert(w.end(),{0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            for(bool high:{false,true}){
                auto r=dead_byte_overwrite(0,high);expect(r.ok,"dead vector byte overwrite window",r.error);
                if(r.ok){std::ofstream f(std::filesystem::path(argv[1])/(high?"dead_byte1.auto.hlsl":"dead_byte0.auto.hlsl"),std::ios::binary);f<<r.hlsl;expect(bool(f),"write byte overwrite fixture");}
                for(unsigned m=1;m<=4;++m){auto bad=dead_byte_overwrite(m,high);expect(!bad.ok,("byte overwrite unsafe mutation "+std::to_string(m)).c_str(),bad.error);}
            }
            // Opposite half writes, same destination and EXEC, make
            // the old projected/conflicting dword unobservable.
            auto dead_mixed_pair=[&](unsigned mutation){
                std::vector<uint32_t> w={mov_v(5,128),mov_v(6,240),mov_v(7,128),mov_v(8,242),
                    sop1(4,60,reg::exec_lo),sopc(0,0,128)};
                size_t otherwise=w.size();w.push_back(0xbf840000u);
                w.push_back(sop1(3,70,129));w.push_back(sop1(3,71,130));
                size_t join=w.size();w.push_back(0xbf820000u);w[otherwise]|=uint32_t(w.size()-otherwise-1);
                w.push_back(sop1(4,70,reg::exec_lo));w[join]|=uint32_t(w.size()-join-1);
                push_vop3_cmp(w,0x01,reg::vcc_lo,256,reg::literal);w.push_back(0x43000000u);
                w.push_back(sop2(0x0f,reg::exec_lo,60,reg::vcc_lo));w.push_back(mov_v(19,70));
                w.push_back(sop1(4,reg::exec_lo,60));
                push_vop3_cmp(w,0x01,reg::vcc_lo,256,reg::literal);w.push_back(0x42800000u);
                w.push_back(sop2(0x0f,reg::exec_lo,60,reg::vcc_lo));
                w.insert(w.end(),{0xcc214013u,0x82000000u|(242u<<9)|240u});
                if(mutation==4)w.push_back(mov_v(9,275));
                if(mutation==6)w.push_back(0xbf820000u);
                if(mutation!=1)w.insert(w.end(),{0xcc224000u|(mutation==2?20u:19u),0x82000000u|((mutation==3?275u:240u)<<9)|240u});
                if(mutation==5)w.push_back(sop1(4,reg::exec_lo,60));
                w.push_back(mov_v(5,275));w.push_back(sop1(4,reg::exec_lo,60));
                w.insert(w.end(),{0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,true);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            auto mixed_pair=dead_mixed_pair(0);expect(mixed_pair.ok,"whole mixed-FMA pair overwrites old dword",mixed_pair.error);
            if(mixed_pair.ok){std::ofstream f(std::filesystem::path(argv[1])/"dead_mixed_pair.auto.hlsl",std::ios::binary);f<<mixed_pair.hlsl;expect(bool(f),"write mixed pair fixture");}
            for(unsigned m=1;m<=6;++m){auto bad=dead_mixed_pair(m);expect(!bad.ok,("mixed pair unsafe mutation "+std::to_string(m)).c_str(),bad.error);}
            // A later ordinary image sample replaces every tainted
            // dword in the lanes of its full EXEC, before any read.
            auto dead_sample_overwrite = [&](unsigned mutation) {
                std::vector<uint32_t> w={0xf40c0402u,0xfa000000u}; // t0, eight words
                push_sload4(w,24,6); // s0
                w.insert(w.end(),{mov_v(2,reg::literal),0x3e8c0000u,mov_v(3,240),mov_v(19,242),
                    sop1(4,60,reg::exec_lo)});
                push_vop3_cmp(w,0x01,reg::vcc_lo,256,reg::literal);w.push_back(0x43000000u);
                w.push_back(sop2(0x0f,reg::exec_lo,reg::exec_lo,reg::vcc_lo));
                w.push_back(mov_v(19,70)); // no modeled entry bits
                w.push_back(sop1(4,reg::exec_lo,60));
                if(mutation==1)w.push_back(sop2(0x15,reg::exec_lo,reg::exec_lo,reg::vcc_lo));
                w.push_back(0xf0800108u);
                w.push_back((6u<<21)|(4u<<16)|(19u<<8)|(mutation==3?19u:2u)|(mutation==2?0x80000000u:0u));
                w.push_back(sop1(4,reg::exec_lo,60));
                w.insert(w.end(),{mov_v(5,275),mov_v(6,128),mov_v(7,128),mov_v(8,242),
                    0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,false);
                p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=8;p.root_layout={{0,0,1,0,0,0},{3,0,2,0,4,1},{3,0,2,0,6,2}};
                p.used={{0,3,0,0,0,8,4,1},{1,3,0,0,0,4,6,2}};p.loads={{0,0,2,0,0}};
                p.ps_input_addr=1u<<8;
                Options o;o.force_model=int(Model::Lane);
                return translate_program({},p,o);
            };
            const auto dead_sample=dead_sample_overwrite(0);
            expect(dead_sample.ok,"full image sample kills dead vector lanes",dead_sample.error);
            for(unsigned m=1;m<=3;++m)expect(!dead_sample_overwrite(m).ok,"partial or observing sample must not kill vector taint");
            if(dead_sample.ok){std::ofstream f(std::filesystem::path(argv[1])/"dead_sample_overwrite.auto.hlsl",std::ios::binary);
                f<<dead_sample.hlsl;expect(bool(f),"write full sample overwrite fixture");}
            // A full dword/sample overwrite need not cover all rejected
            // lanes: later reads may be confined to its saved EXEC window.
            auto dead_window_program = [&](bool sample,unsigned mutation,bool mix=false,bool interp=false,unsigned conv=0) {
                std::vector<uint32_t> w;
                if(sample){w={0xf40c0402u,0xfa000000u};push_sload4(w,24,6);}
                // FI=1 can take a source from a helper lane; define it
                // under native WQM before the regular coverage is restored.
                if(conv==7)w.insert(w.end(),{sop1(4,58,reg::exec_lo),sop1(0x0a,reg::exec_lo,reg::exec_lo)});
                if(!interp)w.insert(w.end(),{mov_v(2,reg::literal),0x3e8c0000u,mov_v(3,240)});
                if(conv==1)w.insert(w.end(),{mov_v(3,reg::literal),0xffff0003u});
                if(conv==2)w.insert(w.end(),{mov_v(3,reg::literal),0x40400000u});
                if(conv>=3)w.insert(w.end(),{mov_v(3,reg::literal),0x3e800000u});
                if(conv==7)w.push_back(sop1(4,reg::exec_lo,58));
                w.insert(w.end(),{mov_v(19,242),mov_v(5,240),sop1(4,60,reg::exec_lo)});
                push_vop3_cmp(w,0x01,reg::vcc_lo,interp?258:256,reg::literal);w.push_back(0x43000000u); // T: x<128
                w.push_back(sop2(0x0f,reg::exec_lo,reg::exec_lo,reg::vcc_lo));
                w.push_back(mov_v(19,70));
                w.push_back(sop1(4,reg::exec_lo,60));
                push_vop3_cmp(w,0x01,reg::vcc_lo,interp?258:256,reg::literal);w.push_back(0x42800000u); // M: x<64
                w.push_back(sop2(0x0f,reg::exec_lo,reg::exec_lo,reg::vcc_lo));
                w.push_back(sop1(4,14,reg::exec_lo));
                size_t skip=SIZE_MAX;
                if(mutation==5){w.push_back(sopc(0,0,128));skip=w.size();w.push_back(0xbf840000u);}
                if(sample){w.push_back(0xf0800108u);w.push_back((6u<<21)|(4u<<16)|(19u<<8)|2u|(mutation==3?0x80000000u:0u));}
                else if(conv==1)w.insert(w.end(),{0x7e260cf9u,mutation==3?0x00041403u:0x00040603u});
                else if(conv==7)w.insert(w.end(),{0x0a2606fau,mutation==3?0xf70c0003u:mutation==7?0xff0c0013u:0xff0c0003u});
                else if(mutation==3&&conv)w.insert(w.end(),{0x7e2602f9u,0x00041403u});
                else if(conv==2)w.push_back(0x7e261103u);
                else if(conv==3)w.push_back(0x06000000u|(19u<<17)|(3u<<9)|242u);
                else if(conv==4)w.insert(w.end(),{0xd54b0013u,(242u<<18)|(259u<<9)|242u});
                else if(conv==5)w.push_back(0x10000000u|(19u<<17)|(3u<<9)|244u);
                else if(conv==6)w.push_back(0x08000000u|(19u<<17)|(3u<<9)|242u);
                else if(interp){
                    w.push_back(0xc8000000u|(19u<<18));
                    if(mutation==7)w.push_back(mov_v(9,275));
                    if(mutation==8)w.push_back(sop1(4,reg::exec_lo,60));
                    w.push_back(0xc8010001u|(19u<<18)|(mutation==3?0x100u:0u));
                }
                else if(mutation==3)w.insert(w.end(),{0x7e2602f9u,0x00041402u});
                else w.insert(w.end(),{mov_v(19,reg::literal),0x3e800000u});
                if(skip!=SIZE_MAX)w[skip]|=uint32_t(w.size()-skip-1);
                w.push_back(sop1(4,reg::exec_lo,60));
                if(mutation==2)w.push_back(sop1(4,14,60));
                if(mutation==6)w.push_back(sop1(3,15,128));
                w.push_back(sop1(4,16,14));
                w.push_back(sop1(4,reg::exec_lo,mutation==1?60:16));
                w.push_back(sop1(4,14,reg::zero)); // old window name can die
                if(mutation==4)w.insert(w.end(),{0xd7600048u,(128u<<9)|275u});
                if(conv==2)w.push_back(0x7e0a0b13u); // cvt_f32_i32 v5,v19
                else if(mix)w.insert(w.end(),{0xcc210005u,(242u<<18)|(275u<<9)|242u});
                else w.push_back(mov_v(5,275));
                w.push_back(sop1(4,reg::exec_lo,60));
                w.insert(w.end(),{mov_v(6,128),mov_v(7,128),mov_v(8,242),0xf800080fu,0x08070605u,kEndpgm});
                Program p=fixture(w,false,false);p.stage=HwStage::PS;p.offline_gfx=true;p.col_format=9;p.float_mode=0xc0;
                p.top_user_dword=sample?8:1;p.root_layout={{0,0,1,0,0,0}};p.used.clear();
                if(sample){p.root_layout.push_back({3,0,2,0,4,1});p.root_layout.push_back({3,0,2,0,6,2});
                    p.used={{0,3,0,0,0,8,4,1},{1,3,0,0,0,4,6,2}};p.loads={{0,0,2,0,0}};}
                p.ps_input_addr=(1u<<8)|(interp?2u:0u);Options o;o.force_model=int(Model::Lane);
                Container c;if(interp){p.ps_in.push_back({0,1,1,0,0,0,0,0});c.isg.push_back({"TEXCOORD",0,0,1,1,2});}
                return translate_program(c,p,o);
            };
            for(bool sample:{false,true}){
                auto t=dead_window_program(sample,0);expect(t.ok,"dead vector overwrite window",t.error);
                for(unsigned m=1;m<=6;++m)expect(!dead_window_program(sample,m).ok,"unproven overwrite window must refuse");
                if(t.ok){std::ofstream f(std::filesystem::path(argv[1])/(sample?"dead_sample_window.auto.hlsl":"dead_vector_window.auto.hlsl"),std::ios::binary);
                    f<<t.hlsl;expect(bool(f),"write dead overwrite window fixture");}
            }
            auto mix_window=dead_window_program(false,0,true);expect(mix_window.ok,"clean window lane-local mixlo read",mix_window.error);
            for(unsigned m=1;m<=6;++m)expect(!dead_window_program(false,m,true).ok,"unsafe mixlo overwrite window");
            if(mix_window.ok){std::ofstream f(std::filesystem::path(argv[1])/"dead_mix_window.auto.hlsl",std::ios::binary);
                f<<mix_window.hlsl;expect(bool(f),"write mixlo clean window fixture");}
            auto interp_window=dead_window_program(false,0,false,true);expect(interp_window.ok,"matched f32 interpolation overwrites exact window",interp_window.error);
            for(unsigned m=1;m<=8;++m)expect(!dead_window_program(false,m,false,true).ok,"unsafe interpolation overwrite window");
            if(interp_window.ok){std::ofstream f(std::filesystem::path(argv[1])/"dead_interp_window.auto.hlsl",std::ios::binary);
                f<<interp_window.hlsl;expect(bool(f),"write interpolation clean window fixture");}
            for(unsigned conv=1;conv<=7;++conv){auto r=dead_window_program(false,0,false,false,conv);
                expect(r.ok,"full ALU overwrite window",r.error);
                for(unsigned m=1;m<=(conv==7?7u:6u);++m)expect(!dead_window_program(false,m,false,false,conv).ok,"unsafe ALU overwrite window");
                if(r.ok){std::ofstream f(std::filesystem::path(argv[1])/("dead_alu_window"+std::to_string(conv)+".auto.hlsl"),std::ios::binary);f<<r.hlsl;expect(bool(f),"write ALU window fixture");}}
            // The long fall-through exhausts the guarded-read proof while a second edge
            // is pending. A load on that edge alone must keep the address live.
            for (bool pending_load : {false, true}) {
                constexpr uint32_t padding = 1540;
                std::vector<uint32_t> tail = {sopc(0, 0, 128), 0xbf850000u | (padding + 1)};
                tail.insert(tail.end(), padding, 0xbf800000u); // s_nop
                tail.push_back(0xbf820002u);
                if (pending_load) tail.insert(tail.end(), {mrt[10], mrt[11]});
                else tail.insert(tail.end(), 2, 0xbf800000u);
                auto long_mrt = mrt;
                long_mrt[11] += uint32_t(tail.size() * 4);
                if (pending_load) tail.back() = long_mrt[11];
                long_mrt.insert(long_mrt.begin() + 18, tail.begin(), tail.end());
                if (!pending_load) {
                    emit("guarded_mrt_budget", long_mrt, int(Model::Lane), false, 0, true);
                } else {
                    Program invalid = fixture(long_mrt, false, true);
                    invalid.stage = HwStage::PS;
                    invalid.float_mode = 0xc0;
                    invalid.top_user_dword = 1;
                    invalid.root_layout = {{0, 0, 1, 0, 0, 0}};
                    invalid.used.clear();
                    refuse_guard("pending successor reads the unresolved record address", invalid);
                }
            }
            // The whole-quad path must discard the zero fact after the compare just like the lane path.
            mrt[11] += 8; // the extra instructions increase the getpc-to-record distance
            mrt.insert(mrt.begin() + 7, {mov_v(0, 129), 0x7d8a0080u}); // v_cmp_ne_u32 vcc, 0, v0
            mrt.insert(mrt.begin(), sop1(0x0a, reg::exec_lo, reg::exec_lo)); // s_wqm_b64 exec, exec
            Program quad = fixture(mrt, false, true);
            quad.stage = HwStage::PS;
            quad.float_mode = 0xc0;
            quad.top_user_dword = 1;
            quad.root_layout = {{0, 0, 1, 0, 0, 0}};
            quad.used.clear();
            refuse_guard("guarded quad read refuses a VCC rewrite", quad);
            // Translator 52, program tables through vector registers (tests/pctable.hlsl is the GPU proof): the lane's
            // byte offset must be proven to keep the access inside the program bytes. A 6-bit index * 36 into a table
            // of 64 records translates; an index with no proven range, and a table shorter than the index reaches,
            // are refused.
            auto pc_table_program = [&](uint32_t index_inst, uint32_t index_word2, uint32_t records) {
                std::vector<uint32_t> w;
                w.push_back(index_inst);
                if (index_word2) w.push_back(index_word2);
                w.push_back(0x16020489u);  // v_mul_u32_u24 v1, 9, v2
                const size_t getpc = w.size();
                w.insert(w.end(), {0xbe841f00u, 0x8004ff04u, 0u, 0x82058005u});  // s_getpc_b64 s[4:5]; s_add_u32 s4, lit; s_addc_u32 s5, 0
                w.insert(w.end(), {0x34020282u, 0xd70f0405u, 0x00000901u, 0xd5280406u, 0x00100a80u});  // v_lshlrev v1, 2; v_add_co; v_add_co_ci
                w.insert(w.end(), {0xdc308000u, 0x077d0005u, kEndpgm});  // global_load_dword v7, v[5:6], off
                const size_t table = w.size();
                w[getpc + 2] = uint32_t(table * 4 - (getpc * 4 + 4));
                for (uint32_t k = 0; k < records * 9; k++) w.push_back(0x9e3779b9u * (k + 1));
                return w;
            };
            {
                Options options;
                options.force_model = (int)Model::Lane;
                Translation t = translate_program({}, fixture(pc_table_program(0xd5480002u, 0x02193100u, 64), true, false), options);
                expect(t.ok, "pc table: a 6-bit index into 64 records translates", t.error);
                t = translate_program({}, fixture(pc_table_program(mov_v(2, 0x100), 0, 64), true, false), options);
                expect(!t.ok && t.error.find("range is not proven") != std::string::npos, "pc table: an index without a proven range is refused",
                       t.ok ? "translated" : t.error);
                t = translate_program({}, fixture(pc_table_program(0xd5480002u, 0x02193100u, 32), true, false), options);
                expect(!t.ok && t.error.find("inside the program bytes") != std::string::npos, "pc table: a table shorter than the index reaches is refused",
                       t.ok ? "translated" : t.error);
            }
            // Scalar PC table: group-uniform six-bit index, 36-byte record,
            // two PC-derived addresses read back to scalar registers. The
            // pointer values themselves are never emitted or read as data.
            auto scalar_pc = [&](bool empty, bool swapped, bool escape, uint32_t records, int dead_mode=0, bool fixed_lane=false) {
                std::vector<uint32_t> w;
                push_sload4(w,0,4);
                if (empty) w.push_back(sop1(3,reg::exec_lo,reg::zero));
                w.insert(w.end(), {0x9388ff0au,0x00060000u,0xd50b0003u,0x00011208u}); // s8 = bfe(s10,0,6); v3=s8*9
                const size_t a=w.size();
                w.insert(w.end(),{0xbe8c1f00u,0x800cff0cu,0u,0x820d800du,0x34060682u,
                    0xd70f0c05u,0x00001903u,0xd5280c06u,0x00301a80u,
                    0x7e180505u,swapped?0x7e1a0505u:0x7e1a0506u,0xf4000386u,0xfa000000u});
                const size_t b=w.size();
                w.insert(w.end(),{0xbe8c1f00u,0x800cff0cu,0u,0x820d800du,
                    0xd70f0c03u,0x00001903u,0xd5280c04u,0x00301a80u,
                    0x7e180503u,0x7e1a0504u,0xf40003c6u,0xfa000000u});
                w.push_back(sop2(0x14,16,14,15));  // first dword AND NOT last dword
                if (escape) w.push_back(sop2(0x14,16,16,12));
                w.push_back(mov_v(9,16));
                if (dead_mode) {
                    push_vop3_cmp(w,0xc4,21,144,256);
                    w.push_back(sop1(0x3c,20,21));
                    if (dead_mode==1) w.push_back(sop1(3,reg::exec_lo,20));
                    w.push_back(mov_v(3,145));
                    if (dead_mode==2) w.push_back(sop1(3,reg::exec_lo,20));
                    w.push_back(mov_v(9,259));
                }
                if (fixed_lane) w.insert(w.end(),{0xd7600011u,0x00010109u,mov_v(9,17)});
                w.insert(w.end(),{0xd7460000u,0x04010c0au,0xe0702000u,0x80000900u,kEndpgm});
                const size_t table=w.size();
                w[a+2]=uint32_t((table-a-1)*4);
                w[b+2]=uint32_t((table-b-1)*4+32);
                for (uint32_t r=0;r<records*9;r++) w.push_back(0x9e3779b9u*(r+1));
                return w;
            };
            {
                Options opts; opts.force_model=int(Model::Lane);
                auto yes=translate_program({},fixture(scalar_pc(false,false,false,64),true,true),opts);
                expect(yes.ok,"uniform scalar PC table translates",yes.error);
                auto dead=translate_program({},fixture(scalar_pc(false,false,false,64,1),true,true),opts);
                expect(dead.ok,"PC address dies at full overwrite after EXEC restore",dead.error);
                emit("pc_scalar_table",scalar_pc(false,false,false,64),int(Model::Lane),true);
                emit("pc_scalar_dead",scalar_pc(false,false,false,64,1),int(Model::Lane),true);
                emit("pc_scalar_table_wave",scalar_pc(false,false,false,64),int(Model::Wave),true);
                emit("pc_scalar_table_paired",scalar_pc(false,false,false,64),int(Model::Paired),true);
                Options automatic;
                auto gated=translate_program({},fixture(scalar_pc(false,false,false,64,0,true),true,true),automatic);
                expect(!gated.ok && gated.error.find("wave dispatch GPU time not measured")!=std::string::npos,
                    "uniform scalar PC wave form stays gated",gated.error);

                for (auto w : {scalar_pc(true,false,false,64),scalar_pc(false,true,false,64),
                               scalar_pc(false,false,true,64),scalar_pc(false,false,false,32),scalar_pc(false,false,false,64,2)}) {
                    auto no=translate_program({},fixture(w,true,true),opts);
                    expect(!no.ok,"unsafe scalar PC table refuses",no.error);
                }
            }
            std::vector<uint32_t> d16;
            push_sload4(d16, 0, 4);
            d16.insert(d16.end(), {mov_v(2, 255), 0xa596f180u, 0xe2102000u, 0x80000200u, kEndpgm});
            emit("d16_uint_view", d16, (int)Model::Lane);
            auto fixed_store = d16;
            fixed_store.insert(fixed_store.begin(), sop1(3, 12, 128));  // s12 = byte offset of slot zero
            fixed_store[2] = 12u << 25;
            emit("d16_fixed_offset", fixed_store, (int)Model::Lane, true);
            Options fixed_options;
            fixed_options.force_model = int(Model::Lane);
            auto fixed_result = translate_program({}, fixture(fixed_store, true, true), fixed_options);
            expect(fixed_result.ok && std::any_of(fixed_result.refl.bindings.begin(), fixed_result.refl.bindings.end(),
                [](const Binding& b) { return b.cls == 1 && b.root_type == 3 && !b.table_index && b.d16_uint_view == D16UintWide; }),
                "register-offset d16 store requires the fixed scalar UINT UAV at dispatch", fixed_result.error);
            fixed_store[0] = sop1(3, 12, 192);  // 64 bytes, two resource descriptors
            Program second_slot = fixture(fixed_store, true, true);
            second_slot.used[0].table_offset_dwords = 16;
            fixed_result = translate_program({}, second_slot, fixed_options);
            expect(fixed_result.ok && std::any_of(fixed_result.refl.bindings.begin(), fixed_result.refl.bindings.end(),
                [](const Binding& b) { return b.cls == 1 && b.root_type == 3 && b.table_index == 2 && b.d16_uint_view == D16UintWide; }),
                "register byte offset 64 selects UAV slot two", fixed_result.error);
            second_slot.used[0].resource_type = 0;
            expect(!translate_program({}, second_slot, fixed_options).ok, "an SRV at the selected slot cannot authorize a store");
            fixed_store[0] = sop1(3, 12, 6);  // a runtime root constant
            expect(!translate_program({}, fixture(fixed_store, true, true), fixed_options).ok,
                   "a runtime offset cannot inherit the fixed UAV proof");
            std::vector<uint32_t> four_channels;
            push_sload4(four_channels, 0, 4);
            four_channels.insert(four_channels.end(), {mov_v(2, 255), 0xa596f180u, mov_v(3, 255), 0x12347531u,
                                                       0xe21c2000u, 0x80000200u, kEndpgm});
            emit("d16_uint_four", four_channels, (int)Model::Lane);
            // Graphics uses the same packed d16 semantics as compute,
            // only with a fixed, published UINT UAV at the actual draw.
            auto pixel_d16=[&](unsigned mutation){
                std::vector<uint32_t> w;
                if(mutation==2){w.push_back(sop1(3,12,6));push_sload4(w,0,4);w[2]=12u<<25;}
                else push_sload4(w,0,4);
                // SV_Position.x/y truncate to a unique integer pixel index.
                w.insert(w.end(),{0x7e000f00u,0x7e020f01u,0xd7460000u,257u|(136u<<9)|(256u<<18),
                    mov_v(2,255),0xa596f180u,mov_v(3,255),0x12347531u});
                if(mutation==3)w.insert(w.end(),{0xe0002000u,0x80000400u}); // same view used by a different format load
                w.insert(w.end(),{0xe21c2000u,0x80000200u,mov_v(4,240),0xf800080fu,0x04040404u,kEndpgm});
                Program p=fixture(w,false,mutation!=1);p.stage=HwStage::PS;p.offline=true;p.top_user_dword=10;p.ps_input_addr=(1u<<8)|(1u<<9);p.float_mode=0xc0;p.db_shader_control=1u<<10;
                Options o;o.force_model=int(Model::Lane);return translate_program({},p,o);
            };
            const Translation pixel=pixel_d16(0);
            expect(pixel.ok&&std::any_of(pixel.refl.bindings.begin(),pixel.refl.bindings.end(),[](const Binding& b){
                return b.cls==1&&b.root_type==3&&b.root_param==1&&b.table_index==0&&b.d16_uint_view==D16UintWide&&b.d16_store_components==4;
            }),"pixel d16 store requires exact fixed UINT UAV",pixel.error);
            if(pixel.ok){std::ofstream f(std::filesystem::path(argv[1])/"pixel_d16_uint.auto.hlsl",std::ios::binary);f<<pixel.hlsl;expect(bool(f),"write pixel d16 fixture");}
            for(unsigned m=1;m<=3;++m)expect(!pixel_d16(m).ok,"unsafe graphics d16 store refused");
            // Translator 115: d16_x and d16_xyzw through ONE view (the title's indirect-argument resets, e.g.
            // 83fd257ba394ced7). Lane i stores the low half at i, all four halves at i + 64 (v_add_nc_u32 v4, 64, v0).
            std::vector<uint32_t> mixed_width;
            push_sload4(mixed_width, 0, 4);
            mixed_width.insert(mixed_width.end(), {mov_v(2, 255), 0xa596f180u, mov_v(3, 255), 0x12347531u, 0x4a0800c0u,
                                                   0xe2102000u, 0x80000200u, 0xe21c2000u, 0x80000204u, kEndpgm});
            emit("d16_mixed_width", mixed_width, (int)Model::Lane);
            {
                Options mixed_options;
                mixed_options.force_model = int(Model::Lane);
                Translation mixed = translate_program({}, fixture(mixed_width, false, true), mixed_options);
                expect(mixed.ok && std::any_of(mixed.refl.bindings.begin(), mixed.refl.bindings.end(), [](const Binding& b) {
                    return b.cls == 1 && b.d16_uint_view != D16UintNone && b.d16_store_components == 4;
                }), "d16 stores of both widths through one view translate and report the widest form", mixed.error);
            }
            // The image fixture uses a 32-byte scalar offset to select a recorded UAV.
            // Mutating the selector cannot reuse the second slot's view evidence.
            std::vector<uint32_t> computed_image = {
                sop1(3, 12, 160), 0xf40c0202u, 12u << 25, mov_v(0, 128), mov_v(1, 128), 0xbf8c0000u,
                0xf0001108u, 0x00020400u, 0xbf8c0000u, 0x4a080881u, 0xf0201108u, 0x00020400u, kEndpgm
            };
            auto image_fixture = [&](uint32_t selector) {
                computed_image[0] = sop1(3, 12, selector);
                Program image = fixture(computed_image, true, true);
                image.offline = true;
                image.used[0].table_offset_dwords = 8;
                image.used[0].descriptor_dwords = 8;
                return translate_program({}, image, fixed_options);
            };
            auto image = image_fixture(160);
            expect(image.ok && std::any_of(image.refl.bindings.begin(), image.refl.bindings.end(), [](const Binding& b) {
                return b.cls == 1 && b.kind == 2 && b.table_index == 1 && (b.typed_proof & TypedComputedImage);
            }), "computed image requires an exact Texture2D UAV at slot one", image.error);
            image = image_fixture(128);
            expect(!image.ok && image.error.find("without a fixed image table record") != std::string::npos,
                   "computed image refuses a selector with no image record", image.error);
            image = image_fixture(6);
            expect(!image.ok && image.error.find("dynamically indexed descriptor") != std::string::npos,
                   "computed image refuses a runtime selector", image.error);
            // An offline heap base is already corroborated by the first
            // descriptor load. A numeric 64-bit copy must preserve the root
            // dword and the proven zero high word in the wave model too.
            auto heap_pair_image = [&](bool nonzero_high, bool other_root) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                w.insert(w.end(), {
                    sop1(3, 12, 6), sop1(3, 13, 128), sop1(3, 14, 160),
                    0xf40c0406u, 14u << 25, // s[16:23] <- heap base s[12:13] + 32
                    mov_v(2, 256), mov_v(0, 131), mov_v(1, 130), 0xbf8c0000u,
                    0xf0001108u, 0x00040400u, 0xbf8c0000u,
                });
                if (nonzero_high) w.push_back(sop1(3, 13, 129));
                if (other_root) w.push_back(sop1(3, 12, 8));
                w.insert(w.end(), {
                    sop1(4, 24, 12),
                    sop1(3, 14, 255), 96u,
                    0xf40c080cu, 14u << 25, // s[32:39] <- copied pair + 96
                    0xbf8c0000u, 0xf0001108u, 0x00080500u, 0xbf8c0000u,
                    0x4a080b04u, // add the two values
                    0xe0702000u, 0x80000402u, kEndpgm
                });
                Program p = fixture(w, false, true);
                p.offline = true;
                Options o;
                o.force_model = int(Model::Wave);
                return translate_program({}, p, o);
            };
            auto heap_copy = heap_pair_image(false, false);
            expect(heap_copy.ok && std::count_if(heap_copy.refl.bindings.begin(), heap_copy.refl.bindings.end(),
                       [](const Binding& b) { return b.root_type == 5 && b.kind == 2; }) == 2,
                   "wave numeric heap pair copy preserves both image bindings", heap_copy.error);
            if (heap_copy.ok) {
                const std::string path = std::string(argv[1]) + "/heap_pair_image_wave.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(heap_copy.hlsl.data(), 1, heap_copy.hlsl.size(), file) == heap_copy.hlsl.size();
                    expect(fclose(file) == 0 && written, "write heap pair GPU fixture", path);
                } else {
                    expect(false, "open heap pair GPU fixture", path);
                }
            }
            expect(!heap_pair_image(true, false).ok, "wave image pair with nonzero high word has no heap proof");
            expect(!heap_pair_image(false, true).ok, "wave image pair from uncorroborated root dword has no heap proof");
            // The compiler can exchange a root heap dword and a number
            // through three XORs with independent instructions interposed.
            // Both the exchanged number and final SCC remain observable.
            auto heap_swap_image = [&](bool broken, bool observe_mid) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                w.insert(w.end(), {
                    sop1(3, 12, 6), sop1(3, 13, 128), sop1(3, 14, 160),
                    0xf40c0406u, 14u << 25,
                    mov_v(2, 256), mov_v(0, 131), mov_v(1, 130), 0xbf8c0000u,
                    0xf0001108u, 0x00040400u, 0xbf8c0000u,
                    sop1(3, 24, 135), sop1(3, 25, 128), // other operand is 7
                    sop2(0x12, 12, 12, 24),
                    sop1(3, 31, observe_mid ? reg::scc : reg::zero),
                    sop2(0x12, 24, broken ? 24 : 12, 24),
                    sop1(3, 14, 128),
                    sop2(0x12, 12, 12, 24),
                    sop2(0x0a, 30, 129, 128), // SCC of final XOR: 7 is nonzero
                    sop1(3, 14, 255), 96u,
                    0xf40c080cu, 14u << 25,
                    0xbf8c0000u, 0xf0001108u, 0x00080500u, 0xbf8c0000u,
                    0x4a080b04u, 0x4a08080cu, 0x4a08081eu,
                    0xe0702000u, 0x80000402u, kEndpgm
                });
                Program p = fixture(w, false, true);
                p.offline = true;
                Options o;
                o.force_model = int(Model::Lane);
                return translate_program({}, p, o);
            };
            const auto swap_image = heap_swap_image(false, false);
            expect(swap_image.ok && std::count_if(swap_image.refl.bindings.begin(), swap_image.refl.bindings.end(),
                       [](const Binding& b) { return b.root_type == 5 && b.kind == 2; }) == 2,
                   "numeric XOR swap preserves heap origin, the exchanged number and SCC", swap_image.error);
            expect(!heap_swap_image(true, false).ok, "broken numeric XOR swap cannot prove the heap origin");
            expect(!heap_swap_image(false, true).ok, "observed middle XOR SCC prevents the swap proof");
            if (swap_image.ok) {
                const std::string path = std::string(argv[1]) + "/heap_swap_image.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(swap_image.hlsl.data(), 1, swap_image.hlsl.size(), file) == swap_image.hlsl.size();
                    expect(fclose(file) == 0 && written, "write heap swap GPU fixture", path);
                } else {
                    expect(false, "open heap swap GPU fixture", path);
                }
            }
            // A 32-lane compute exchange can move a projected lane mask
            // independently of an ordinary scalar value. The second swap
            // returns the mask to its original register; its final SCC is
            // not modelled, so an observer must still be refused.
            auto mask_swap = [&](bool broken, bool observe_mask_scc) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                push_vop3_cmp(w, 0x82, 20, reg::zero, 256);
                w.push_back(sop1(3, 21, 135));
                w.push_back(sop2(0x12, 20, 20, 21));
                w.push_back(sop2(0x12, 21, broken ? 21 : 20, 21));
                w.push_back(sop2(0x12, 20, 20, 21));
                w.push_back(sop2(0x0a, 22, 129, 128));
                auto select = select_v(4, 20, 137, 21);
                w.insert(w.end(), {select[0], select[1], 0x4a080816u,
                    0xe0702000u, 0x80000400u,
                    sop2(0x12, 20, 20, 21), sop2(0x12, 21, 20, 21), sop2(0x12, 20, 20, 21)});
                if (observe_mask_scc) w.push_back(sop1(3, 22, reg::scc));
                select = select_v(4, 21, 137, 20);
                w.insert(w.end(), {select[0], select[1], 0xe0702080u, 0x80000400u, kEndpgm});
                Program p = fixture(w, true, true);
                p.threads[0] = 32;
                Options o;
                o.force_model = int(Model::Lane);
                return translate_program({}, p, o);
            };
            const auto mixed_swap = mask_swap(false, false);
            expect(mixed_swap.ok && mixed_swap.refl.model == Model::Lane,
                   "wave32 XOR exchange keeps numeric and predicate views independently", mixed_swap.error);
            expect(!mask_swap(true, false).ok, "non-exchange arithmetic may not mix numeric and predicate views");
            expect(!mask_swap(false, true).ok, "mask-wide SCC after exchange is not a scalar lane value");
            if (mixed_swap.ok) {
                const std::string path = std::string(argv[1]) + "/mask_swap_lane.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(mixed_swap.hlsl.data(), 1, mixed_swap.hlsl.size(), file) == mixed_swap.hlsl.size();
                    expect(fclose(file) == 0 && written, "write wave32 mask swap GPU fixture", path);
                } else {
                    expect(false, "open wave32 mask swap GPU fixture", path);
                }
            }
            // A skipped arm leaves stale descriptor word 1 in s93. On that
            // arm EXEC is zero, so the first scalar ORN at the join destroys
            // every unknown bit. Restoring EXEC before the join or replacing
            // ORN by OR must keep the original refusal.
            auto empty_join = [&](bool restore, bool or_only, bool nand = false, bool conflict = false) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                push_sload4(w, 92, 4);
                if (conflict) {
                    // Join a data write with the old descriptor BEFORE
                    // the EXECZ branch, so its skipped arm carries Conflict.
                    w.push_back(sopc(0, 10, 129));
                    w.push_back(0xbf840001u);
                    w.push_back(sop1(3, 93, 170));
                }
                w.push_back(sopc(0, 10, 128));
                w.push_back(sop2(0x0a, reg::exec_lo, 128, reg::neg_first));
                const size_t branch = w.size();
                w.push_back(0xbf880000u);
                w.push_back(sop1(3, 93, nand ? reg::neg_first : reg::zero));
                const size_t jump = w.size();
                w.push_back(0xbf820000u);
                w[branch] |= uint32_t(w.size() - branch - 1);
                w.push_back(sop1(3, 20, 128)); // skipped arm preserves EXEC
                if (restore) w.push_back(sop1(3, reg::exec_lo, reg::neg_first));
                w[jump] |= uint32_t(w.size() - jump - 1);
                w.push_back(sop2(or_only ? 0x10 : nand ? 0x18 : 0x16, 93, 93, reg::exec_lo));
                w.push_back(sop2(0x0a, 21, 129, 128)); // observe SCC, too
                w.push_back(sop1(3, reg::exec_lo, reg::neg_first));
                w.push_back(sop2(0x1e, 20, 10, 133)); // group.x * 32
                w.insert(w.end(), {0x4a000014u, mov_v(4, 93), mov_v(5, 21),
                                    0xe0702000u, 0x80000400u,
                                    0xe0702100u, 0x80000500u, kEndpgm});
                Program p = fixture(w, true, true);
                p.threads[0] = 32;
                Options o;
                o.force_model = int(Model::Wave);
                return translate_program({}, p, o);
            };
            const auto joined = empty_join(false, false);
            expect(joined.ok, "empty wave edge destroys stale descriptor at the join", joined.error);
            expect(!empty_join(true, false).ok, "a restored EXEC cannot neutralize the stale descriptor");
            expect(!empty_join(false, true).ok, "OR with empty EXEC retains the unknown descriptor");
            if (joined.ok) {
                const std::string path = std::string(argv[1]) + "/empty_join_wave.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(joined.hlsl.data(), 1, joined.hlsl.size(), file) == joined.hlsl.size();
                    expect(fclose(file) == 0 && written, "write empty wave join GPU fixture", path);
                } else {
                    expect(false, "open empty wave join GPU fixture", path);
                }
            }
            const auto joined_nand = empty_join(false, false, true, true);
            expect(joined_nand.ok, "empty wave NAND destroys a previously conflicted descriptor", joined_nand.error);
            expect(!empty_join(true, false, true, true).ok, "NAND cannot neutralize a conflict after EXEC restore");
            expect(!empty_join(false, true, true, true).ok, "OR with empty EXEC retains conflict");
            if (joined_nand.ok) {
                const std::string path = std::string(argv[1]) + "/empty_join_nand.auto.hlsl";
                FILE* file = nullptr;
                if (fopen_s(&file, path.c_str(), "wb") == 0) {
                    const bool written = fwrite(joined_nand.hlsl.data(), 1, joined_nand.hlsl.size(), file) == joined_nand.hlsl.size();
                    expect(fclose(file) == 0 && written, "write empty conflicted NAND GPU fixture", path);
                } else {
                    expect(false, "open empty conflicted NAND GPU fixture", path);
                }
            }
            auto store = [&](std::vector<uint32_t>& w, uint32_t src, uint32_t index = 0) {
                w.insert(w.end(), {0xe0702000u, 0x80000000u | (src << 8) | index, kEndpgm});
            };
            std::vector<uint32_t> pc_buffer;
            push_sload4(pc_buffer, 0, 4);
            size_t pc = pc_buffer.size();
            pc_buffer.insert(pc_buffer.end(), {
                sop1(0x1f, 16, 0), 0x8010ff10, 0, // getpc followed by a literal displacement
                sop1(3, 20, 16), sop1(3, 21, 17), // scalar copies preserve the symbolic pair
                sop1(3, 22, 144), // sixteen SMEM bytes, with word three unused
                sop1(4, 104, 16), 0xb06a0010, sop1(3, 107, 255), 0x31016fac, // vector descriptor in s[104:107]
                (0x1au << 25) | (5u << 17) | 249u, 0x00860682, // v5 = BYTE_0(v0) << 2
                0xe0301004, 0x801a0505, // v5 = table[lane + 1]
                sop2(0x1e, 24, 10, 130), sop2(0, 24, 24, 130), // s24 = group.x * 4 + 2
                0xf424050a, (24u << 25) | 3u, // x2 into s[20:21], with an unaligned sum
                mov_v(6, 20), mov_v(7, 21),
                sop2(0x1e, 24, 10, 134), (0x25u << 25) | 24u, // v0 += group.x * 64
                0xe0702000, 0x80000500, 0xe0702400, 0x80000600, 0xe0702800, 0x80000700, kEndpgm
            });
            pc_buffer[pc+2] = uint32_t(pc_buffer.size() - pc - 1) * 4;
            for (uint32_t j = 0; j < 4; ++j) pc_buffer.push_back(0x93ab0010u + 71*j);
            emit("pc_buffer_lane", pc_buffer, (int)Model::Lane);
            emit("pc_buffer_wave", pc_buffer, (int)Model::Wave);
            std::vector<uint32_t> computed;
            push_sload4(computed, 0, 4);
            computed.insert(computed.end(), {
                sop2(0x0e, 20, 6, 196), // align the runtime base low word with -4
                sop2(0x0e, 21, 7, 255), 0x0000ffff, // clear stride and swizzle
                sop2(0, 22, 8, 148), // bound comes from runtime data plus 20
                sop1(3, 23, 255), 0x31016fac,
                (0x1au << 25) | (5u << 17) | 130u, // v5 = lane * 4
                0xe0341000u, 0x80050505, // x2, with v5 overlapping the byte offset
                mov_v(8, 255), 0xfffffffcu, 0xe0301008, 0x80050808, // offset+8 must not wrap to 4
                sop2(0x1e, 24, 10, 130), sop2(0, 24, 24, 130), // s24 = group.x * 4 + 2
                0xf428050a, (24u << 25) | 3u, // x4 overlaps the entire descriptor
                mov_v(9, 20), mov_v(10, 21), mov_v(11, 22), mov_v(12, 23),
                sop2(0x1e, 24, 10, 134), (0x25u << 25) | 24u, // v0 += group.x * 64
                0xe0702000, 0x80000500, 0xe0702800, 0x80000600,
                mov_v(13, 256), // v13 and v14 carry the store index and byte offset
            });
            for (unsigned j = 0; j < 5; ++j) {
                computed.insert(computed.end(), {mov_v(14, 255), (2+j) * 2048u,
                    0xe0703000, 0x8000000du | ((8+j) << 8)});
            }
            computed.push_back(kEndpgm);
            emit("computed_buffer_lane", computed, (int)Model::Lane);
            emit("computed_buffer_wave", computed, (int)Model::Wave);
            // (translator 74) MUBUF dword loads through descriptor words that are data (the title's descriptors read
            // from memory in a waterfall loop, with the ACO cook's raw edit). Per group a different descriptor: raw
            // stride 4 (NUM_RECORDS x4), FORMAT 0, a junk stride and dst_sel, swizzle with index stride 8, swizzle with
            // index stride 16 and ADD_TID, ADD_TID without swizzle; bounds that cut x2..x4 loads per dword. The byte
            // offset is computed before the waterfall loop (its alignment proven through it).
            auto vecbuf_program = [&](uint32_t inst_offset_x1, bool edit_stride, bool edit_oob, bool shift, uint32_t x1_op,
                                      uint32_t rfl = 32) {
                std::vector<uint32_t> w;
                push_sload4(w, 0, 4);
                w.push_back((0x1bu << 25) | (5u << 17) | 159u);                     // v5 = v0 & 31
                if (shift) w.push_back((0x1au << 25) | (5u << 17) | (5u << 9) | 130u);  // v5 <<= 2
                w.push_back((0x1bu << 25) | (3u << 17) | 129u);                     // v3 = v0 & 1
                w.push_back(sop2(0x1e, 24, 10, 134));                               // s24 = group.x * 64
                w.push_back((0x25u << 25) | (20u << 17) | 24u);                     // v20 = v0 + s24
                w.push_back(sop1(4, 34, 126));                                      // s[34:35] = exec
                w.push_back(sop1(4, 30, 126));                                      // s[30:31] = exec
                const size_t head = w.size();
                w.push_back(0x7e000400u | (rfl << 17) | 259u);                      // v_readfirstlane s32, v3
                w.push_back(0x7c000000u | (0xd2u << 17) | (3u << 9) | rfl);         // v_cmpx_eq_u32 exec, s32, v3
                auto per_group = [&](uint32_t dst, const uint32_t (&v)[6]) {
                    w.insert(w.end(), {sop1(3, dst, 255), v[0]});
                    for (uint32_t g = 1; g < 6; ++g) w.insert(w.end(), {sopc(6, 10, 128 + g), sop2(0x0a, dst, 255, dst), v[g]});
                };
                const uint32_t w1or[6] = {0x00040000u, 0, 0x00070000u, 0x80000000u, 0x80000000u, 0};
                const uint32_t nr[6] = {25, 3072, 400, 3000, 120, 64};
                const uint32_t w3[6] = {0x01016facu, 0x01000facu, 0x01016000u, 0x01016facu, 0x01a16facu, 0x01816facu};
                w.push_back(sop1(3, 20, 6));                                        // word 0: the window's base
                w.insert(w.end(), {sop2(0x0e, 21, 7, 255), 0x0000ffffu});
                per_group(25, w1or);
                w.push_back(sop2(0x10, 21, 21, 25));
                per_group(22, nr);
                per_group(23, w3);
                // the ACO cook's raw edit
                w.insert(w.end(), {sop2(0x27, 24, 21, 255), 0x000e0010u, sop2(0x09, 24, 24, 129)});
                if (edit_oob) w.insert(w.end(), {sop2(0x0e, 23, 23, 255), 0xcfffffffu});
                w.push_back(sop2(0x26, 22, 22, 24));
                if (edit_oob) w.insert(w.end(), {sop2(0x10, 23, 23, 255), 0x30000000u});
                if (edit_stride) w.insert(w.end(), {sop2(0x0e, 21, 21, 255), 0xc000ffffu});
                w.insert(w.end(), {0xe0001000u | (x1_op << 18) | inst_offset_x1, 0x80050805u});  // x1 into v8
                w.insert(w.end(), {0xe0341008u, 0x80050905u});                      // x2 into v[9:10], offset 8
                w.insert(w.end(), {0xe03c1004u, 0x80050b05u});                      // x3 into v[11:13], offset 4
                w.insert(w.end(), {0xe038100cu, 0x80050e05u});                      // x4 into v[14:17], offset 12
                w.push_back(sop1(0x3a, 30, 30));                                    // s_andn2_wrexec_b64
                w.push_back(0xbf850000u | (uint16_t)(int16_t)((int)head - (int)w.size() - 1));
                w.push_back(sop1(4, 126, 34));                                      // exec = s[34:35]
                for (uint32_t r = 0; r < 10; ++r)
                    w.insert(w.end(), {mov_v(21, 255), r * 1536u, 0xe0703000u, 0x80000014u | ((8 + r) << 8)});
                w.push_back(kEndpgm);
                return w;
            };
            emit("vecbuf_lane", vecbuf_program(0, true, true, true, 0x0c), (int)Model::Lane);
            emit("vecbuf_wave", vecbuf_program(0, true, true, true, 0x0c), (int)Model::Wave);
            {
                Options options;
                options.force_model = (int)Model::Lane;
                auto refused = [&](const std::vector<uint32_t>& words, const char* why, const char* what) {
                    Translation t = translate_program({}, fixture(words, false, true), options);
                    expect(!t.ok && t.error.find(why) != std::string::npos, what, t.ok ? "translated" : t.error);
                };
                refused(vecbuf_program(2, true, true, true, 0x0c), "instruction offset that is not a multiple of 4",
                        "computed vector buffer: an instruction offset of 2 is refused");
                refused(vecbuf_program(0, true, true, false, 0x0c), "register offset is not proven a multiple of 4",
                        "computed vector buffer: a register offset without proven alignment is refused");
                refused(vecbuf_program(0, false, true, true, 0x0c), "without a proven zero stride",
                        "computed vector buffer: a stride that is not proven 0 is refused");
                refused(vecbuf_program(0, true, false, true, 0x0c), "without the proven raw bounds check",
                        "computed vector buffer: an OOB_SELECT that is not proven 3 is refused");
                refused(vecbuf_program(0, true, true, true, 0x00), "only raw dword loads",
                        "computed vector buffer: buffer_load_format_x is refused");
                // (review N1) the head's readfirstlane writes sM (s30, the tail's mask): no waterfall proof (wave
                // model: the lane model refuses s30 as a lane mask before)
                options.force_model = (int)Model::Wave;
                refused(vecbuf_program(0, true, true, true, 0x0c, 30), "register offset is not proven a multiple of 4",
                        "computed vector buffer: a waterfall whose readfirstlane writes the loop mask is refused");
            }
            // Pointer-half proof for restored table arguments, including
            // the console's one-user-dword table address with high zero.
            {
                auto words=[&](bool one,int bad,bool spill) {
                    std::vector<uint32_t> w;
                    if (one) w.push_back(sop1(3,12,reg::zero+(bad==3)));
                    if (bad==4) w.push_back(sop2(0x10,4,4,129)); // an edited low address
                    const unsigned high=one?12:5;
                    if (spill) {
                        w.insert(w.end(),{0xd761003fu,0x00011404u,0xd761003fu,0x00011600u|high,
                            0xd760006au,bad==1?0x0001173fu:0x0001153fu,
                            0xd760006bu,bad==1||bad==2?0x0001153fu:0x0001173fu});
                    } else {
                        w.push_back(sop1(3,reg::vcc_lo,bad==1?high:4));
                        w.push_back(sop1(3,reg::vcc_hi,bad==1||bad==2?4:high));
                    }
                    push_sload4(w,0,reg::vcc_lo);
                    w.insert(w.end(),{mov_v(9,173),0xe0702000u,0x80000900u,kEndpgm});
                    return w;
                };
                auto check=[&](bool one,int bad,bool spill,int model,const char* name) {
                    auto w=words(one,bad,spill); Program p=fixture(w,true,true);
                    if (one) p.root_layout[1].num_user_regs=1;
                    Options o;o.force_model=model;
                    auto t=translate_program({},p,o);
                    expect(bad?!t.ok:t.ok,name?name:"bad VCC table half refused",t.error);
                    if (name && t.ok) {
                        std::string file=std::string(argv[1])+"/"+name+".auto.hlsl";
                        FILE* f=nullptr;
                        if (!fopen_s(&f,file.c_str(),"wb")) {const bool ok=fwrite(t.hlsl.data(),1,t.hlsl.size(),f)==t.hlsl.size(); expect(!fclose(f)&&ok,"write VCC pointer fixture",file);}
                        else expect(false,"open VCC pointer fixture",file);
                    }
                };
                check(false,0,false,int(Model::Lane),"vcc_table_pair");
                check(false,0,true,int(Model::Wave),"vcc_table_spill_wave");
                check(true,0,true,int(Model::Wave),"vcc_table_single_wave");
                check(true,0,false,int(Model::Wave),"vcc_table_single_direct_wave");
                { auto w=words(true,0,false); Program p=fixture(w,true,true); p.root_layout[1].num_user_regs=1; Options o;o.force_model=int(Model::Lane); auto t=translate_program({},p,o); expect(!t.ok,"one-dword VCC rewrite stays refused in lane model",t.error); }
                for (int b:{1,2,4}) {check(false,b,true,int(Model::Wave),nullptr);check(false,b,false,int(Model::Lane),nullptr);}
                check(true,3,true,int(Model::Wave),nullptr);
                check(true,3,false,int(Model::Lane),nullptr);
            }
            // Strict ordered global floating minimum, not host min() (NaN,
            // signed zero, subnormals); return old bits with GLC and compare
            // both old and final values. Each lane owns a physical word.
            {
                std::vector<uint32_t> w;
                push_sload4(w,0,4);
                auto lit=[&](unsigned r,uint32_t v) { w.push_back(mov_v(r,255)); w.push_back(v); };
                auto access=[&](unsigned op,bool glc=false) {
                    w.push_back(0xdc008000u | (op<<18) | (glc ? 1u<<16 : 0u));
                    w.push_back((8u<<24) | (6u<<16) | (8u<<8) | 4u);
                };
                unsigned row=0;
                auto output=[&] { w.insert(w.end(),{0xe0702000u | row++*256u,0x80000800u}); };
                w.push_back((0x1au<<25)|(4u<<17)|130u);
                w.insert(w.end(),{(0x25u<<25)|(4u<<17)|(4u<<9)|255u,2688u});
                const uint32_t pairs[][2]={{0x80000000,0},{0,0x80000000},{0x7fc12345,0xff800000},{0x3f800000,0x7f812345},
                    {1,0x80000001},{0x80000001,0x807fffff},{0x7f800000,0xff800000},{0x7fc12345,0xffc82143}};
                for (const auto& p:pairs) {
                    lit(8,p[0]); access(28); lit(8,p[1]); access(0x3f,true); output(); access(12); output();
                }
                lit(4,648*4); lit(8,0xff800000); access(0x3f); // 64 contenders, no return
                w.push_back(kEndpgm);
                emit("global_fmin_lane",w,int(Model::Lane));
                emit("global_fmin_wave",w,int(Model::Wave));
                emit("global_fmin_paired",w,int(Model::Paired),true);
            }
            // One lane per 16-byte input. s[6:7] carries the title base. Read each width into
            // v[8:11], then select the last component to catch swapped or truncated vectors.
            std::vector<uint32_t> global;
            push_sload4(global, 0, 4);
            global.push_back((0x1au << 25) | (3u << 17) | (0u << 9) | 132u); // v3 = v0 << 4
            auto access = [&](unsigned op, int displacement, unsigned addr = 3, unsigned scalar = 6) {
                global.push_back(0xdc008000u | (op << 18) | (displacement & 0xfff));
                global.push_back((8u << 24) | (scalar << 16) | (8u << 8) | addr);
            };
            unsigned row = 0;
            auto output_word = [&](unsigned vgpr) {
                global.insert(global.end(), {0xe0702000u | (row++ * 256), 0x80000000u | vgpr << 8});
            };
            const unsigned opcodes[] = {8, 9, 10, 11, 12, 13, 15, 14};
            const unsigned last[] = {0, 0, 0, 0, 0, 1, 2, 3};
            const int disp[] = {3, 3, 2, 2, 0, 0, 0, 0};
            for (unsigned i = 0; i < 8; ++i) {
                access(opcodes[i], disp[i]);
                output_word(8 + last[i]);
            }
            // The last legal dword, a partial vector, an unaligned word and an address below the window.
            global.push_back(mov_v(4, 255)); global.push_back(3068);
            access(12, 0, 4); output_word(8);
            access(13, 0, 4); output_word(8);
            access(12, 1); output_word(8);
            global.push_back(mov_v(4, 128));
            access(12, -4, 4); output_word(8);
            // Same low dword, unrelated high word, then an overlapping vector address and result.
            global.push_back(mov_v(8, 6)); global.push_back(mov_v(9, 137));
            access(14, 0, 8, 125); output_word(8);
            global.push_back(mov_v(8, 6)); global.push_back(mov_v(9, 7));
            access(14, 16, 8, 125); output_word(11);
            // Returning atomic, one dword per lane, away from all the load and store ranges.
            global.push_back((0x1au << 25) | (4u << 17) | 130u);  // v4 = v0 << 2
            global.push_back((0x25u << 25) | (4u << 17) | (4u << 9) | 255u);
            global.push_back(2048);
            global.push_back(mov_v(8, 135)); // +7
            access(0x32, 0, 4);
            global[global.size()-2] |= 1u << 16;
            output_word(8);
            // No-return atomic add. All 64 lanes contend for a separate word.
            global.push_back(mov_v(4, 255)); global.push_back(2560);
            global.push_back(mov_v(8, 129)); // +1
            access(0x32, 0, 4);
            // Write to the second half of the aperture. Equal instruction addresses across widths
            // are avoided by exercising one width per run of the fixture.
            for (unsigned i = 0; i < 4; ++i) global.push_back(mov_v(8+i, 256));
            for (unsigned i = 0; i < 4; ++i) {
                auto words = global;
                const unsigned ops[] = {28, 29, 31, 30};
                access(ops[i], 1024);
                // A two-dword store partially beyond the window must leave both canaries intact.
                global.push_back(mov_v(4, 255)); global.push_back(3068);
                access(29, 0, 4);
                // A wide scalar load overlaps its own base and uses both low-bit masks.
                global.push_back(sop2(0x10, 16, 6, 131)); global.push_back(sop1(3, 17, 7)); // base low |= 3
                global.push_back(sop1(3, 18, 151)); // offset 23, aligned down to 20
                const size_t scalar_load = global.size();
                global.insert(global.end(), {0xf4100408, (18u << 25) | 0x1fffff}); // x16, imm -1 -> -4
                global.push_back(mov_v(8, 31));
                global.insert(global.end(), {0xe0702000u | (15 * 256), 0x80000800});
                size_t pc = global.size();
                global.push_back(sop1(0x1f, 20, 0));
                global.insert(global.end(), {0x8014ff14,0}); // low += literal distance to the table
                global.push_back(sop1(4, 24, 20));
                global.push_back(sop1(3, 26, 192)); // 64 bytes
                global.insert(global.end(), {sop1(3, 27, 255), 0x31016fac});
                global.push_back((0x1au << 25) | (3u << 17) | 130u); // v3 = lane << 2
                global.insert(global.end(), {0xe0301004, 0x80060803}); // table[lane+1], including OOB
                global.push_back(mov_v(1,255)); global.push_back(4096); // offen in v1, beyond the 12-bit immediate
                global.insert(global.end(), {0xe0703000u, 0x80000800});
                global.insert(global.end(), {0xf400070au, 125u << 25 | 8u}); // s28 = *(s[20:21]+8)
                global.push_back(mov_v(8, 28));
                global.insert(global.end(), {0xe0703000u | 256u, 0x80000800});
                global.push_back(mov_v(4, 140)); // low address +12 crosses the synthetic directory split
                access(14, 0, 4);
                global.insert(global.end(), {0xe0703000u | 512u, 0x80000b00});
                // Rows beyond the 12-bit MUBUF immediate use an explicit byte-offset register.
                auto literal = [&](unsigned r, uint32_t v) { global.push_back(mov_v(r,255)); global.push_back(v); };
                auto check_row = [&](unsigned r, unsigned value, unsigned index = 0) {
                    global.push_back(mov_v(40,256+index));
                    literal(41,r*256);
                    global.insert(global.end(), {0xe0703000u,0x80000028u | (value<<8)});
                };
                auto atomic = [&](unsigned opcode, bool returning) {
                    access(opcode,0,4);
                    if (returning) global[global.size()-2] |= 1u<<16;
                };
                global.push_back((0x1au<<25) | (4u<<17) | 130u); // lane << 2
                global.insert(global.end(), {(0x25u<<25) | (4u<<17) | (4u<<9) | 255u, 2688});
                const uint32_t cases[][2] = {
                    {0x80000000,0}, {0,0x80000000}, {0x7fc12345,0x7f800000}, {0x3f800000,0x7f812345},
                    {0x80000001,1}, {0x807fffff,0x80000001}, {0xff800000,0x7f800000}, {0x7fc12345,0xffc82143}
                };
                unsigned result_row=19;
                for (const auto& pair:cases) {
                    literal(8,pair[0]); access(28,0,4); // seed this lane's physical word
                    literal(8,pair[1]); atomic(0x40,true); check_row(result_row++,8);
                    access(12,0,4); check_row(result_row++,8);
                }
                literal(4,650*4); literal(8,1); atomic(0x33,true);
                global.push_back((0x1bu<<25) | (9u<<17) | (8u<<9) | 191u); // prior & 63
                literal(8,1); check_row(35,8,9); // every prior residue must appear
                literal(4,651*4); literal(8,3); atomic(0x33,false); check_row(36,8);
                literal(4,648*4); literal(8,0x7f800000); atomic(0x40,true);
                global.push_back((0x16u<<25) | (8u<<17) | (8u<<9) | 159u); // prior >> 31
                literal(4,649*4); atomic(0x33,false); // exactly one lane saw the original negative number
                literal(4,648*4); literal(8,0x3f800000); atomic(0x40,false); check_row(37,8);
                global.insert(global.end(), {0xf4100403u,125u<<25}); // s[16:31], starts before the directory split
                global.push_back(mov_v(8,31)); check_row(38,8);
                global.insert(global.end(), {0xf4100403u,(125u<<25)|3060u}); // only three words mapped
                global.push_back(mov_v(8,16)); check_row(39,8);
                global.insert(global.end(), {0xf40c1903u,125u<<25}); // s[100:107] includes both VCC words
                global.push_back(mov_v(8,107)); check_row(40,8);
                global.push_back(kEndpgm);
                global[pc+2] = uint32_t(global.size() - pc - 1) * 4;
                for (unsigned j = 0; j < 16; ++j) global.push_back(0xba000807u + j*147u);
                std::string name = "global_proof" + std::to_string(i+1);
                emit((name + "_lane").c_str(), global, (int)Model::Lane);
                emit((name + "_wave").c_str(), global, (int)Model::Wave);
                if (i == 3) {
                    // Same address, offset, output and independent GPU reference,
                    // but move the numerical pair into VCC before the x16 load.
                    // Relative PC/table displacement is unchanged (both move).
                    auto vcc = global;
                    vcc[scalar_load] = (vcc[scalar_load] & ~63u) | (reg::vcc_lo / 2u);
                    vcc.insert(vcc.begin() + scalar_load, sop1(4, reg::vcc_lo, 16));
                    emit("global_vcc_lane", vcc, (int)Model::Lane);
                    emit("global_vcc_wave", vcc, (int)Model::Wave);
                    // A genuine comparison mask is not a numeric pointer.
                    // Replace the move by a native vector comparison.
                    vcc[scalar_load] = 0x7d840681u;
                    Options opts;
                    opts.force_model = (int)Model::Lane;
                    auto bad = translate_program({}, fixture(vcc, false, true), opts);
                    expect(!bad.ok, "scalar load through VCC lane mask refused");
                }
                global = std::move(words);
            }
            std::vector<uint32_t> scc;
            std::vector<uint32_t> cost;
            push_sload4(cost, 0, 4);
            cost.push_back(sop2(0x1e,20,10,134)); // group x << 6
            cost.push_back((0x25u << 25) | 20); // v0 = group base + local x
            cost.push_back(mov_v(4,256));
            for (unsigned k=0;k<16;++k) {
                cost.insert(cost.end(),{(0x1bu << 25) | (4u<<17) | (4u<<9) | 255u, 1020});
                cost.insert(cost.end(),{0xdc308000u,0x04060004u}); // dword at s[6:7] + v4 -> v4
            }
            store(cost,4);
            emit("raw_cost_lane",cost,(int)Model::Lane);
            push_sload4(scc, 0, 4);
            // Store both outcomes of the uniform comparison in different groups.
            scc.push_back(sopc(0x0a, 10, 129));            // s_cmp_lt_u32 s10, 1 (group X)
            scc.push_back(sop2(0x26, 20, 2, 132));         // s_mul_i32 s20, s2, 4 (opaque UAV size, no SCC write)
            scc.push_back(sop2(0x0a, 21, 129, 130));       // s_cselect_b32 s21, 1, 2
            scc.push_back(sop2(0x10, 20, 4, 129));         // s_or_b32 s20, s4, 1 (opaque pointer, SCC = 1)
            scc.push_back(sop2(0x0a, 22, 132, 136));       // s_cselect_b32 s22, 4, 8
            scc.push_back(sop2(0x0e, 20, 1, 128));         // s_and_b32 s20, s1, 0 (opaque UAV word, SCC = 0)
            scc.push_back(sop2(0x0a, 23, 144, 160));       // s_cselect_b32 s23, 16, 32
            scc.push_back(sop2(0x10, 21, 21, 22));
            scc.push_back(sop2(0x10, 21, 21, 23));
            scc.push_back(mov_v(2, 21));
            scc.push_back(0xd7460001u);                   // v_lshl_add_u32 v1, s10, 6, v0
            scc.push_back((256u << 18) | (134u << 9) | 10u);
            store(scc, 2, 1);
            emit("scc_proof_lane", scc, (int)Model::Lane);
            emit("scc_proof_wave", scc, (int)Model::Wave);

            std::vector<uint32_t> cmp;
            push_sload4(cmp, 0, 4);
            auto select_bit = [&](uint32_t dst, uint32_t mask, uint32_t bit) {
                cmp.insert(cmp.end(), {0xd5010000u | dst, (mask << 18) | ((128u + bit) << 9) | 128u});
            };
            auto mov_s_lit = [&](uint32_t dst, uint32_t value) {
                cmp.insert(cmp.end(), {sop1(3, dst, 255), value});
            };
            cmp.push_back(0x34020088u);                  // v_lshlrev_b32 v1, 8, v0
            cmp.push_back(mov_v(2, 9));                  // v_mov_b32 v2, s9
            push_vop3_cmp(cmp, 0xe4, 8, 8, 257);         // v_cmp_gt_u64 s[8:9], s[8:9], v[1:2]
            select_bit(3, 8, 1);
            mov_s_lit(21, 0x00100000u);
            push_vop3_cmp(cmp, 0x8c, 20, 21, 256, 1);    // v_cmp_gt_i16 s[20:21], s21.hi, v0
            select_bit(4, 20, 2);
            mov_s_lit(20, 0x00200000u);
            push_vopc_sdwa(cmp, 0xc4, 20, 20, 0, 5);    // v_cmp_gt_u32 s[20:21], s20 WORD_1, v0
            select_bit(5, 20, 4);
            cmp.push_back(sop1(3, 20, 160));              // s_mov_b32 s20, 1 << 5 (negative zero class)
            push_vop3_cmp(cmp, 0x88, 20, 256, 20, 0, 1); // v_cmp_class_f32 s[20:21], -v0, s20
            select_bit(6, 20, 8);
            cmp.push_back(0x7d8a0080u);                  // v_cmp_ne_u32 vcc, 0, v0
            cmp.insert(cmp.end(), {0xd5010001u, (reg::vcc_lo << 18) | (193u << 9) | 128u});
            cmp.push_back(mov_v(2, 193));                 // v_mov_b32 v2, -1
            push_vop3_cmp(cmp, 0xf2, reg::exec_lo, reg::exec_lo, 257);
            cmp.push_back(sop1(4, 20, reg::exec_lo));      // save and restore EXEC to store falses too
            cmp.push_back(sop1(4, reg::exec_lo, 193));
            select_bit(7, 20, 16);
            for (uint32_t src = 4; src <= 7; src++)       // v_or_b32 v3, v3, v<src>
                cmp.push_back(0x38060103u | (src << 9));
            store(cmp, 3);
            emit("cmp_proof_wave", cmp, (int)Model::Wave);

            // The cross-lane classes in the wave model and in both per-lane forms (README.md 11.11-11.14), as fixed
            // encodings with a partial EXEC: forms the console compiler does not choose on demand. References:
            // gpu_proofs.hlsli dpp_proof / lane_proof (an independent reading of the ISA, wave64 and wave32).
            for (bool w32 : {false, true}) {
                const char* sfx = w32 ? "32" : "64";
                const uint32_t exec_lo = 0xF0F0FF3Eu, exec_hi = 0x7FFE0FF1u;
                auto sop1w = [&](std::vector<uint32_t>& w, uint32_t op, uint32_t dst, uint32_t src, uint32_t lit = 0, bool has_lit = false) {
                    w.push_back(sop1(op, dst, has_lit ? 255 : src));
                    if (has_lit) w.push_back(lit);
                };
                auto vop3 = [&](std::vector<uint32_t>& w, uint32_t op, uint32_t vdst, uint32_t s0, uint32_t s1, uint32_t s2 = 0, uint32_t opsel = 0) {
                    w.push_back((0x35u << 26) | (op << 16) | (opsel << 11) | vdst);
                    w.push_back((s2 << 18) | (s1 << 9) | s0);
                };
                auto prologue = [&](std::vector<uint32_t>& w) {
                    push_sload4(w, 0, 4);
                    w.insert(w.end(), {(0x0bu << 25) | (1u << 17) | (0u << 9) | 255u, 0x009e3779u});  // v_mul_u32_u24 v1, K, v0
                    w.insert(w.end(), {(0x1du << 25) | (1u << 17) | (1u << 9) | 255u, 0x5a5a1234u});  // v_xor_b32 v1, C, v1
                    w.insert(w.end(), {mov_v(2, 255), 0x55555555u});                                  // v2 = the old value
                    w.push_back(sop2(0x00, 9, 128, 128));  // (s9 = 0: a scalar the forms keep equal)
                };
                auto set_exec = [&](std::vector<uint32_t>& w) {
                    sop1w(w, 3, reg::exec_lo, 0, exec_lo, true);
                    if (!w32) sop1w(w, 3, reg::exec_hi, 0, exec_hi, true);
                };
                auto full_exec = [&](std::vector<uint32_t>& w) { w.push_back(sop1(w32 ? 3 : 4, reg::exec_lo, 193)); };
                auto store_slot = [&](std::vector<uint32_t>& w, uint32_t src, uint32_t slot) {
                    w.insert(w.end(), {0xe0702000u | (slot * 256u), 0x80000000u | (src << 8)});
                };
                // DPP: 16 cases, each v2 = v1 moved across lanes under the partial EXEC, stored at 256 * case
                std::vector<uint32_t> dpp;
                prologue(dpp);
                dpp.insert(dpp.end(), {sop1(3, 10, 255), 0x0f1e2d3cu, sop1(3, 11, 255), 0x8a9b7c6du});  // permlane selectors
                struct Case { uint32_t kind, ctrl, fi, bc, rm, bm; };
                uint32_t sel_rev = 0, sel_mix = 0;
                const uint32_t mix[8] = {1, 1, 0, 7, 3, 3, 4, 2};
                for (uint32_t k = 0; k < 8; k++) sel_rev |= (7u - k) << (3 * k), sel_mix |= mix[k] << (3 * k);
                const Case cases[16] = {
                    {0, 0x111, 0, 0, 0xf, 0xf}, {0, 0x113, 0, 1, 0xf, 0xf}, {0, 0x102, 1, 1, 0xf, 0xf}, {0, 0x125, 1, 0, 0xf, 0xf},
                    {0, 0x140, 0, 1, 0xf, 0xf}, {0, 0x141, 1, 0, 0xf, 0xf}, {0, 0x027, 0, 0, 0xf, 0xf}, {0, 0x111, 0, 1, 0xa, 0x5},
                    {0, 0x123, 1, 0, 0x6, 0xb}, {0, 0x11f, 0, 0, 0xf, 0x9}, {1, sel_rev, 0, 0, 0, 0}, {1, sel_mix, 1, 0, 0, 0},
                    {2, 0, 0, 0, 0, 0}, {3, 0, 1, 0, 0, 0}, {2, 0, 0, 1, 0, 0}, {3, 0, 1, 1, 0, 0},
                };
                for (uint32_t k = 0; k < 16; k++) {
                    const Case& c = cases[k];
                    dpp.insert(dpp.end(), {mov_v(2, 255), 0x55555555u});
                    set_exec(dpp);
                    if (c.kind == 0)
                        dpp.insert(dpp.end(), {mov_v(2, 0xfa), (c.rm << 28) | (c.bm << 24) | (c.bc << 19) | (c.fi << 18) | (c.ctrl << 8) | 1u});
                    else if (c.kind == 1)
                        dpp.insert(dpp.end(), {mov_v(2, c.fi ? 0xea : 0xe9), (c.ctrl << 8) | 1u});
                    else
                        vop3(dpp, c.kind == 2 ? 0x377 : 0x378, 2, 257, 10, 11, c.fi | (c.bc << 1));
                    full_exec(dpp);
                    store_slot(dpp, 2, k);
                }
                dpp.push_back(kEndpgm);
                // DPP8 without fi (translator 62): an inactive source lane reads 0 and the lane's result is written, in a
                // move, inside an ALU operation (v_sub_nc_u32: 0 - old differs from the old value) and in a compare into
                // VCC (0 < old is true where the old rule left the bit 0); with fi as the control. Reference:
                // gpu_proofs.hlsli dpp8_proof.
                std::vector<uint32_t> dpp8;
                prologue(dpp8);
                for (uint32_t k = 0; k < 5; k++) {
                    const uint32_t sel = k == 0 || k == 2 || k == 4 ? sel_rev : sel_mix, fi = k == 3 ? 1u : 0u;
                    dpp8.insert(dpp8.end(), {mov_v(2, 255), 0x55555555u});
                    if (k == 4) {  // a sparse EXEC: one lane of the first group of eight, whole groups empty
                        sop1w(dpp8, 3, reg::exec_lo, 0, 0xF0F00F08u, true);
                        if (!w32) sop1w(dpp8, 3, reg::exec_hi, 0, 0x0000FF00u, true);
                    } else {
                        set_exec(dpp8);
                    }
                    const uint32_t word1 = (sel << 8) | 1u, src0 = fi ? 0xeau : 0xe9u;
                    if (k == 0)
                        dpp8.insert(dpp8.end(), {mov_v(2, src0), word1});
                    else if (k == 2)  // v_cmp_lt_u32 vcc, dpp8(v1), v2
                        dpp8.insert(dpp8.end(), {(0x3eu << 25) | (0xc1u << 17) | (2u << 9) | src0, word1});
                    else  // v_sub_nc_u32 v2, dpp8(v1), v2
                        dpp8.insert(dpp8.end(), {(0x26u << 25) | (2u << 17) | (2u << 9) | src0, word1});
                    full_exec(dpp8);
                    if (k == 2)  // v_cndmask_b32 v2, 0x55555555, v1, vcc
                        dpp8.insert(dpp8.end(), {(0x01u << 25) | (2u << 17) | (1u << 9) | 255u, 0x55555555u});
                    store_slot(dpp8, 2, k);
                }
                dpp8.push_back(kEndpgm);
                // Half add reads a permuted low half, rounds once, preserves the
                // destination's high half and leaves inactive lanes untouched.
                std::vector<uint32_t> dpp_half;
                prologue(dpp_half);
                dpp_half.insert(dpp_half.end(), {(0x25u << 25) | (1u << 17) | 255u, 0x5a5a3c00u});
                const uint32_t hctrl[4] = {0xb1u, 0x4eu, 0x141u, 0x140u};
                for (uint32_t i = 0; i < 4; ++i) {
                    dpp_half.insert(dpp_half.end(), {(0x25u << 25) | (2u << 17) | 255u, 0x55553c80u});
                    set_exec(dpp_half);
                    dpp_half.insert(dpp_half.end(), {(0x32u << 25) | (2u << 17) | (2u << 9) | 0xfau,
                        0xff040001u | (hctrl[i] << 8)});
                    full_exec(dpp_half);
                    store_slot(dpp_half, 2, i);
                }
                dpp_half.push_back(kEndpgm);
                // lanes: readfirstlane (partial and empty EXEC), readlane (constant and scalar index), writelane, a compare
                // into a scalar pair read as a number (s_bcnt1, s_ff1), mbcnt, s_and_saveexec and the restore
                std::vector<uint32_t> lane;
                prologue(lane);
                set_exec(lane);
                lane.push_back(0x7e000000u | (12u << 17) | (2u << 9) | 257u);  // v_readfirstlane_b32 s12, v1
                lane.push_back(sop1(w32 ? 3 : 4, reg::exec_lo, 128));        // EXEC = 0
                lane.push_back(0x7e000000u | (13u << 17) | (2u << 9) | 257u);  // v_readfirstlane_b32 s13, v1 (lane 0)
                full_exec(lane);
                lane.push_back(sop1(3, 16, 128 + (w32 ? 21 : 37)));          // s16 = a lane number
                vop3(lane, 0x360, 14, 257, 128 + (w32 ? 29 : 45));           // v_readlane_b32 s14, v1, 45
                vop3(lane, 0x360, 15, 257, 16);                              // v_readlane_b32 s15, v1, s16
                vop3(lane, 0x361, 2, 12, 128 + 7);                           // v_writelane_b32 v2, s12, 7
                vop3(lane, 0x361, 2, 14, 16);                                // v_writelane_b32 v2, s14, s16
                set_exec(lane);
                push_vop3_cmp(lane, 0xc4, 20, 255, 257);                     // v_cmp_gt_u32 s[20:21], C, v1
                lane.push_back(0x80000000u);
                lane.push_back(sop1(w32 ? 0x0f : 0x10, 22, 20));             // s_bcnt1_i32 s22, s[20:21]
                lane.push_back(sop1(w32 ? 0x13 : 0x14, 23, 20));             // s_ff1_i32 s23, s[20:21]
                full_exec(lane);
                vop3(lane, 0x365, 3, 20, 128);                               // v_mbcnt_lo_u32_b32 v3, s20, 0
                if (!w32) vop3(lane, 0x366, 3, 21, 259);                     // v_mbcnt_hi_u32_b32 v3, s21, v3
                set_exec(lane);
                lane.push_back(sop1(w32 ? 0x3c : 0x24, 24, 20));             // s_and_saveexec s[24:25], s[20:21]
                lane.insert(lane.end(), {(0x25u << 25) | (3u << 17) | (3u << 9) | 255u, 1000u});  // v_add_nc_u32 v3, 1000, v3
                lane.push_back(sop1(w32 ? 3 : 4, reg::exec_lo, 24));         // EXEC = s[24:25]
                lane.insert(lane.end(), {(0x25u << 25) | (3u << 17) | (3u << 9) | 255u, 20000u});  // v3 += 20000 under it
                full_exec(lane);
                const uint32_t outs[6] = {12, 13, 14, 15, 22, 23};
                for (uint32_t k = 0; k < 6; k++) {
                    lane.push_back(mov_v(4, outs[k]));
                    store_slot(lane, 4, k);
                }
                store_slot(lane, 2, 6);
                store_slot(lane, 3, 7);
                lane.push_back(kEndpgm);
                // (translator 161, README.md 5.1b) the lane model with constant lane masks: lane 0 alone computes
                // v2, v_readfirstlane takes it once EXEC is -1, and a branch on the known EXEC 1 is the wave's (the
                // s14 = 60 behind it runs in every lane). Reference: gpu_proofs.hlsli lane0_proof.
                if (!w32) {
                    std::vector<uint32_t> lane0;
                    prologue(lane0);
                    lane0.push_back(sop1(3, 13, 128));                                     // s13 = 0
                    lane0.push_back(sop1(3, 14, 128));                                     // s14 = 0
                    lane0.push_back(sop1(4, reg::exec_lo, 129));                           // EXEC = 1
                    lane0.insert(lane0.end(), {mov_v(2, 255), 0x1234u});                    // v2 = 0x1234 (lane 0)
                    lane0.push_back((0x16u << 25) | (2u << 17) | (2u << 9) | 132u);       // v_lshrrev_b32 v2, 4, v2
                    lane0.push_back(sop1(4, 8, reg::exec_lo));                             // s[8:9] = EXEC
                    full_exec(lane0);
                    lane0.push_back(0x7e000000u | (12u << 17) | (2u << 9) | 258u);         // v_readfirstlane_b32 s12, v2
                    lane0.push_back(sop1(4, reg::exec_lo, 8));                             // EXEC = s[8:9]
                    lane0.push_back(0xbf880002u);                                          // s_cbranch_execz +2
                    lane0.push_back(0x7e000000u | (13u << 17) | (2u << 9) | 258u);         // v_readfirstlane_b32 s13, v2
                    lane0.push_back(sop1(3, 14, 128 + 60));                                // s14 = 60
                    full_exec(lane0);
                    const uint32_t outs0[3] = {12, 13, 14};
                    for (uint32_t k = 0; k < 3; k++) {
                        lane0.push_back(mov_v(4, outs0[k]));
                        store_slot(lane0, 4, k);
                    }
                    store_slot(lane0, 2, 3);
                    lane0.push_back(kEndpgm);
                    emit("lane0_proof64_lane", lane0, (int)Model::Lane);
                }
                for (int m : {(int)Model::Wave, (int)Model::Paired, (int)Model::Hybrid}) {
                    std::string mn = model_name((Model)m);
                    emit(("dpp_proof" + std::string(sfx) + "_" + mn).c_str(), dpp, m, w32);
                    emit(("dpp_half_proof" + std::string(sfx) + "_" + mn).c_str(), dpp_half, m, w32);
                    emit(("dpp8_proof" + std::string(sfx) + "_" + mn).c_str(), dpp8, m, w32);
                    emit(("lane_proof" + std::string(sfx) + "_" + mn).c_str(), lane, m, w32);
                }
            }
        }

        // (translator 74, review S2) translate-only cases of vtz's control-flow walks (else_entry, exec_region with
        // `segment`) and the stage rule of the computed vector buffer load's lane (review S1). The load is
        // buffer_load_dword v8, v5 offen through descriptor words built from data in its block; v5 = (v0 & 31) << 2.
        // Accepted shapes must translate; each refused shape must stop at the alignment proof (or the named stage
        // refusal), and translated (or stopped elsewhere) before the fix that refuses it (noted in README.md).
        {
            enum class Vt { Else, ElseB1, ElseB2, ElseNarrowThenWrite, ElseWiden, ElseWritelane, Segment, SegmentRestore,
                            SegmentAfter, Exec32, PixelAddTid, PixelNoAddTid };
            auto mov_v = [](uint32_t dst, uint32_t src) { return 0x7e000200u | (dst << 17) | src; };
            auto cmpx_gt = [](uint32_t k) { return 0x7c000000u | (0xd4u << 17) | (128u + k); };  // v_cmpx_gt_u32 exec, k, v0
            auto sopp = [](uint32_t op, size_t at, size_t target) {
                return 0xbf800000u | (op << 16) | (uint32_t((int32_t)target - (int32_t)at - 1) & 0xffffu);
            };
            auto vt_program = [&](Vt v) {
                std::vector<uint32_t> w;
                const bool pixel = v == Vt::PixelAddTid || v == Vt::PixelNoAddTid;
                if (!pixel) push_sload4(w, 0, 4);
                // v4 = v0 & 31 (the pixel cases: v4 = 12; a pixel program's v0 is not modelled as an input)
                w.push_back(pixel ? mov_v(4, 140) : (0x1bu << 25) | (4u << 17) | 159u);
                auto offset = [&] { w.push_back((0x1au << 25) | (5u << 17) | (4u << 9) | 130u); };  // v5 = v4 << 2
                auto load = [&] {
                    // descriptor: base s6 (s_mov lit in the pixel cases), word 1 s7 & 0xffff (0x8000ffff keeps
                    // SWIZZLE_ENABLE open), NUM_RECORDS 4096, word 3 raw with OOB_SELECT 3 (ADD_TID set or not)
                    if (pixel) w.insert(w.end(), {sop1(3, 20, 255), 0x1000u, sop1(3, 21, 255),
                                                  v == Vt::PixelAddTid ? 0x80000000u : 0u});
                    else w.insert(w.end(), {sop1(3, 20, 6), sop2(0x0e, 21, 7, 255), 0x0000ffffu});
                    w.insert(w.end(), {sop1(3, 22, 255), 4096u, sop1(3, 23, 255), v == Vt::PixelNoAddTid ? 0x31016facu : 0x31816facu});
                    w.insert(w.end(), {0xe0001000u | (0x0cu << 18), 0x80050805u});    // buffer_load_dword v8, v5, s[20:23], 0 offen
                };
                size_t c = 0, back = 0, loop = 0;
                switch (v) {
                    case Vt::Segment: case Vt::SegmentAfter:
                        w.push_back(sop1(4, 30, 126));                              // s[30:31] = exec
                        offset();                                                    // the segment
                        w.push_back(cmpx_gt(16));
                        if (v == Vt::SegmentAfter) w.push_back(mov_v(5, 130));     // v5 = 2 after the segment
                        w.push_back(sop1(4, 126, 30));                              // exec = s[30:31]
                        load();
                        break;
                    case Vt::SegmentRestore:
                        w.push_back(sop1(4, 30, 126));
                        w.push_back(cmpx_gt(32));
                        w.push_back(mov_v(5, 130));                                 // v5 = 2 in lanes 0..31
                        w.push_back(sop1(4, 126, 30));                              // restored: the segment
                        offset();
                        w.push_back(cmpx_gt(16));
                        w.push_back(sop1(4, 126, 30));
                        load();
                        break;
                    case Vt::Exec32:                                                // a 64-lane program
                        w.push_back(cmpx_gt(32));                                   // lanes 0..31
                        offset();
                        w.push_back(sop1(3, 30, 126));                              // s30 = exec_lo
                        w.push_back(sop1(3, 127, 193));                             // exec_hi = -1: lanes 32..63, v5 unwritten
                        w.push_back(sop1(3, 126, 30));                              // exec_lo = s30
                        load();
                        break;
                    case Vt::PixelAddTid: case Vt::PixelNoAddTid:
                        offset();
                        load();
                        w.push_back(kEndpgm);
                        return w;
                    default: {
                        offset();
                        push_vop3_cmp(w, 0xc4, 12, 144, 256);                       // s[12:13] = 16 > v0
                        if (v == Vt::ElseNarrowThenWrite) {
                            w.push_back(sop1(4, 10, 126));                          // P: s[10:11] = exec
                            w.push_back(cmpx_gt(32));                               // first narrowing
                            w.push_back(mov_v(5, 130));                             // v5 = 2 in lanes 0..31
                            w.push_back(cmpx_gt(16));                               // lanes 16..31 are in the else
                        } else {
                            w.push_back(sop1(0x24, 10, 12));                        // P: s_and_saveexec_b64 s[10:11], s[12:13]
                        }
                        c = w.size();
                        w.push_back(0);                                             // C: s_cbranch_execz E
                        switch (v) {
                            case Vt::ElseB2:                                        // the save in a loop of the then-part
                                loop = w.size();
                                w.push_back(sop1(4, 40, 126));                      // L: s[40:41] = exec
                                w.push_back(mov_v(5, 130));
                                w.push_back(cmpx_gt(8));
                                w.push_back(sopc(0x06, 6, 128));
                                back = w.size();
                                w.push_back(0);                                     // s_cbranch_scc1 L
                                w.push_back(sop1(4, 126, 40));                      // exec = s[40:41] (the second save)
                                break;
                            case Vt::ElseWiden:                                     // T = E_c, but v5 = 2 in every lane
                                w.push_back(sop1(4, 40, 126));                      // s[40:41] = exec
                                w.push_back(sop2(0x11, 126, 126, 193));             // s_or_b64 exec, exec, -1
                                w.push_back(mov_v(5, 130));
                                w.push_back(sop1(4, 126, 40));                      // exec = s[40:41]
                                break;
                            case Vt::ElseWritelane:                                 // v_writelane_b32 v5, s6, 20
                                w.insert(w.end(), {(0x35u << 26) | (0x361u << 16) | 5u, (148u << 9) | 6u});
                                break;
                            default:
                                w.push_back(mov_v(5, 130));                         // v5 = 2 in the then-part's lanes
                        }
                        const size_t e = w.size();
                        w.push_back(sop2(0x15, 126, 10, 126));                      // E: s_andn2_b64 exec, s[10:11], exec
                        w[c] = sopp(0x08, c, e);
                        if (back) w[back] = sopp(0x05, back, loop);
                        load();
                        w.push_back(sop1(4, 126, 10));                              // exec = s[10:11]
                        if (v == Vt::ElseB1) {                                      // back to C with EXEC 0, v5 = 2
                            w.push_back(mov_v(5, 130));
                            w.push_back(sop1(4, 126, 128));
                            w.push_back(sopc(0x06, 6, 128));
                            w.push_back(sopp(0x05, w.size(), c));
                        }
                    }
                }
                w.insert(w.end(), {0xe0702000u, 0x80000000u | (8u << 8)});          // u0[v0] = v8
                w.push_back(kEndpgm);
                return w;
            };
            Options options;
            options.force_model = (int)Model::Lane;
            auto vt_translate = [&](Vt v) {
                const std::vector<uint32_t> words = vt_program(v);  // (the fixture's code is a view of these words)
                Program g = fixture(words, false, true);
                if (v == Vt::PixelAddTid || v == Vt::PixelNoAddTid) {
                    g.stage = HwStage::PS;
                    g.float_mode = 0xc0;
                    g.top_user_dword = 1;
                    g.root_layout = {{0, 0, 1, 0, 0, 0}};
                    g.used.clear();
                }
                Options o = options;
                // (the lane model refuses exec_lo as a number and v_writelane's vector before vtz is reached)
                if (v == Vt::Exec32 || v == Vt::ElseWritelane) o.force_model = (int)Model::Wave;
                return translate_program({}, g, o);
            };
            for (auto [v, what] : {std::pair{Vt::Else, "vtz: offset before an if, load in the else (else_entry)"},
                                   std::pair{Vt::Segment, "vtz: offset written in the saved segment (exec_region)"},
                                   std::pair{Vt::SegmentRestore, "vtz: offset written in a restored segment (exec_region)"}}) {
                Translation t = vt_translate(v);
                expect(t.ok, what, t.error);
            }
            const char* unaligned = "register offset is not proven a multiple of 4";
            for (auto [v, what] : {std::pair{Vt::ElseB1, "vtz refused: c is a branch target (review B1)"},
                                   std::pair{Vt::ElseB2, "vtz refused: the then-part loops back to its save (review B2)"},
                                   std::pair{Vt::ElseNarrowThenWrite, "vtz refused: v written after the first narrowing before c"},
                                   std::pair{Vt::ElseWiden, "vtz refused: a widening EXEC write in the then-part"},
                                   std::pair{Vt::ElseWritelane, "vtz refused: v_writelane of v in the then-part"},
                                   std::pair{Vt::SegmentAfter, "vtz refused: v written after the segment"},
                                   std::pair{Vt::Exec32, "vtz refused: s_mov_b32 EXEC restore in a 64-lane program (review N2)"}}) {
                Translation t = vt_translate(v);
                expect(!t.ok && t.error.find(unaligned) != std::string::npos, what, t.ok ? "translated" : t.error);
            }
            Translation t = vt_translate(Vt::PixelAddTid);
            expect(!t.ok && t.error.find("ADD_TID_ENABLE may add the lane number outside a compute") != std::string::npos,
                   "computed vector buffer: ADD_TID in a pixel program refused by name (review S1)", t.ok ? "translated" : t.error);
            t = vt_translate(Vt::PixelNoAddTid);
            expect(t.ok,
                   "computed vector buffer: ADD_TID proven 0 in a pixel program passes the load", t.error);
        }

        std::string hlsl, err;
        // 6a. Non-SCC descriptor edit (s_mul_i32 on a buffer descriptor word) must preserve live SCC
        {
            std::vector<uint32_t> w;
            push_sload4(w, 0, 4);                // s_load_dwordx4 s[0:3], s[4:5], null
            w.push_back(sopc(0x06, 6, 128));     // s_cmp_eq_u32 s6, 0
            w.push_back(sop2(0x26, 2, 2, 132));  // s_mul_i32 s2, s2, 4  (does not write SCC)
            w.push_back(sop2(0x0a, 8, 129, 130));// s_cselect_b32 s8, 1, 2
            w.push_back(kEndpgm);
            expect(run_lower(w, false, false, hlsl, err), "scc preserved across s_mul_i32 descriptor edit", err);
        }
        // 6b. SCC-writing descriptor edit with unknown result must still refuse subsequent SCC read
        {
            std::vector<uint32_t> w;
            push_sload4(w, 0, 4);                // s_load_dwordx4 s[0:3], s[4:5], null
            w.push_back(sopc(0x06, 6, 128));     // s_cmp_eq_u32 s6, 0
            w.push_back(sop2(0x0e, 1, 1, 129));  // s_and_b32 s1, s1, 1  (writes SCC = (s1 & 1) != 0, unknown)
            w.push_back(sop2(0x0a, 8, 129, 130));// s_cselect_b32 s8, 1, 2
            w.push_back(kEndpgm);
            expect(!run_lower(w, false, false, hlsl, err) && err.find("SCC read after") != std::string::npos,
                   "scc refused after unknown descriptor s_and_b32", err);
        }
        // 6c. SCC-writing descriptor edit with provably zero result (s_and_b32 with 0) yields SCC = 0
        {
            std::vector<uint32_t> w;
            push_sload4(w, 0, 4);                // s_load_dwordx4 s[0:3], s[4:5], null
            w.push_back(sop2(0x0e, 1, 1, 128));  // s_and_b32 s1, s1, 0  (SCC = 0)
            w.push_back(sop2(0x0a, 8, 129, 130));// s_cselect_b32 s8, 1, 2
            w.push_back(kEndpgm);
            // Translator 25: buffer words have host values, so this edit is LOWERED with an exact result (0) and SCC comes
            // from that value instead of the opaque rule's literal: what matters is that the SCC read is accepted.
            expect(run_lower(w, false, false, hlsl, err) && (hlsl.find("scc = false;") != std::string::npos ||
                                                            err.empty()),
                   "scc exact after descriptor s_and_b32 with 0", err);
        }
        // 6d. Pointer edit with provably non-zero OR sets SCC = 1; unknown AND invalidates SCC
        {
            std::vector<uint32_t> w;
            w.push_back(sop2(0x10, 4, 4, 129));  // s_or_b32 s4, s4, 1  (View::Ptr, SCC = 1)
            w.push_back(sop2(0x0a, 8, 129, 130));// s_cselect_b32 s8, 1, 2
            w.push_back(kEndpgm);
            expect(run_lower(w, false, false, hlsl, err) && hlsl.find("scc = true;") != std::string::npos,
                   "scc exact after ptr s_or_b32 with non-zero", err);
        }
        {
            std::vector<uint32_t> w;
            w.push_back(sopc(0x06, 6, 128));     // s_cmp_eq_u32 s6, 0
            w.push_back(sop2(0x0e, 4, 4, 129));  // s_and_b32 s4, s4, 1  (View::Ptr, SCC unknown)
            w.push_back(sop2(0x0a, 8, 129, 130));// s_cselect_b32 s8, 1, 2
            w.push_back(kEndpgm);
            expect(!run_lower(w, false, false, hlsl, err) && err.find("SCC read after") != std::string::npos,
                   "scc refused after ptr s_and_b32", err);
        }
        // 6e. Wave-model overlapping 64-bit compare (wave64 and wave32): snapshots both halves before zeroing dst
        {
            std::vector<uint32_t> w;
            push_vop3_cmp(w, 0xe2, 8, 8, 256);   // v_cmp_eq_u64 s[8:9], s[8:9], v[0:1]
            w.push_back(kEndpgm);
            bool ok = run_lower(w, true, false, hlsl, err);
            size_t p_s8 = hlsl.find("= s8;"), p_s9 = hlsl.find("= s9;"), p_z = hlsl.find("s8 = 0u;");
            expect(ok && p_s8 != std::string::npos && p_s9 != std::string::npos && p_z != std::string::npos && p_s8 < p_z && p_s9 < p_z,
                   "wave64 overlapping v_cmp_eq_u64 snapshot", err);
            ok = run_lower(w, true, true, hlsl, err);
            p_s8 = hlsl.find("= s8;"), p_s9 = hlsl.find("= s9;"), p_z = hlsl.find("s8 = 0u;");
            expect(ok && p_s8 != std::string::npos && p_s9 != std::string::npos && p_z != std::string::npos && p_s8 < p_z && p_s9 < p_z &&
                       hlsl.find("xl_setbit32(s8, l,") != std::string::npos,
                   "wave32 overlapping v_cmp_eq_u64 snapshot", err);
        }
        // 6f. Wave-model overlapping 16-bit integer and f16 (high half + neg) compares
        {
            std::vector<uint32_t> w;
            push_vop3_cmp(w, 0x89, 8, 8, 256);         // v_cmp_lt_i16 s[8:9], s8, v0
            w.push_back(kEndpgm);
            bool ok = run_lower(w, true, false, hlsl, err);
            size_t p_s8 = hlsl.find("= s8;"), p_z = hlsl.find("s8 = 0u;");
            expect(ok && p_s8 != std::string::npos && p_z != std::string::npos && p_s8 < p_z,
                   "wave64 overlapping v_cmp_lt_i16 snapshot", err);
        }
        {
            std::vector<uint32_t> w;
            push_vop3_cmp(w, 0xc9, 8, 9, 256, 1, 1);   // v_cmp_lt_f16 s[8:9], -s9, v0 op_sel:[1,0]
            w.push_back(kEndpgm);
            bool ok = run_lower(w, true, false, hlsl, err);
            size_t p_s9 = hlsl.find("= s9;"), p_z = hlsl.find("s8 = 0u;");
            expect(ok && p_s9 != std::string::npos && p_z != std::string::npos && p_s9 < p_z &&
                       hlsl.find(">> (0x10u & 31u)") != std::string::npos && hlsl.find("(-asfloat(") != std::string::npos,
                   "wave64 overlapping v_cmp_lt_f16 op_sel+neg snapshot", err);
        }
        // 6g. Wave-model overlapping SDWAB compare (v_cmp_eq_u32 s[8:9], s8, v0 src0_sel:WORD_1)
        {
            std::vector<uint32_t> w;
            push_vopc_sdwa(w, 0xc2, 8, 8, 0, 5);       // v_cmp_eq_u32 s[8:9], s8, v0 src0_sel:WORD_1
            w.push_back(kEndpgm);
            bool ok = run_lower(w, true, false, hlsl, err);
            size_t p_s8 = hlsl.find("= s8;"), p_z = hlsl.find("s8 = 0u;");
            expect(ok && p_s8 != std::string::npos && p_z != std::string::npos && p_s8 < p_z &&
                       hlsl.find(">> (0x10u & 31u)") != std::string::npos,
                   "wave64 overlapping v_cmp_eq_u32 SDWA snapshot", err);
        }
        // 6h. Wave-model overlapping v_cmp_class_f32 with neg on src0 and overlapping scalar mask in src1
        {
            std::vector<uint32_t> w;
            push_vop3_cmp(w, 0x88, 8, 256, 8, 0, 1);   // v_cmp_class_f32 s[8:9], -v0, s8
            w.push_back(kEndpgm);
            bool ok = run_lower(w, true, false, hlsl, err);
            size_t p_s8 = hlsl.find("= s8;"), p_z = hlsl.find("s8 = 0u;");
            expect(ok && p_s8 != std::string::npos && p_z != std::string::npos && p_s8 < p_z &&
                       hlsl.find("xl_fclass32(") != std::string::npos,
                   "wave64 overlapping v_cmp_class_f32 snapshot", err);
        }
        // 6i. Wave-model v_cmpx_eq_u64 reading EXEC while narrowing EXEC: snapshots exec_lo/exec_hi before lane loop
        {
            std::vector<uint32_t> w;
            push_vop3_cmp(w, 0xf2, 0, reg::exec_lo, 256);  // v_cmpx_eq_u64 exec, exec, v[0:1]
            w.push_back(kEndpgm);
            bool ok = run_lower(w, true, false, hlsl, err);
            size_t p_lo = hlsl.find("= exec_lo;"), p_hi = hlsl.find("= exec_hi;"), p_loop = hlsl.find("for (uint l = 0u;");
            expect(ok && p_lo != std::string::npos && p_hi != std::string::npos && p_loop != std::string::npos &&
                       p_lo < p_loop && p_hi < p_loop,
                   "wave64 v_cmpx_eq_u64 exec snapshot", err);
        }
        // 6j. An absolute PC value still refuses when a numeric consumer reads it.
        {
            std::vector<uint32_t> w = {
                sop1(0x1f, 8, 0), sop1(0x03, 12, 8), sop2(0x10, 12, 12, 129), kEndpgm
            };
            expect(!run_lower(w, false, false, hlsl, err) && err.find("s_getpc_b64") != std::string::npos,
                   "absolute s_getpc_b64 data refused by name", err);
        }
    }
    printf("xshader_test: %d checks (%zu fixed vectors, %zu table opcodes round-tripped, %zu without an encoder), %d failed\n",
           checks, sizeof kVectors / sizeof kVectors[0], table, skipped, failures);
    return failures ? 1 : 0;
}
