// The kernel of `xstest --cpu-texture` (xstest_cpu.cpp): host DXIL declared by the binding rule (src\shader\xs_rootsig.h):
// root parameter i at space 100 + i; root views at register 0, table entry k at register k.
RWByteAddressBuffer result : register(u0, space100);   // root UAV: title memory of a pool, read back by the CPU
Texture2D<float> plane : register(t0, space101);        // table entry 0: the view under test (R8_UNORM, 512 x 512)

// Every thread reads four texels of one row and stores them as four bytes: the result is the texture, row by row.
[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
    const uint first = id.x * 4, x = first % 512, y = first / 512;
    uint v = 0;
    for (uint k = 0; k < 4; k++) {
        v |= uint(round(plane.Load(int3(x + k, y, 0)) * 255.0)) << (8 * k);
    }
    result.Store(first, v);
}
