// rt_walk.cpp: our top-level builder, the format validator and the CPU traversal over console BVHs (rt_walk.h).
#include "rt_walk.h"

#include <algorithm>
#include <cstdarg>
#include <functional>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <set>

namespace xl::rt {
namespace {

using detail::f2u;
using detail::u2f;

uint32_t rd(const uint8_t* base, uint64_t va) { uint32_t v; std::memcpy(&v, base + (va - kArenaBase), 4); return v; }
float rdf(const uint8_t* base, uint64_t va) { return u2f(rd(base, va)); }
void wr(uint8_t* base, uint64_t va, uint32_t v) { std::memcpy(base + (va - kArenaBase), &v, 4); }
void wrf(uint8_t* base, uint64_t va, float f) { wr(base, va, f2u(f)); }

struct Box {
    float lo[3] = {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()};
    float hi[3] = {-std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
    void add(const float p[3]) { for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], p[k]); hi[k] = std::max(hi[k], p[k]); } }
    void add(const Box& b) { for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], b.lo[k]); hi[k] = std::max(hi[k], b.hi[k]); } }
    bool empty() const { return lo[0] > hi[0]; }
    double area() const {
        if (empty()) return 0;
        double d[3] = {double(hi[0]) - lo[0], double(hi[1]) - lo[1], double(hi[2]) - lo[2]};
        return d[0] * d[1] + d[1] * d[2] + d[2] * d[0];
    }
};

// ---- compressed local space of a bottom level (the header's compression word) ----
struct LocalSpace {
    bool scaled = false, translated = false;
    uint32_t rot = 0;
    double scale[3] = {1, 1, 1};   // object -> local (applied after rotation and centring)
    float center[3] = {0, 0, 0};
    double R[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
};

void rotation_matrix(uint32_t q, double R[3][3]) {
    // quantised rotation: three angles in steps of 22.5 degrees, Z * Y * X (the SDK's convention, own code)
    const float cs[5] = {1.0f, 0.92387953f, 0.70710678f, 0.38268343f, 0.0f};
    auto cx = cs[q & 3], sx = cs[4 - (q & 3)], cy = cs[(q >> 2) & 3], sy = cs[4 - ((q >> 2) & 3)], cz = cs[(q >> 4) & 3],
         sz = cs[4 - ((q >> 4) & 3)];
    double X[3][3] = {{1, 0, 0}, {0, cx, sx}, {0, -sx, cx}};
    double Y[3][3] = {{cy, 0, -sy}, {0, 1, 0}, {sy, 0, cy}};
    double Z[3][3] = {{cz, sz, 0}, {-sz, cz, 0}, {0, 0, 1}};
    double YX[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) YX[i][j] = Y[i][0] * X[0][j] + Y[i][1] * X[1][j] + Y[i][2] * X[2][j];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) R[i][j] = Z[i][0] * YX[0][j] + Z[i][1] * YX[1][j] + Z[i][2] * YX[2][j];
}

LocalSpace local_space(const uint8_t* base, uint64_t blas) {
    LocalSpace ls;
    uint32_t c = rd(base, blas + fmt::kHdrCompression);
    ls.scaled = (c & 0x80000000u) != 0;
    ls.translated = (c & 0x40000000u) != 0;
    ls.rot = (c >> 24) & 0x3F;
    if (ls.scaled)
        for (int k = 0; k < 3; ++k) ls.scale[k] = std::ldexp(1.0, int((c >> (8 * k)) & 0xFF) - 127);
    if (ls.translated)
        for (int k = 0; k < 3; ++k) {
            float lo = rdf(base, blas + fmt::kHdrBounds + 4 * k), hi = rdf(base, blas + fmt::kHdrBounds + 12 + 4 * k);
            ls.center[k] = (lo > 0.0f || hi < 0.0f) ? (lo + hi) * 0.5f : 0.0f;
        }
    if (ls.rot) rotation_matrix(ls.rot, ls.R);
    return ls;
}

// local (as stored in the leaves) -> object
void local_to_object(const LocalSpace& ls, const float in[3], double out[3]) {
    double v[3];
    for (int k = 0; k < 3; ++k) v[k] = double(in[k]) / ls.scale[k] + ls.center[k];
    for (int k = 0; k < 3; ++k) out[k] = ls.R[0][k] * v[0] + ls.R[1][k] * v[1] + ls.R[2][k] * v[2];  // R^T v
}

