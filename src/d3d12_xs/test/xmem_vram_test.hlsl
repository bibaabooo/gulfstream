// The kernel of xmem_vram_test: host DXIL declared by the binding rule (src\shader\xs_rootsig.h): root parameter i at
// space 100 + i; root views at register 0, table entry k at register k.
ByteAddressBuffer source : register(t0, space100);          // root SRV: a placed buffer in a pool, by title address
RWByteAddressBuffer target : register(u0, space101);        // root UAV: another placed buffer in the pool
cbuffer Args : register(b0, space102) { uint words; uint stamp; }
RWStructuredBuffer<uint> tabled : register(u0, space103);   // table entry 0: a UAV descriptor of a placed buffer (a dword view)
StructuredBuffer<uint> raw : register(t0, space104);        // table entry 1: a raw placed SRV (CreatePlacedRawShaderResourceViewX; a dword view)

[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
    if (id.x < words) {
        target.Store(id.x * 4, source.Load(id.x * 4) ^ stamp);
        tabled[id.x] = raw[id.x] + 1;
    }
}

// The texture check: a texture in title memory, laid out by the console SDK's layout library (the harness writes it
// with XGTextureAddressComputer::CopyIntoSubresource), viewed by a raw placed SRV (table entry 2), read texel by texel.
Texture2D<float4> texels : register(t0, space104);
[numthreads(8, 8, 1)] void tex_cs(uint3 id : SV_DispatchThreadID) {
    uint4 u = uint4(round(texels.Load(int3(id.xy, 0)) * 255.0));
    target.Store((id.y * 64 + id.x) * 4, u.x | (u.y << 8) | (u.z << 16) | (u.w << 24));
}

// Root views (xmem_vram_test --root-view): reads the root SRV, writes the root UAV: word i = source word i ^ stamp.
[numthreads(64, 1, 1)] void copy_cs(uint3 id : SV_DispatchThreadID) {
    if (id.x < words) {
        target.Store(id.x * 4, source.Load(id.x * 4) ^ stamp);
    }
}

// Root views (xmem_vram_test --root-view (l)): reads a root CBV (parameter 0 of its own signature), writes the root UAV:
// word i = constant (i & 3).x ^ stamp. A root CBV addresses at most 64 KiB (4096 x 16 bytes).
cbuffer RootCbv : register(b0, space100) { uint4 rootcbv[4]; }
[numthreads(64, 1, 1)] void cbv_cs(uint3 id : SV_DispatchThreadID) {
    if (id.x < words) {
        target.Store(id.x * 4, rootcbv[id.x & 3].x ^ stamp);
    }
}

// Step B bandwidth: every thread writes 16 bytes; 4096 x 64 groups of 64 threads cover 256 MiB from `stamp` * 256 MiB on.
[numthreads(64, 1, 1)] void fill_cs(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID) {
    uint i = (gid.y * 4096 + gid.x) * 64 + gt.x;
    if (i < words) {
        target.Store4(i * 16, uint4(i, stamp, i ^ stamp, ~i));
    }
}

// --raw-target (srvfix): an R32_UINT texture with unordered access placed at a title address is written through its UAV
// (table 3 entry 0) with 32-bit patterns, then read through a raw R9G9B9E5_SHAREDEXP SRV of the same address (table 4
// entry 0) that the title made BEFORE the texture's first UAV; every decoded channel's bits go to the root UAV.
RWTexture2D<uint> r32 : register(u0, space103);
[numthreads(8, 8, 1)] void r9e5_fill_cs(uint3 id : SV_DispatchThreadID) {
    uint i = id.y * 64 + id.x;
    r32[id.xy] = (i * 2654435761u) ^ (i << 7) ^ stamp;
}
[numthreads(8, 8, 1)] void r9e5_read_cs(uint3 id : SV_DispatchThreadID) {
    float4 c = texels.Load(int3(id.xy, 0));
    target.Store3((id.y * 64 + id.x) * 12, asuint(c.xyz));
}
