// xshader: container reader. Layout and provenance of every offset: README.md, "Container".
#include "xs_container.h"

#include <algorithm>

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace xs {

namespace {

struct Reader {
    std::span<const uint8_t> d;
    bool ok(uint64_t off, uint64_t n) const { return off <= d.size() && n <= d.size() - off; }
    uint8_t u8(uint64_t off) const { return ok(off, 1) ? d[off] : 0; }
    uint16_t u16(uint64_t off) const { return ok(off, 2) ? (uint16_t)(d[off] | d[off + 1] << 8) : 0; }
    uint32_t u32(uint64_t off) const {
        return ok(off, 4) ? (uint32_t)d[off] | (uint32_t)d[off + 1] << 8 | (uint32_t)d[off + 2] << 16 |
                                (uint32_t)d[off + 3] << 24
                          : 0;
    }
    uint64_t u64(uint64_t off) const { return (uint64_t)u32(off) | (uint64_t)u32(off + 4) << 32; }
};

std::string fmt(const char* f, ...) {
    char buf[256];
    va_list a;
    va_start(a, f);
    vsnprintf(buf, sizeof buf, f, a);
    va_end(a);
    return buf;
}

constexpr uint64_t kAbsent = 0xDEADBEEFDEADBEEFull;
constexpr uint32_t kXdatNativePacked = 0x0d, kXdatNativeRaw = 0x0c;

// ---- inflate (RFC 1951) -------------------------------------------------------------------------------------
struct Bits {
    std::span<const uint8_t> in;
    size_t pos = 0;
    uint32_t acc = 0;
    int cnt = 0;
    bool bad = false;
    uint32_t get(int n) {
        while (cnt < n) {
            if (pos >= in.size()) {
                bad = true;
                return 0;
            }
            acc |= (uint32_t)in[pos++] << cnt;
            cnt += 8;
        }
        uint32_t v = acc & ((1u << n) - 1);
        acc >>= n;
        cnt -= n;
        return n ? v : 0;
    }
};

struct Huff {
    uint16_t count[16] = {}, symbol[288] = {};
    void build(const uint8_t* len, int n) {
        memset(count, 0, sizeof count);
        for (int i = 0; i < n; i++) count[len[i]]++;
        count[0] = 0;
        uint16_t offs[16];
        offs[1] = 0;
        for (int i = 1; i < 15; i++) offs[i + 1] = offs[i] + count[i];
        for (int i = 0; i < n; i++)
            if (len[i]) symbol[offs[len[i]]++] = (uint16_t)i;
    }
    int decode(Bits& b) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; len++) {
            code |= (int)b.get(1);
            int c = count[len];
            if (code - c < first) return symbol[index + (code - first)];
            index += c;
            first += c;
            first <<= 1;
            code <<= 1;
            if (b.bad) break;
        }
        b.bad = true;
        return -1;
    }
};

}  // namespace

