// The kernels of `xstest --lost` (xstest_lost.cpp): host DXIL declared by the binding rule (src\shader\xs_rootsig.h):
// root parameter i at space 100 + i; root views at register 0, table entry k at register k.

// copy_cs: root SRV (parameter 0) = memory from AllocateFromCommandAllocatorX, root UAV (parameter 1) = a pool the CPU
// reads back. 160 dwords (the 0x280 bytes the title asks for) are copied.
ByteAddressBuffer copy_src : register(t0, space100);
RWByteAddressBuffer copy_dst : register(u0, space101);
[numthreads(64, 1, 1)] void copy_cs(uint3 id : SV_DispatchThreadID) {
    if (id.x < 160) {
        copy_dst.Store(id.x * 4, copy_src.Load(id.x * 4));
    }
}

// count_cs: root UAV (parameter 0): every thread adds one to the first dword, and marks its own dword (1 + thread).
RWByteAddressBuffer count_dst : register(u0, space100);
[numthreads(64, 1, 1)] void count_cs(uint3 id : SV_DispatchThreadID) {
    uint was;
    count_dst.InterlockedAdd(0, 1, was);
    count_dst.Store(4 + id.x * 4, id.x + 1);
}

// uav_cs: a table (parameter 0) with one UAV, made by CreatePlacedRawUnorderedAccessViewX over title memory.
RWStructuredBuffer<uint> uav_dst : register(u0, space100);   // (dword views, translator 118: the module writes it as a structured view of stride 4)
[numthreads(64, 1, 1)] void uav_cs(uint3 id : SV_DispatchThreadID) {
    uav_dst[id.x] = id.x * 3 + 1;
}

// tex_cs (xstest --owner uavtex): a table (parameter 0) with one UAV of a TEXTURE (R32_UINT): every thread stores into
// its texel. The game's first lists of the world's loading are the first that write textures through unordered access.
RWTexture2D<uint> tex_dst : register(u0, space100);
[numthreads(8, 8, 1)] void tex_cs(uint3 id : SV_DispatchThreadID) {
    tex_dst[id.xy] = id.x + id.y * 64 + 1;
}
