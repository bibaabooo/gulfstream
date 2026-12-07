// The kernel of `xstest --blocks` / `--supersede` (xstest_onehome.cpp): host DXIL declared by the binding rule (root
// parameter i at space 100 + i; root views at register 0, table entry k at register k).
// The texture under test carries its id in texels (0,0) and (1,0) (low and high byte) and, everywhere else, a hash of
// (x, y, id). The kernel writes the id it read, the mismatches it counted and the texture's size: [id, bad, w, h] at
// the root UAV (title memory of a pool). A null view reads 0 everywhere: id 0, size 0.
RWByteAddressBuffer result : register(u0, space100);
#ifdef UINT_VIEW
Texture2D<uint> tex : register(t0, space101);
uint texel(uint x, uint y) { return tex.Load(int3(x, y, 0)); }
#else
Texture2D<float> tex : register(t0, space101);
uint texel(uint x, uint y) { return uint(round(tex.Load(int3(x, y, 0)) * 255.0)); }
#endif

uint expect(uint x, uint y, uint id) {
    uint h = (x * 73856093u) ^ (y * 19349663u) ^ (id * 83492791u);
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h & 255u;
}

[numthreads(64, 1, 1)] void cs(uint3 g : SV_DispatchThreadID) {
    uint w, h;
    tex.GetDimensions(w, h);
    const uint id = texel(0, 0) | (texel(1, 0) << 8);
    uint bad = 0;
    for (uint i = g.x; i < w * h; i += 4096) {
        const uint x = i % w, y = i / w;
        if (i >= 2 && texel(x, y) != expect(x, y, id & 15)) {   // (the body: 16 patterns; the id is exact)
            bad++;
        }
    }
    if (bad) {
        result.InterlockedAdd(4, bad);
    }
    if (g.x == 0) {
        result.Store(0, id);
        result.Store(8, w);
        result.Store(12, h);
    }
}