bool inflate_zlib(std::span<const uint8_t> in, std::vector<uint8_t>& out, size_t expected) {
    static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    out.clear();
    out.reserve(expected);
    if (in.size() < 6 || (in[0] & 0x0f) != 8 || ((in[0] << 8 | in[1]) % 31) != 0 || (in[1] & 0x20)) return false;
    Bits b{in.subspan(2)};
    for (bool last = false; !last && !b.bad;) {
        last = b.get(1);
        uint32_t type = b.get(2);
        if (type == 0) {
            b.acc = 0, b.cnt = 0;
            if (b.pos + 4 > b.in.size()) return false;
            uint32_t len = b.in[b.pos] | b.in[b.pos + 1] << 8;
            b.pos += 4;
            if (b.pos + len > b.in.size()) return false;
            out.insert(out.end(), b.in.begin() + b.pos, b.in.begin() + b.pos + len);
            b.pos += len;
            continue;
        }
        if (type == 3) return false;
        Huff lit, dist;
        uint8_t lens[320];
        if (type == 1) {
            for (int i = 0; i < 288; i++) lens[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            lit.build(lens, 288);
            for (int i = 0; i < 30; i++) lens[i] = 5;
            dist.build(lens, 30);
        } else {
            int nlen = (int)b.get(5) + 257, ndist = (int)b.get(5) + 1, ncode = (int)b.get(4) + 4;
            if (nlen > 286 || ndist > 30) return false;
            uint8_t cl[19] = {};
            for (int i = 0; i < ncode; i++) cl[order[i]] = (uint8_t)b.get(3);
            Huff codes;
            codes.build(cl, 19);
            for (int i = 0; i < nlen + ndist && !b.bad;) {
                int sym = codes.decode(b);
                if (sym < 0) return false;
                if (sym < 16) {
                    lens[i++] = (uint8_t)sym;
                    continue;
                }
                uint8_t v = 0;
                int rep;
                if (sym == 16) {
                    if (!i) return false;
                    v = lens[i - 1];
                    rep = 3 + (int)b.get(2);
                } else if (sym == 17) {
                    rep = 3 + (int)b.get(3);
                } else {
                    rep = 11 + (int)b.get(7);
                }
                if (i + rep > nlen + ndist) return false;
                while (rep--) lens[i++] = v;
            }
            lit.build(lens, nlen);
            dist.build(lens + nlen, ndist);
        }
        for (;;) {
            int sym = lit.decode(b);
            if (sym < 0 || b.bad) return false;
            if (sym < 256) {
                out.push_back((uint8_t)sym);
            } else if (sym == 256) {
                break;
            } else {
                sym -= 257;
                if (sym >= 29) return false;
                uint32_t len = lbase[sym] + b.get(lext[sym]);
                int ds = dist.decode(b);
                if (ds < 0 || ds >= 30) return false;
                uint32_t d = dbase[ds] + b.get(dext[ds]);
                if (d > out.size()) return false;
                size_t from = out.size() - d;
                for (uint32_t i = 0; i < len; i++) out.push_back(out[from + i]);
            }
        }
    }
    if (b.bad) return false;
    // Adler-32 trailer: checked, because a silently wrong program is worse than a refused one.
    b.acc = 0, b.cnt = 0;
    if (b.pos + 4 <= b.in.size()) {
        uint32_t want = (uint32_t)b.in[b.pos] << 24 | b.in[b.pos + 1] << 16 | b.in[b.pos + 2] << 8 | b.in[b.pos + 3];
        uint32_t s1 = 1, s2 = 0;
        for (uint8_t c : out) {
            s1 = (s1 + c) % 65521;
            s2 = (s2 + s1) % 65521;
        }
        if ((s2 << 16 | s1) != want) return false;
    }
    return expected == 0 || out.size() == expected;
}

bool read_file(const char* path, std::vector<uint8_t>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") || !f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0);
    size_t got = out.empty() ? 0 : fread(out.data(), 1, out.size(), f);
    fclose(f);
    return got == out.size() && !out.empty();
}

const char* hw_stage_name(HwStage s) {
    static const char* n[] = {"LS", "HS", "ES", "GS", "VS", "PS", "CS", "MS", "?"};
    return n[(int)s];
}
const char* root_type_name(uint32_t t) {
    static const char* n[] = {"ROOT_CONSTANT",     "ROOT_DESCRIPTOR_64", "root_type_2",     "DESCRIPTOR_TABLE_RANGE",
                              "IMMEDIATE_SAMPLER", "RESOURCE_HEAP_PTR",  "SAMPLER_HEAP_PTR"};
    return t < 7 ? n[t] : "root_type_?";
}
const char* resource_type_name(uint32_t t) {
    static const char* n[] = {"SRV", "type_1", "CBV", "UAV"};
    return t < 4 ? n[t] : "type_?";
}
const char* resource_class_name(uint32_t t) {
    static const char* n[] = {"SRV", "UAV", "CBV", "Sampler"};
    return t < 4 ? n[t] : "class_?";
}
const char* resource_kind_name(uint32_t k) {
    static const char* n[] = {"Invalid",          "Texture1D",        "Texture2D",      "Texture2DMS",  "Texture3D",
                              "TextureCube",      "Texture1DArray",   "Texture2DArray", "Texture2DMSArray",
                              "TextureCubeArray", "TypedBuffer",      "RawBuffer",      "StructuredBuffer",
                              "CBuffer",          "Sampler",          "TBuffer",        "RTAccelerationStructure",
                              "FeedbackTexture2D", "FeedbackTexture2DArray"};
    return k < 19 ? n[k] : "kind_?";
}

namespace {

// One stage record of the native blob. `p` reads the payload (after the 16-byte "FSSM" header).
bool read_record(const Reader& p, uint64_t rec, HwStage slot_stage, Container& c, bool nested = false) {
    if (!p.ok(rec, 0x54 + 0x34)) {
        c.error = fmt("stage record at %#llx is outside the native blob", rec);
        return false;
    }
    Program g;
    g.record_offset = rec;
    g.stage = slot_stage;
    uint64_t code = p.u64(rec + 0x00), size = p.u64(rec + 0x08);
    if (!p.ok(code, size) || (size & 3)) {
        c.error = fmt("code of record %#llx (%#llx + %#llx) is outside the native blob", rec, code, size);
        return false;
    }
    g.code = p.d.subspan(code, size);
    g.flags = p.u16(rec + 0x14);
    g.wave32 = (g.flags & 0x20) != 0;
    g.top_user_dword = p.u8(rec + 0x16);
    g.spill_base = slot_stage == HwStage::CS ? 16 : 32;  // graphics stages have 32 user registers (README.md, 2b)
    g.uses_fetch_shader = (g.flags & 4) != 0;
    if (g.uses_fetch_shader) g.fetch_reg = p.u8(rec + 0x17);
    uint64_t layout = p.u64(rec + 0x28), used = p.u64(rec + 0x30);
    uint32_t nlayout = p.u32(rec + 0x38), nused = p.u32(rec + 0x3c);
    if (layout == kAbsent) layout = 0, nlayout = 0;
    if (used == kAbsent) used = 0, nused = 0;
    uint8_t stage_byte = p.u8(rec + 0x40);
    if (stage_byte != (uint8_t)slot_stage && slot_stage != HwStage::MS)
        g.notes.push_back(fmt("stage byte %u differs from the slot's stage", stage_byte));
    g.float_mode = p.u32(rec + 0x44);
    g.lds_bytes = p.u32(rec + 0x4c);
    uint32_t regs = p.u32(rec + 0x50);
    g.num_vgprs = regs & 0x3ff;
    g.num_sgprs = regs >> 20 & 0xff;
    if (nlayout > 4096 || nused > 4096 || !p.ok(layout, 20ull * nlayout) || !p.ok(used, 20ull * nused)) {
        c.error = fmt("binding tables of record %#llx are outside the native blob", rec);
        return false;
    }
    for (uint32_t i = 0; i < nlayout; i++) {
        uint64_t e = layout + 20ull * i;
        g.root_layout.push_back({p.u32(e), p.u32(e + 4), p.u32(e + 8), p.u32(e + 12), p.u8(e + 16), p.u8(e + 17)});
    }
    for (uint32_t i = 0; i < nused; i++) {
        uint64_t e = used + 20ull * i;
        g.used.push_back({p.u8(e), p.u8(e + 1), p.u32(e + 4), p.u32(e + 8), p.u32(e + 12), p.u8(e + 16), p.u8(e + 17),
                          p.u8(e + 18)});
    }
    // After the common record (0x54 bytes): symbol table, then a block with the compiler's descriptor-load list.
    uint64_t e = rec + 0x54;
    uint64_t symbols = p.u64(e + 0x0c);
    uint32_t nsym = p.u32(e + 0x14), symbytes = p.u32(e + 0x18);
    if (nsym >= 1 && symbols != kAbsent && p.ok(symbols, symbytes) && symbytes >= 20ull * nsym) {
        // entries of 20 bytes (code offset, name offset, size, ..., u16 name length at +18), then the names
        // without terminators. Confirmed for one entry; more than one entry has not been seen.
        uint64_t names = symbols + 20ull * nsym + p.u32(symbols + 4);
        uint32_t len = p.u16(symbols + 18);
        if (p.ok(names, len) && names + len <= symbols + symbytes)
            g.name.assign((const char*)p.d.data() + names, len);
        if (nsym > 1) g.notes.push_back(fmt("%u entry symbols, only the first is read", nsym));
    }
    uint64_t extra = p.u64(e + 0x1c);
    if (extra != kAbsent && p.ok(extra, 0x18)) {
        uint64_t loads = p.u64(extra + 0x08);
        uint32_t bytes = p.u32(extra + 0x10);
        if (loads != kAbsent && p.ok(loads, bytes) && bytes % 16 == 0) {
            for (uint32_t i = 0; i < bytes / 16; i++) {
                uint64_t l = loads + 16ull * i;
                g.loads.push_back({p.u32(l), p.u8(l + 5), p.u8(l + 6), p.u32(l + 8), p.u32(l + 12)});
            }
        } else if (loads != kAbsent) {
            g.notes.push_back(fmt("descriptor-load list at %#llx (%u bytes) not understood", loads, bytes));
        }
    }
    if (slot_stage == HwStage::CS) {
        g.pgm_rsrc2 = p.u32(e + 0x24);
        for (int i = 0; i < 3; i++) g.threads[i] = p.u32(e + 0x28 + 4 * i);
    } else if (slot_stage == HwStage::VS && !nested && p.ok(e + 0x18c, 4)) {
        // inputs: 32 entries of 5 bytes at +0x24, count at +0xc4; outputs: 32 of 6 bytes at +0xc8, count at +0x188
        uint32_t nin = p.u32(e + 0xc4), nout = p.u32(e + 0x188);
        for (uint32_t i = 0; i < nin && i < 32; i++) {
            uint64_t a = e + 0x24 + 5ull * i;
            g.vs_in.push_back({p.u8(a), p.u8(a + 1), p.u8(a + 2), p.u8(a + 3), p.u8(a + 4)});
        }
        // clip and cull distances: the exported vectors pos1/pos2 hold the signature's SV_ClipDistance (2) and
        // SV_CullDistance (3) rows component by component (proven by an own pair, tests\gfx\interp2.hlsl)
        uint32_t first = 0xffffffffu;
        for (auto& el : c.osg)
            if (el.sysval == 2 || el.sysval == 3) first = std::min(first, el.reg);
        for (auto& el : c.osg)
            if ((el.sysval == 2 || el.sysval == 3) && el.reg - first < 2)
                for (int q = 0; q < 4; q++)
                    if (el.mask >> q & 1) {
                        uint32_t i = (el.reg - first) * 4 + q;
                        g.vs_out_cntl |= (el.sysval == 2 ? 1u : 0x100u) << i;
                        g.vs_out_cntl |= 1u << (22 + (el.reg - first));
                    }
        for (uint32_t i = 0; i < nout && i < 32; i++) {
            uint64_t a = e + 0xc8 + 6ull * i;
            g.vs_out.push_back({p.u8(a), p.u8(a + 1), p.u8(a + 2)});
            if (p.u8(a + 5)) g.notes.push_back("vertex output with 16-bit float packing flags");
        }
    } else if (slot_stage == HwStage::PS && p.ok(e + 0x14c + 8 * 404ull, 1)) {
        // inputs: 32 entries of 8 bytes at +0x24, count at +0x124; hardware words from +0x128; export patches
        uint32_t nin = p.u32(e + 0x124);
        for (uint32_t i = 0; i < nin && i < 32; i++) {
            uint64_t a = e + 0x24 + 8ull * i;
            g.ps_in.push_back({p.u8(a), p.u8(a + 1), p.u8(a + 2), p.u8(a + 3), p.u8(a + 4), p.u8(a + 5), p.u8(a + 6), p.u8(a + 7)});
        }
        g.ps_input_addr = p.u32(e + 0x134);
        g.db_shader_control = p.u32(e + 0x138);
        g.pos_float_location = p.u32(e + 0x140);
        g.patch_dwords = p.u32(e + 0x148);
        for (int m = 0; m < 8; m++) {
            uint64_t a = e + 0x14c + 404ull * m;  // u32 offset, then 10 format variants of 10 dwords
            g.patches[m].offset_dwords = (int32_t)p.u32(a);
            for (int k = 0; k < 10; k++) g.patches[m].full[k] = p.u32(a + 4 + 9 * 40 + 4 * k);
        }
    } else {
        g.notes.push_back("stage data (signature registers, hardware state) not decoded yet");
    }
    if (nested) g.name = "(copy shader of the geometry program)";
    c.programs.push_back(std::move(g));
    // A geometry program carries its "copy shader" (hardware stage VS: reads the vertices the GS program wrote
    // to the ring buffer and exports them) as a whole record inside its stage data, at +0x88.
    if (slot_stage == HwStage::GS && !nested) {
        uint64_t copy = rec + 0x88;
        if (p.ok(copy, 0x54 + 0x34) && p.u8(copy + 0x40) == (uint8_t)HwStage::VS && p.u64(copy) != kAbsent &&
            p.ok(p.u64(copy), p.u64(copy + 8)) && p.u64(copy + 8) != 0)
            return read_record(p, copy, HwStage::VS, c, true);
        c.programs.back().notes.push_back("no copy shader found at +0x88");
    }
    return true;
}

bool read_native(Container& c) {
    Reader n{c.native};
    if (n.u32(0) != 0x4D535346 /* "FSSM" */) {
        c.error = "native blob does not start with FSSM";
        return false;
    }
    if (n.u32(4) != 0x101) {
        c.error = fmt("native blob version %#x is not the known 0x101", n.u32(4));
        return false;
    }
    uint64_t payload = n.u64(8);
    if (!n.ok(0x10, payload)) {
        c.error = "native blob shorter than its payload size";
        return false;
    }
    Reader p{std::span<const uint8_t>(c.native).subspan(0x10, payload)};
    if (p.u64(0) != 6) {
        c.error = fmt("native blob: %llu graphics slots, known is 6", p.u64(0));
        return false;
    }
    // Slot table: LS HS ES GS VS PS at +0x08.., mesh at +0x48, compute at +0x60 (GS and CS confirmed with the
    // samples; the others are the old layer's reading and wait for samples of ours).
    static const struct {
        HwStage s;
        uint32_t off;
    } slots[] = {{HwStage::LS, 0x08}, {HwStage::HS, 0x10}, {HwStage::ES, 0x18}, {HwStage::GS, 0x20},
                 {HwStage::VS, 0x28}, {HwStage::PS, 0x30}, {HwStage::MS, 0x48}, {HwStage::CS, 0x60}};
    for (auto& s : slots) {
        uint64_t rec = p.u64(s.off);
        if (rec == kAbsent) continue;
        if (!read_record(p, rec, s.s, c)) return false;
    }
    if (c.programs.empty()) c.error = "native blob holds no program";
    return !c.programs.empty();
}

}  // namespace

// ---- offline pipelines --------------------------------------------------------------------------------------
//
// Layouts read from the SDK's ACO cooker output for programs of ours (xdxc appends it to a container as part
// ACCC: an XPSF directory with the packet, the pipeline metadata, the code and the stage metadata, the same
// blobs the title passes to Deserialize*PipelineStateX), each field checked by changing one thing in the HLSL:
//
// state packet, compute (7 dwords): [0] 0x4005CF0x header, [1] 0x6C090102, [2] 0, [3] threads x | y << 16,
//   [4] threads z | bit 20 wave32, [5] COMPUTE_PGM_RSRC1, [6] COMPUTE_PGM_RSRC2
// stage metadata: u32 0x403, u32 size - 20, u32 code size in dwords, u32 x3, then 32-byte records:
//   tag 0x41 used resource: the 20-byte entry of the container's used-resource table, then u32 -1, u32 0
//   tag 0x42 descriptor kind: u32 0, u8 1, u8 class, u8 DXIL kind, u8 0, u32 register, u32 space (no code offset)
//   tag 0x43 the 16-byte shader hash (the operands of the leading v_nop_xbox_data), then the end
bool read_offline_compute(std::span<const uint8_t> code, std::span<const uint8_t> meta, std::span<const uint8_t> packet, Container& c) {
    c = Container{};
    auto u32 = [](std::span<const uint8_t> b, size_t o) {
        uint32_t v;
        memcpy(&v, b.data() + o, 4);
        return v;
    };
    if (packet.size() != 28 || (u32(packet, 0) & 0xfffffff0u) != 0x4005CF00u || u32(packet, 4) != 0x6C090102u) {
        c.error = "state packet is not the compute packet of an offline pipeline";
        return false;
    }
    if (meta.size() < 0x18 + 24 || u32(meta, 0) != 0x403 || u32(meta, 4) + 20 != meta.size()) {
        c.error = "stage metadata of an unknown kind";
        return false;
    }
    if ((size_t)u32(meta, 8) * 4 > code.size() || code.size() % 4) {
        c.error = "stage metadata names more code than there is";
        return false;
    }
    Program g;
    g.offline = true;
    g.stage = HwStage::CS;
    g.name = "offline";
    g.threads[0] = u32(packet, 12) & 0xffff, g.threads[1] = u32(packet, 12) >> 16, g.threads[2] = u32(packet, 16) & 0xffff;
    g.wave32 = (u32(packet, 16) >> 20 & 1) != 0;
    uint32_t rsrc1 = u32(packet, 20);
    g.pgm_rsrc2 = u32(packet, 24);
    g.ieee_mode = (rsrc1 & (1u << 23)) != 0;
    g.dx10_clamp = (rsrc1 & (1u << 21)) != 0;
    g.float_mode = rsrc1 >> 12 & 0xff;
    g.fp16_ovfl = (rsrc1 & (1u << 26)) != 0;  // COMPUTE_PGM_RSRC1.FP16_OVFL (mesa registers/gfx10.json)
    g.lds_bytes = (g.pgm_rsrc2 >> 15 & 0x1ff) * 512;  // LDS_SIZE in 128-dword granules
    if (!g.threads[0] || !g.threads[1] || !g.threads[2]) {
        c.error = "state packet with an empty thread group";
        return false;
    }
    bool end = false;
    for (size_t o = 0x18; o + 4 <= meta.size() && !end;) {
        uint32_t tag = u32(meta, o);
        if (tag == 0x43) {
            if (o + 20 > meta.size()) break;
            memcpy(c.hash, meta.data() + o + 4, 16);
            c.has_hash = end = true;
            break;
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
        } else if (tag != 0x42) {
            c.error = "stage metadata with a record of unknown kind";
            return false;
        }
        o += 32;
    }
    if (!end) {
        c.error = "stage metadata without its hash";
        return false;
    }
    synthesize_root_layout(g, g.pgm_rsrc2 >> 1 & 0x1f);
    c.native.assign(code.begin(), code.begin() + (size_t)u32(meta, 8) * 4);
    g.code = std::span<const uint8_t>(c.native.data(), c.native.size());
    g.num_sgprs = 0, g.num_vgprs = 0;
    c.programs.push_back(std::move(g));
    return true;
}

// The root layout of an offline program is not in its metadata: each used resource says where its root argument
// arrives. A table takes one user dword, a root descriptor two; root constants run to the next argument (the
// translator declares only the constants the code reads).
void synthesize_root_layout(Program& g, uint32_t user_sgpr) {
    std::vector<uint32_t> starts;
    for (auto& u : g.used)
        if (u.root_type != 4) starts.push_back(u.user_dword);
    for (auto& u : g.used) {
        bool dup = false;
        for (auto& rl : g.root_layout) dup = dup || (rl.root_slot == u.root_slot && rl.root_type == u.root_type && rl.user_dword == u.user_dword);
        if (dup) continue;
        RootLayout rl{};
        rl.root_type = u.root_type, rl.user_dword = u.user_dword, rl.root_slot = u.root_slot, rl.base_register = u.lower_bound;
        rl.table_offset_dwords = u.root_type == 3 ? 0 : u.table_offset_dwords;
        if (u.root_type == 4) rl.num_user_regs = 0;
        else if (u.root_type == 1) rl.num_user_regs = 2;
        else if (u.root_type == 0) {
            uint32_t next = u.user_dword < 16 ? std::max<uint32_t>(user_sgpr, u.user_dword + 1) : u.user_dword + 16;
            for (uint32_t s : starts)
                if (s > u.user_dword && s < next) next = s;
            rl.num_user_regs = next - u.user_dword;
        } else rl.num_user_regs = 1;
        g.root_layout.push_back(rl);
        g.top_user_dword = (uint16_t)std::max<uint32_t>(g.top_user_dword, rl.user_dword + rl.num_user_regs);
    }
}

bool read_container(std::vector<uint8_t> file, Container& c) {
    c = Container{};
    c.file = std::move(file);
    Reader f{c.file};
    if (f.u32(0) != 0x43425844 /* "DXBC" */ || c.file.size() < 32) {
        c.error = "not a DXBC container";
        return false;
    }
    memcpy(c.digest, c.file.data() + 4, 16);
    uint32_t nparts = f.u32(28);
    if (!f.ok(32, 4ull * nparts)) {
        c.error = "part table outside the file";
        return false;
    }
    const Part* dxil = nullptr;
    for (uint32_t i = 0; i < nparts; i++) {
        uint32_t off = f.u32(32 + 4 * i);
        if (!f.ok(off, 8) || !f.ok(off + 8ull, f.u32(off + 4))) {
            c.error = fmt("part %u outside the file", i);
            return false;
        }
        Part part{};
        memcpy(part.fourcc, c.file.data() + off, 4);
        part.offset = off + 8;
        part.size = f.u32(off + 4);
        c.parts.push_back(part);
    }
    for (auto& part : c.parts) {
        bool in = !memcmp(part.fourcc, "ISG1", 4), out = !memcmp(part.fourcc, "OSG1", 4);
        if (in || out) {
            // u32 count, u32 8, then 32 bytes per element: stream, name offset, semantic index, system value,
            // component type, register, u8 mask, u8 read/write mask, u16, min precision
            Reader s{std::span<const uint8_t>(c.file).subspan(part.offset, part.size)};
            uint32_t n = s.u32(0);
            for (uint32_t i = 0; i < n && i < 64 && s.ok(8 + 32ull * i, 32); i++) {
                uint64_t a = 8 + 32ull * i;
                SigElement el;
                for (uint64_t q = s.u32(a + 4); s.ok(q, 1) && s.u8(q); q++) el.name.push_back((char)s.u8(q));
                el.index = s.u32(a + 8), el.sysval = s.u32(a + 12), el.comp_type = s.u32(a + 16), el.reg = s.u32(a + 20);
                el.mask = s.u8(a + 24);
                (in ? c.isg : c.osg).push_back(el);
            }
        }
        if (!memcmp(part.fourcc, "DXIL", 4) && !dxil) dxil = &part;
        if (!memcmp(part.fourcc, "HASH", 4) && part.size >= 20) {
            memcpy(c.hash, c.file.data() + part.offset + 4, 16);
            c.has_hash = true;
        }
    }
    if (!dxil) {
        c.error = "no DXIL part";
        return false;
    }
    Reader d{std::span<const uint8_t>(c.file).subspan(dxil->offset, dxil->size)};
    c.program_version = d.u32(0);
    // DXIL program header (0x18 bytes: version, size in dwords, "DXIL", bitcode version, offset, size), then the
    // console's index of what else lies in the part.
    if (d.u32(0x18) != 0x54414458 /* "XDAT" */) {
        c.error = "DXIL part without XDAT index: a plain PC shader, no precompiled program";
        return false;
    }
    uint32_t count = d.u32(0x1c);
    if (count > 64 || !d.ok(0x24, 12ull * count)) {
        c.error = "XDAT index outside the part";
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        XdatEntry e{d.u32(0x24 + 12 * i), d.u32(0x28 + 12 * i), d.u32(0x2c + 12 * i)};
        if (!d.ok(e.offset, e.size)) {
            c.error = fmt("XDAT entry %u outside the part", i);
            return false;
        }
        c.xdat.push_back(e);
    }
    for (auto& e : c.xdat) {
        auto blob = d.d.subspan(e.offset, e.size);
        Reader b{blob};
        if (e.kind == kXdatNativePacked) {
            if (b.u32(0) != 0x48434258 /* "XBCH" */ || b.u32(4) != 3) {
                c.error = fmt("packed native blob: magic %#x version %u, known is XBCH 3", b.u32(0), b.u32(4));
                return false;
            }
            uint64_t packed = b.u64(8), unpacked = b.u64(16);
            if (!b.ok(0x18, packed) || unpacked > (64u << 20)) {
                c.error = "packed native blob: sizes outside the entry";
                return false;
            }
            if (!inflate_zlib(blob.subspan(0x18, packed), c.native, unpacked)) {
                c.error = "packed native blob: zlib stream does not unpack to the stated size";
                return false;
            }
            return read_native(c);
        }
        if (e.kind == kXdatNativeRaw) {
            c.native.assign(blob.begin(), blob.end());
            return read_native(c);
        }
    }
    c.error = "XDAT index lists no native program (kinds 0x0c, 0x0d)";
    return false;
}

}  // namespace xs