bool invert34(const float m[12], double w[12]) {
    double a[3][3], t[3];
    for (int r = 0; r < 3; ++r) { for (int k = 0; k < 3; ++k) a[r][k] = m[r * 4 + k]; t[r] = m[r * 4 + 3]; }
    double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
                 a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (det == 0) return false;
    double inv[3][3] = {
        {(a[1][1] * a[2][2] - a[1][2] * a[2][1]) / det, (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det, (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det},
        {(a[1][2] * a[2][0] - a[1][0] * a[2][2]) / det, (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det, (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det},
        {(a[1][0] * a[2][1] - a[1][1] * a[2][0]) / det, (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det, (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det}};
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) w[r * 4 + k] = inv[r][k];
        w[r * 4 + 3] = -(inv[r][0] * t[0] + inv[r][1] * t[1] + inv[r][2] * t[2]);
    }
    return true;
}

// world bounds of an instance: the bottom level's object bounds (header) through the object-to-world matrix,
// rounded outward
Box instance_bounds(const uint8_t* base, uint64_t blas, const float m[12]) {
    Box b;
    float lo[3], hi[3];
    for (int k = 0; k < 3; ++k) { lo[k] = rdf(base, blas + fmt::kHdrBounds + 4 * k); hi[k] = rdf(base, blas + fmt::kHdrBounds + 12 + 4 * k); }
    if (lo[0] > hi[0]) return b;
    for (int c = 0; c < 8; ++c) {
        double p[3] = {(c & 1) ? hi[0] : lo[0], (c & 2) ? hi[1] : lo[1], (c & 4) ? hi[2] : lo[2]};
        float q[3];
        for (int r = 0; r < 3; ++r) q[r] = float(m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3]);
        b.add(q);
    }
    for (int k = 0; k < 3; ++k) {
        float pad = 1e-6f * std::max(1.0f, std::max(std::fabs(b.lo[k]), std::fabs(b.hi[k])));
        b.lo[k] -= pad;
        b.hi[k] += pad;
    }
    return b;
}

void write_box32(uint8_t* base, uint64_t node, int slot, uint32_t ptr, const Box& b) {
    wr(base, node + 4 * slot, ptr);
    uint64_t at = node + fmt::kBoxBounds + 24 * slot;
    for (int k = 0; k < 3; ++k) { wrf(base, at + 4 * k, b.lo[k]); wrf(base, at + 12 + 4 * k, b.hi[k]); }
}

}  // namespace

BvhMemory arena_memory(uint8_t* base) {
    return {[](void* ctx, uint64_t a, uint32_t bytes) -> const void* {
                if (a < kArenaBase || a + bytes > kArenaBase + kArenaReserve) return nullptr;
                return static_cast<uint8_t*>(ctx) + (a - kArenaBase);
            },
            base};
}

// ---------------------------------------------------------------------------------------------------------
// top-level builder
uint64_t build_tlas(uint8_t* base, uint64_t at, const Scene& s, const std::vector<ArenaBlas>& blas) {
    const uint32_t n = uint32_t(s.instances.size());
    std::vector<Box> ib(n);
    std::vector<uint32_t> order(n);
    for (uint32_t i = 0; i < n; ++i) {
        ib[i] = instance_bounds(base, blas[s.instances[i].blas].address, s.instances[i].m);
        order[i] = i;
    }
    // four-wide tree: a node takes up to 4 groups, made by two levels of binned SAH splits over centroids
    struct Node { uint32_t child[4]; bool leaf[4]; int count = 0; };
    std::vector<Node> nodes;
    std::vector<uint32_t> parent;  // parent node index per node (root: ~0)
    auto split2 = [&](uint32_t* first, uint32_t cnt) -> uint32_t {
        // returns the size of the left part (1 .. cnt-1)
        Box cb;
        for (uint32_t i = 0; i < cnt; ++i) {
            float c[3];
            for (int k = 0; k < 3; ++k) c[k] = ib[first[i]].empty() ? 0.0f : 0.5f * (ib[first[i]].lo[k] + ib[first[i]].hi[k]);
            cb.add(c);
        }
        double best = 1e300;
        int bax = 0;
        uint32_t bpos = cnt / 2;
        for (int ax = 0; ax < 3; ++ax) {
            std::sort(first, first + cnt, [&](uint32_t a, uint32_t b) {
                return ib[a].lo[ax] + ib[a].hi[ax] < ib[b].lo[ax] + ib[b].hi[ax] || (ib[a].lo[ax] + ib[a].hi[ax] == ib[b].lo[ax] + ib[b].hi[ax] && a < b);
            });
            std::vector<double> left(cnt);
            Box acc;
            for (uint32_t i = 0; i < cnt; ++i) { acc.add(ib[first[i]]); left[i] = acc.area() * (i + 1); }
            Box racc;
            for (uint32_t i = cnt - 1; i >= 1; --i) {
                racc.add(ib[first[i]]);
                double cost = left[i - 1] + racc.area() * (cnt - i);
                if (cost < best) { best = cost; bax = ax; bpos = i; }
            }
        }
        std::sort(first, first + cnt, [&](uint32_t a, uint32_t b) {
            return ib[a].lo[bax] + ib[a].hi[bax] < ib[b].lo[bax] + ib[b].hi[bax] || (ib[a].lo[bax] + ib[a].hi[bax] == ib[b].lo[bax] + ib[b].hi[bax] && a < b);
        });
        return bpos;
    };
    // recursive construction into `nodes`; returns node index
    std::vector<Box> nbox;
    auto build = [&](auto&& self, uint32_t* first, uint32_t cnt, uint32_t par) -> uint32_t {
        uint32_t me = uint32_t(nodes.size());
        nodes.push_back({});
        parent.push_back(par);
        nbox.push_back({});
        std::vector<std::pair<uint32_t*, uint32_t>> groups;
        if (cnt <= 4) {
            for (uint32_t i = 0; i < cnt; ++i) groups.push_back({first + i, 1});
        } else {
            uint32_t l = split2(first, cnt);
            uint32_t ll = l >= 2 ? split2(first, l) : l;
            uint32_t rr = (cnt - l) >= 2 ? split2(first + l, cnt - l) : (cnt - l);
            if (ll < l) { groups.push_back({first, ll}); groups.push_back({first + ll, l - ll}); }
            else groups.push_back({first, l});
            if (rr < cnt - l) { groups.push_back({first + l, rr}); groups.push_back({first + l + rr, cnt - l - rr}); }
            else groups.push_back({first + l, cnt - l});
        }
        Box total;
        for (size_t g = 0; g < groups.size(); ++g) {
            Node& nd = nodes[me];
            if (groups[g].second == 1) {
                nd.child[g] = *groups[g].first;
                nd.leaf[g] = true;
                total.add(ib[*groups[g].first]);
            } else {
                uint32_t c = self(self, groups[g].first, groups[g].second, me);
                nodes[me].child[g] = c;
                nodes[me].leaf[g] = false;
                total.add(nbox[c]);
            }
            nodes[me].count = int(g + 1);
        }
        nbox[me] = total;
        return me;
    };
    if (n) build(build, order.data(), n, ~0u);
    const uint32_t nb = uint32_t(nodes.size());
    // layout: header | parent table (one dword per 64-byte slot from the elements on) | instances | box nodes
    const uint64_t slots_after = uint64_t(n) * 2 + uint64_t(nb) * 2;
    const uint64_t table = (slots_after * 4 + 63) & ~63ull;
    const uint64_t elems = 64 + table, nodes_off = elems + uint64_t(n) * 128, size = nodes_off + uint64_t(nb) * 128;
    std::memset(base + (at - kArenaBase), 0, size_t(size));
    auto inst_ptr = [&](uint32_t i) { return uint32_t(((elems + 128ull * i) >> 6) << 3) | fmt::kInstance; };
    auto box_ptr = [&](uint32_t b) { return uint32_t(((nodes_off + 128ull * b) >> 6) << 3) | fmt::kBox32; };
    auto set_parent = [&](uint32_t child_ptr, uint32_t parent_ptr) {
        uint64_t slot = child_ptr >> 3;
        uint64_t off = 64 + 4 * (slot - elems / 64);
        wr(base, at + off, parent_ptr);
        wr(base, at + off + 4, parent_ptr);  // second slot of a 128-byte node
    };
    for (uint64_t i = 0; i < slots_after; ++i) wr(base, at + 64 + 4 * i, fmt::kInvalid);
    for (uint32_t b = 0; b < nb; ++b) {
        uint64_t node = at + nodes_off + 128ull * b;
        const Node& nd = nodes[b];
        Box none;
        for (int c = 0; c < 4; ++c) {
            if (c >= nd.count) { write_box32(base, node, c, fmt::kInvalid, none); continue; }
            uint32_t p = nd.leaf[c] ? inst_ptr(nd.child[c]) : box_ptr(nd.child[c]);
            write_box32(base, node, c, p, nd.leaf[c] ? ib[nd.child[c]] : nbox[nd.child[c]]);
            set_parent(p, box_ptr(b));
            if (nd.leaf[c]) wr(base, at + elems + 128ull * nd.child[c] + fmt::kInstParent, box_ptr(b));
        }
    }
    if (nb) set_parent(box_ptr(0), fmt::kInvalid);
    // instance nodes
    for (uint32_t i = 0; i < n; ++i) {
        const Instance& in = s.instances[i];
        uint64_t node = at + elems + 128ull * i;
        uint64_t bl = blas[in.blas].address;
        for (int k = 0; k < 12; ++k) wrf(base, node + 4 * k, in.m[k]);
        wr(base, node + fmt::kInstIdMask, (in.id & 0xFFFFFF) | (in.mask << 24));
        wr(base, node + fmt::kInstContribFlags, (in.contrib & 0xFFFFFF) | (in.flags << 24));
        // world -> local of the bottom level: local = C (R (W x) - c)
        LocalSpace ls = local_space(base, bl);
        double w[12];
        if (!invert34(in.m, w)) std::memset(w, 0, sizeof w);
        double L[3][4];
        for (int r = 0; r < 3; ++r) {
            for (int k = 0; k < 4; ++k) L[r][k] = ls.R[r][0] * w[k] + ls.R[r][1] * w[4 + k] + ls.R[r][2] * w[8 + k];
            L[r][3] -= ls.center[r];
            for (int k = 0; k < 4; ++k) L[r][k] *= ls.scale[r];
        }
        float Lf[3][4];
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 4; ++k) Lf[r][k] = float(L[r][k]);
        bool identity = Lf[0][0] == 1 && Lf[1][1] == 1 && Lf[2][2] == 1 && Lf[0][1] == 0 && Lf[0][2] == 0 && Lf[1][0] == 0 &&
                        Lf[1][2] == 0 && Lf[2][0] == 0 && Lf[2][1] == 0;
        uint32_t root = rd(base, bl + fmt::kHdrRoot);
        uint32_t packed = root == fmt::kInvalid ? 0x3FFFFFFFu : (root & 0x3FFFFFFFu);
        if (identity) packed |= fmt::kInstRootIdentityRotation;
        if (ls.scaled) packed |= fmt::kInstRootScaledLocal;
        wr(base, node + fmt::kInstRoot, packed);
        wr(base, node + fmt::kInstBlas, uint32_t(bl >> 8));
        const float pk[12] = {Lf[0][3], Lf[1][3], Lf[2][3], Lf[0][0], Lf[0][1], Lf[0][2], Lf[1][0], Lf[1][1], Lf[1][2], Lf[2][0], Lf[2][1], Lf[2][2]};
        for (int k = 0; k < 12; ++k) wrf(base, node + fmt::kInstWorldToObject + 4 * k, pk[k]);
        wr(base, node + fmt::kInstIndex, i);
        wr(base, node + fmt::kInstCompression, rd(base, bl + fmt::kHdrCompression));
    }
    // header
    Box all;
    for (const Box& b : ib) all.add(b);
    wr(base, at + fmt::kHdrFlags, fmt::kVersion);
    wr(base, at + fmt::kHdrSize64, uint32_t(size / 64 - 1));
    wr(base, at + fmt::kHdrCrc, 0);
    wr(base, at + fmt::kHdrCount, n);
    for (int k = 0; k < 3; ++k) { wrf(base, at + fmt::kHdrBounds + 4 * k, all.lo[k]); wrf(base, at + fmt::kHdrBounds + 12 + 4 * k, all.hi[k]); }
    wr(base, at + fmt::kHdrNodes, uint32_t(nodes_off));
    wr(base, at + fmt::kHdrPrimRemap, 0);
    wr(base, at + fmt::kHdrRoot, nb ? box_ptr(0) : fmt::kInvalid);
    wr(base, at + fmt::kHdrElements, uint32_t(elems));
    wr(base, at + fmt::kHdrParents, 64);
    wr(base, at + fmt::kHdrCompression, fmt::kUnscaledExponents);
    return size;
}

// ---------------------------------------------------------------------------------------------------------
// validator
namespace {

struct Checker {
    const uint8_t* base;
    uint64_t bvh;
    uint64_t size;
    std::vector<std::string>& errors;
    BvhStats& st;
    std::set<uint64_t> seen;
    int64_t parent_off;
    size_t e0 = errors.size();
    struct LeafRef { int refs = 0; Box stored_union; std::vector<Box> stored; Box content; uint32_t ptr = 0; };
    std::map<uint64_t, LeafRef> leaf_refs;  // by slot * 4 + triangle
    std::set<uint64_t> leaf_seen;  // table: entry(slot) at bvh + 4 * (slot - parent_off)
    void err(const char* f, ...) {
        if (errors.size() > 40) return;
        char b[512];
        va_list a;
        va_start(a, f);
        std::vsnprintf(b, sizeof b, f, a);
        va_end(a);
        errors.push_back(b);
    }
    bool header(bool bottom) {
        uint32_t flags = rd(base, bvh + fmt::kHdrFlags);
        if ((flags & fmt::kFlagVersionMask) != fmt::kVersion) err("version %u, expected 6", flags & 0xFFFF);
        if (((flags & fmt::kFlagBottom) != 0) != bottom) err("bottom-level flag %d, expected %d", (flags & fmt::kFlagBottom) != 0, bottom);
        if (flags & (fmt::kFlagCompressed | fmt::kFlagCompressedGpu | fmt::kFlagDehydrated)) err("flags %#x: compressed or dehydrated (not traversable)", flags);
        size = (uint64_t(rd(base, bvh + fmt::kHdrSize64)) + 1) * 64;
        st.bytes = size;
        uint32_t e = rd(base, bvh + fmt::kHdrElements), nodes = rd(base, bvh + fmt::kHdrNodes);
        int32_t p = int32_t(rd(base, bvh + fmt::kHdrParents));
        if (e % 64 || e >= size + 64 || nodes > size) err("offsets: elements %#x nodes %#x size %#llx", e, nodes, (unsigned long long)size);
        parent_off = int64_t(e / 64) - p / 4;
        if (p % 4) err("parent table offset %d not dword-aligned", p);
        return errors.size() == e0;
    }
    uint32_t parent_of(uint32_t child) {
        int64_t idx = int64_t(child >> 3) - parent_off;
        if (idx * 4 < 0 || uint64_t(idx * 4) + 4 > size) { err("parent entry of %#x lies outside the structure (%lld)", child, (long long)(idx * 4)); return fmt::kInvalid; }
        return rd(base, bvh + uint64_t(idx) * 4);
    }
    bool mark(uint32_t ptr, uint32_t slots) {
        uint64_t s0 = ptr >> 3;
        if ((s0 + slots) * 64 > size) { err("node %#x beyond the structure's %llu bytes", ptr, (unsigned long long)size); return false; }
        for (uint32_t i = 0; i < slots; ++i)
            if (!seen.insert(s0 + i).second) { err("node %#x reached twice (or overlaps another)", ptr); return false; }
        return true;
    }
    void box_of(uint32_t ptr, int c, float lo[3], float hi[3]) {
        uint64_t node = bvh + uint64_t(ptr >> 3) * 64;
        if ((ptr & 7) == fmt::kBox16) {
            uint32_t w[3];
            for (int i = 0; i < 3; ++i) w[i] = rd(base, node + 16 + 12 * c + 4 * i);
            uint32_t h[6] = {w[0] & 0xFFFF, w[0] >> 16, w[1] & 0xFFFF, w[1] >> 16, w[2] & 0xFFFF, w[2] >> 16};
            for (int k = 0; k < 3; ++k) { lo[k] = detail::half_to_float(h[k]); hi[k] = detail::half_to_float(h[3 + k]); }
        } else {
            for (int k = 0; k < 3; ++k) { lo[k] = rdf(base, node + 16 + 24 * c + 4 * k); hi[k] = rdf(base, node + 16 + 24 * c + 12 + 4 * k); }
        }
    }
};

struct LeafSrc { const Blas* src; LocalSpace ls; std::vector<std::vector<uint8_t>> found; float tol; };

// content bounds of a subtree (in the structure's own space), checking along the way
// Returns what the parent's box must contain: for a box node the union of its own stored child boxes, for an
// instance its world bounds; for a leaf nothing (a leaf may be referenced by several boxes when the builder splits
// triangles spatially: checked at the end from all its references, see finish_leaves).
Box walk_check(Checker& ck, uint32_t ptr, uint32_t parent, int depth, LeafSrc* leaves, const std::function<Box(uint32_t)>* inst,
               const Box* stored_by_parent) {
    Box content;
    ck.st.depth = std::max<uint32_t>(ck.st.depth, depth);
    uint32_t kind = ptr & 7;
    if (ptr >> fmt::kPointerBits) { ck.err("child pointer %#x has bits 29..31 set", ptr); return content; }
    uint64_t node = ck.bvh + uint64_t(ptr >> 3) * 64;
    if (kind == fmt::kBox16 || kind == fmt::kBox32) {
        if (!ck.mark(ptr, kind == fmt::kBox32 ? 2 : 1)) return content;
        (kind == fmt::kBox16 ? ck.st.box16 : ck.st.box32)++;
        uint32_t par = ck.parent_of(ptr);
        if (par != parent) ck.err("parent table: node %#x names %#x, its parent is %#x", ptr, par, parent);
        for (int c = 0; c < 4; ++c) {
            uint32_t cp = rd(ck.base, node + 4 * c);
            if (cp == fmt::kInvalid) continue;
            float lo[3], hi[3];
            ck.box_of(ptr, c, lo, hi);
            Box stored_c;
            stored_c.add(lo);
            stored_c.add(hi);
            Box sub = walk_check(ck, cp, ptr, depth + 1, leaves, inst, &stored_c);
            if (!sub.empty())
                for (int k = 0; k < 3; ++k)
                    if (lo[k] > sub.lo[k] || hi[k] < sub.hi[k]) {
                        ck.err("box %d of node %#x [%g %g] does not contain child %#x [%g %g] on axis %d", c, ptr, lo[k], hi[k], cp, sub.lo[k], sub.hi[k], k);
                        break;
                    }
            content.add(stored_c);
        }
        return content;
    }
    if (kind == fmt::kInstance) {
        if (!ck.mark(ptr, 2)) return content;
        ck.st.instances++;
        uint32_t par = rd(ck.base, node + fmt::kInstParent);
        if (par != parent) ck.err("instance %#x: parent field %#x, its parent is %#x", ptr, par, parent);
        uint32_t tpar = ck.parent_of(ptr);
        if (tpar != parent) ck.err("parent table: instance %#x names %#x, its parent is %#x", ptr, tpar, parent);
        return inst ? (*inst)(ptr) : content;
    }
    if (kind <= fmt::kTri3) {
        uint32_t gf = rd(ck.base, node + fmt::kLeafGeomFlags), p0 = rd(ck.base, node + fmt::kLeafPrim0), p1 = rd(ck.base, node + fmt::kLeafPrim1);
        uint32_t remap = rd(ck.base, node + fmt::kLeafRemap);
        bool quad = (gf & fmt::kGeomQuad) != 0;
        // what a test of this pointer reaches: kind 0 = triangle 0 and, in a quad, triangle 1 as well (the
        // traversal adds it); kind 1 = triangle 1 alone (the offline builder points at it when a spatial split put
        // only that triangle into a box, and for leaves that hold a single triangle as triangle 1). Kinds 2 and 3
        // are not used by the SDK's builders.
        // (a leaf with one triangle may hold it as triangle 1, with its primitive at +56: the offline builder does)
        if (kind > 1) ck.err("leaf pointer %#x of kind %u", ptr, kind);
        uint64_t slot = ptr >> 3;
        bool fresh[2] = {false, false};
        for (uint32_t t = kind; t <= ((kind == 0 && quad) ? 1u : kind) && t < 2; ++t) {
            auto& ref = ck.leaf_refs[slot * 4 + t];
            ref.refs++;
            ref.ptr = uint32_t(slot << 3) | t;
            if (stored_by_parent) { ref.stored.push_back(*stored_by_parent); ref.stored_union.add(*stored_by_parent); }
            if (ref.refs > 1) ck.st.split_refs++;
            else fresh[t] = true;
        }
        if (ck.leaf_seen.insert(slot).second) {
            if (!ck.mark(uint32_t(slot << 3), 1)) return Box{};
            ck.st.leaves++;
            if (quad) ck.st.quads++;
        }
        float V[5][3];
        for (int v = 0; v < 5; ++v)
            for (int k = 0; k < 3; ++k) V[v][k] = rdf(ck.base, node + 12 * v + 4 * k);
        static const int kTri[2][3] = {{0, 1, 2}, {1, 3, 2}};
        for (int t = 0; t < 2; ++t) {
            if (!fresh[t]) continue;  // each triangle of a leaf is checked once, at its first reference
            Box tb;
            for (int v = 0; v < 3; ++v) tb.add(V[kTri[t][v]]);
            ck.leaf_refs[slot * 4 + t].content = tb;
            uint32_t prim = t ? p1 : p0;
            if (prim == fmt::kPrimIgnoreLeaf) continue;
            if (!leaves) continue;
            uint32_t g = gf >> 8;
            if (g >= leaves->src->geoms.size()) { ck.err("leaf %#x: geometry index %u out of range", ptr, g); continue; }
            const Geometry& geo = leaves->src->geoms[g];
            if (prim >= geo.idx.size() / 3) { ck.err("leaf %#x: primitive %u of geometry %u out of range", ptr, prim, g); continue; }
            if (((gf & 1) != 0) != geo.opaque) ck.err("leaf %#x: opaque bit %u, geometry %u is %s", ptr, gf & 1, g, geo.opaque ? "opaque" : "not opaque");
            if (leaves->found[g][prim]++) ck.err("geometry %u primitive %u in two leaves", g, prim);
            // the remap names which of the hardware triangle's vertices carry barycentric I (= source vertex 1)
            // and J (= source vertex 2); the third must be source vertex 0
            uint32_t rb = (remap >> (8 * t)) & 0xF;
            int I = rb & 3, J = (rb >> 2) & 3;
            if (I > 2 || J > 2 || I == J) { ck.err("leaf %#x triangle %d: remap %#x", ptr, t, rb); continue; }
            int K = 3 - I - J;
            double hw[3][3];
            for (int v = 0; v < 3; ++v) local_to_object(leaves->ls, V[kTri[t][v]], hw[v]);
            const int want[3] = {K, I, J};  // source vertex s sits at hardware position want[s]
            for (int sv = 0; sv < 3; ++sv) {
                const float* p = &geo.v[geo.idx[prim * 3 + sv] * 3];
                for (int k = 0; k < 3; ++k)
                    if (std::fabs(hw[want[sv]][k] - p[k]) > leaves->tol) {
                        ck.err("leaf %#x triangle %d (geometry %u primitive %u): vertex %d is (%g %g %g), source (%g %g %g)", ptr, t, g, prim, sv,
                               hw[want[sv]][0], hw[want[sv]][1], hw[want[sv]][2], p[0], p[1], p[2]);
                        sv = 3;
                        break;
                    }
            }
            // winding of the hardware triangle against the source triangle
            double e1[3], e2[3], s1[3], s2[3];
            for (int k = 0; k < 3; ++k) {
                e1[k] = hw[1][k] - hw[0][k]; e2[k] = hw[2][k] - hw[0][k];
                const float* a = &geo.v[geo.idx[prim * 3] * 3];
                s1[k] = geo.v[geo.idx[prim * 3 + 1] * 3 + k] - a[k];
                s2[k] = geo.v[geo.idx[prim * 3 + 2] * 3 + k] - a[k];
            }
            double nh[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
            double ns[3] = {s1[1] * s2[2] - s1[2] * s2[1], s1[2] * s2[0] - s1[0] * s2[2], s1[0] * s2[1] - s1[1] * s2[0]};
            if (nh[0] * ns[0] + nh[1] * ns[1] + nh[2] * ns[2] < 0) ck.st.winding_flips++;
        }
        return Box{};
    }
    ck.err("node %#x of kind %u in this structure", ptr, kind);
    return content;
}

// leaves: a leaf referenced once must lie inside its box; a split leaf must overlap each of its boxes and lie
// inside their union
void finish_leaves(Checker& ck) {
    for (auto& [slot, ref] : ck.leaf_refs) {
        if (ref.content.empty() || ref.stored.empty()) continue;
        const Box& c = ref.content;
        if (ref.refs == 1) {
            const Box& b = ref.stored[0];
            for (int k = 0; k < 3; ++k)
                if (b.lo[k] > c.lo[k] || b.hi[k] < c.hi[k]) {
                    ck.err("leaf %#x [%g %g] is not inside its box [%g %g] on axis %d", ref.ptr, c.lo[k], c.hi[k], b.lo[k], b.hi[k], k);
                    break;
                }
            continue;
        }
        for (const Box& b : ref.stored)
            for (int k = 0; k < 3; ++k)
                if (b.lo[k] > c.hi[k] || b.hi[k] < c.lo[k]) { ck.err("split leaf %#x: a box of it does not even overlap it on axis %d", ref.ptr, k); break; }
        for (int k = 0; k < 3; ++k)
            if (ref.stored_union.lo[k] > c.lo[k] || ref.stored_union.hi[k] < c.hi[k]) {
                ck.err("split leaf %#x [%g %g]: its %d boxes cover only [%g %g] on axis %d", ref.ptr, c.lo[k], c.hi[k], ref.refs, ref.stored_union.lo[k],
                       ref.stored_union.hi[k], k);
                break;
            }
    }
}

}  // namespace

bool validate_blas(const uint8_t* base, uint64_t address, const Blas& src, BvhStats& st, std::vector<std::string>& errors) {
    size_t e0 = errors.size();
    Checker ck{base, address, 0, errors, st};
    if (!ck.header(true)) return false;
    LeafSrc ls{&src, local_space(base, address), {}, 0};
    st.scaled = ls.ls.scaled || ls.ls.translated || ls.ls.rot;
    float ext = 0;
    for (int k = 0; k < 3; ++k)
        ext = std::max({ext, std::fabs(rdf(base, address + fmt::kHdrBounds + 4 * k)), std::fabs(rdf(base, address + fmt::kHdrBounds + 12 + 4 * k))});
    ls.tol = 2e-6f * std::max(1.0f, ext);
    for (const Geometry& g : src.geoms) ls.found.emplace_back(g.idx.size() / 3, 0);
    uint32_t root = rd(base, address + fmt::kHdrRoot);
    if (root != fmt::kInvalid) {
        uint32_t par = fmt::kInvalid;
        if ((root & 7) == fmt::kBox16 || (root & 7) == fmt::kBox32) {
            par = ck.parent_of(root);
            if (int32_t(par) > 0) ck.err("root %#x has a parent %#x", root, par);
        }
        walk_check(ck, root, par, 0, &ls, nullptr, nullptr);
        finish_leaves(ck);
    }
    uint32_t count = rd(base, address + fmt::kHdrCount);
    if (count != st.leaves) ck.err("header says %u elements, %u leaves reached", count, st.leaves);
    for (size_t g = 0; g < src.geoms.size(); ++g) {
        const Geometry& geo = src.geoms[g];
        for (size_t p = 0; p < ls.found[g].size(); ++p) {
            st.prims++;
            if (ls.found[g][p]) continue;
            // a zero-area triangle may be left out
            const float* a = &geo.v[geo.idx[p * 3] * 3];
            const float* b = &geo.v[geo.idx[p * 3 + 1] * 3];
            const float* c = &geo.v[geo.idx[p * 3 + 2] * 3];
            double e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
            double n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
            if (n[0] == 0 && n[1] == 0 && n[2] == 0) st.dropped_degenerate++;
            else ck.err("geometry %zu primitive %zu is in no leaf", g, p);
        }
    }
    return errors.size() == e0;
}

bool validate_tlas(const uint8_t* base, uint64_t address, const Scene& s, const std::vector<ArenaBlas>& blas, BvhStats& st,
                   std::vector<std::string>& errors) {
    size_t e0 = errors.size();
    Checker ck{base, address, 0, errors, st};
    if (!ck.header(false)) return false;
    std::vector<int> seen(s.instances.size(), 0);
    std::function<Box(uint32_t)> inst = [&](uint32_t ptr) -> Box {
        uint64_t node = address + uint64_t(ptr >> 3) * 64;
        uint32_t idx = rd(base, node + fmt::kInstIndex);
        if (idx >= s.instances.size()) { ck.err("instance node %#x: index %u", ptr, idx); return Box{}; }
        seen[idx]++;
        const Instance& in = s.instances[idx];
        for (int k = 0; k < 12; ++k)
            if (rdf(base, node + 4 * k) != in.m[k]) { ck.err("instance %u: object-to-world differs", idx); break; }
        if (rd(base, node + fmt::kInstIdMask) != ((in.id & 0xFFFFFF) | (in.mask << 24))) ck.err("instance %u: id/mask", idx);
        if (rd(base, node + fmt::kInstContribFlags) != ((in.contrib & 0xFFFFFF) | (in.flags << 24))) ck.err("instance %u: contribution/flags", idx);
        uint64_t bl = uint64_t(rd(base, node + fmt::kInstBlas)) << 8;
        if (bl != blas[in.blas].address) ck.err("instance %u: bottom level %#llx, expected %#llx", idx, (unsigned long long)bl, (unsigned long long)blas[in.blas].address);
        uint32_t root = rd(base, node + fmt::kInstRoot) & 0x3FFFFFFFu, broot = rd(base, bl + fmt::kHdrRoot);
        if (root != (broot & 0x3FFFFFFFu)) ck.err("instance %u: root %#x, bottom level's %#x", idx, root, broot);
        // world -> local applied to the object-to-world image of a point must give the point in local space
        LocalSpace ls = local_space(base, bl);
        float W[12];
        for (int k = 0; k < 12; ++k) W[k] = rdf(base, node + fmt::kInstWorldToObject + 4 * k);
        const float probe[3] = {0.3f, -0.7f, 0.11f};
        double world[3], loc[3];
        for (int r = 0; r < 3; ++r) world[r] = in.m[r * 4] * probe[0] + in.m[r * 4 + 1] * probe[1] + in.m[r * 4 + 2] * probe[2] + in.m[r * 4 + 3];
        // packed: translation first, then the 3x3 rows
        for (int r = 0; r < 3; ++r) loc[r] = W[3 + 3 * r] * world[0] + W[4 + 3 * r] * world[1] + W[5 + 3 * r] * world[2] + W[r];
        float lf[3] = {float(loc[0]), float(loc[1]), float(loc[2])};
        double obj[3];
        local_to_object(ls, lf, obj);
        for (int k = 0; k < 3; ++k)
            if (std::fabs(obj[k] - probe[k]) > 1e-3) { ck.err("instance %u: world-to-local does not invert object-to-world (%g vs %g)", idx, obj[k], probe[k]); break; }
        return instance_bounds(base, bl, in.m);
    };
    uint32_t root = rd(base, address + fmt::kHdrRoot);
    if (root != fmt::kInvalid) walk_check(ck, root, ck.parent_of(root), 0, nullptr, &inst, nullptr);
    for (size_t i = 0; i < seen.size(); ++i)
        if (seen[i] != 1) ck.err("instance %zu reached %d times", i, seen[i]);
    if (rd(base, address + fmt::kHdrCount) != s.instances.size()) ck.err("header element count %u", rd(base, address + fmt::kHdrCount));
    return errors.size() == e0;
}

// ---------------------------------------------------------------------------------------------------------
// CPU traversal with the C++ node test
bool g_walk_verbose = false;
Hit walk_trace(const uint8_t* base, uint64_t tlas, const Ray& r, const TraceMode& m, uint64_t* node_tests, bool watertight) {
    Hit hit{};
    const BvhMemory mem = arena_memory(const_cast<uint8_t*>(base));
    const BvhDescriptor desc = BvhDescriptor::traversal_default(0, true);
    struct Entry { uint32_t ptr; uint32_t inst; };  // inst: ~0 = top level
    Entry stack[1024];
    int sp = 0;
    float tcur = r.tmax;
    uint32_t root = rd(base, tlas + fmt::kHdrRoot);
    if (root == fmt::kInvalid) return hit;
    stack[sp++] = {root, ~0u};
    BvhRay ray{};
    uint32_t cur_inst = ~1u;
    uint64_t cur_bvh = tlas;
    uint32_t inst_flags = 0;
    uint64_t tests = 0;
    auto set_world = [&]() {
        ray.extent = tcur;
        for (int k = 0; k < 3; ++k) { ray.origin[k] = r.o[k]; ray.dir[k] = r.d[k]; ray.inv_dir[k] = 1.0f / r.d[k]; }
    };
    while (sp) {
        Entry e = stack[--sp];
        uint64_t node_va;
        if (e.inst == ~0u) {
            if (cur_inst != ~0u) { set_world(); cur_inst = ~0u; cur_bvh = tlas; }
        } else if (e.inst != cur_inst) {
            // enter the bottom level of instance node e.inst (a pointer into the top level)
            uint64_t iv = tlas + uint64_t(e.inst >> 3) * 64;
            cur_bvh = uint64_t(rd(base, iv + fmt::kInstBlas)) << 8;
            cur_inst = e.inst;
            uint32_t packed = rd(base, iv + fmt::kInstRoot);
            float W[12];
            for (int k = 0; k < 12; ++k) W[k] = rdf(base, iv + fmt::kInstWorldToObject + 4 * k);
            for (int k = 0; k < 3; ++k) { ray.origin[k] = r.o[k]; ray.dir[k] = r.d[k]; }
            if (!(packed & fmt::kInstRootIdentityRotation)) {
                float o[3], d[3];
                for (int q = 0; q < 3; ++q) {
                    o[q] = W[3 + 3 * q] * r.o[0] + W[4 + 3 * q] * r.o[1] + W[5 + 3 * q] * r.o[2];
                    d[q] = W[3 + 3 * q] * r.d[0] + W[4 + 3 * q] * r.d[1] + W[5 + 3 * q] * r.d[2];
                }
                for (int k = 0; k < 3; ++k) { ray.origin[k] = o[k]; ray.dir[k] = d[k]; }
            }
            for (int k = 0; k < 3; ++k) { ray.origin[k] += W[k]; ray.inv_dir[k] = 1.0f / ray.dir[k]; }
            inst_flags = rd(base, iv + fmt::kInstContribFlags) >> 24;
        }
        ray.extent = tcur;
        node_va = cur_bvh;
        uint64_t ptr64 = ((node_va >> 6) << 3) + e.ptr;
        uint32_t kind = e.ptr & 7;
        if (kind == fmt::kInstance) {
            uint64_t iv = node_va + uint64_t(e.ptr >> 3) * 64;
            uint32_t idm = rd(base, iv + fmt::kInstIdMask);
            if (((idm >> 24) & m.mask) == 0) continue;
            uint32_t broot = rd(base, iv + fmt::kInstRoot) & 0x3FFFFFFFu;
            if (broot == 0x3FFFFFFFu) continue;
            stack[sp++] = {broot, e.ptr};
            continue;
        }
        uint32_t out[4];
        ++tests;
        if (!bvh_test(desc, ptr64, ray, mem, out, watertight)) { hit = Hit{}; break; }  // inactive lane: nothing is reported
        if (g_walk_verbose)
            std::printf("    walk: node %#x (bvh %llx, inst %#x) ray o(%g %g %g) d(%g %g %g) ext %g -> %08x %08x %08x %08x\n", e.ptr,
                        (unsigned long long)node_va, e.inst, ray.origin[0], ray.origin[1], ray.origin[2], ray.dir[0], ray.dir[1], ray.dir[2],
                        ray.extent, out[0], out[1], out[2], out[3]);
        if (kind == fmt::kBox16 || kind == fmt::kBox32) {
            // nearest first: push in reverse order
            for (int c = 3; c >= 0; --c)
                if (out[c] != fmt::kInvalid && sp < 1023) stack[sp++] = {out[c], e.inst};
            continue;
        }
        // leaf (triangle 0, and triangle 1 of a quad)
        uint64_t lv = node_va + uint64_t(e.ptr >> 3) * 64;
        uint32_t gf = rd(base, lv + fmt::kLeafGeomFlags);
        if (kind == fmt::kTri0 && (gf & fmt::kGeomQuad)) stack[sp++] = {e.ptr | fmt::kTri1, e.inst};
        uint32_t prim = rd(base, lv + (kind == fmt::kTri0 ? fmt::kLeafPrim0 : fmt::kLeafPrim1));
        if (prim == fmt::kPrimIgnoreLeaf) continue;
        // opacity: ray forcing wins over instance forcing, else the geometry's bit
        uint32_t rforce = (m.flags & (kRayForceOpaque | kRayForceNonOpaque));
        uint32_t iforce = (inst_flags >> 2) & 3;
        uint32_t force = rforce ? rforce : iforce;
        bool opaque = (force | (gf & 1)) == 1;
        if (m.flags & (opaque ? kRayCullOpaque : kRayCullNonOpaque)) continue;
        float tden = u2f(out[1]);
        float rcp = 1.0f / tden;
        float t = u2f(out[0]) * rcp;
        bool front = (rcp > 0.0f) != ((inst_flags & kInstFrontCCW) != 0);
        if (!(inst_flags & kInstCullDisable)) {
            if ((m.flags & kRayCullBack) && !front) continue;
            if ((m.flags & kRayCullFront) && front) continue;
        }
        if (t < r.tmin || t >= tcur) continue;
        float b0 = u2f(out[2]) * rcp, b1 = u2f(out[3]) * rcp;
        uint32_t iv_ptr = e.inst;
        uint64_t iv = tlas + uint64_t(iv_ptr >> 3) * 64;
        uint32_t id = rd(base, iv + fmt::kInstIdMask) & 0xFFFFFF;
        if (!opaque && m.anyhit && !(((prim ^ id) & 1) == 0 && (!m.bary_rule || b0 + b1 < 0.75f))) continue;
        tcur = t;
        hit.status = 1;
        hit.t = t;
        hit.inst_id = id;
        hit.inst_index = rd(base, iv + fmt::kInstIndex);
        hit.geom = gf >> 8;
        hit.prim = prim;
        hit.bary[0] = b0;
        hit.bary[1] = b1;
        hit.front = front ? 1 : 0;
        if (m.flags & kRayAcceptFirst) break;
    }
    if (node_tests) *node_tests += tests;
    return hit;
}

}  // namespace xl::rt
