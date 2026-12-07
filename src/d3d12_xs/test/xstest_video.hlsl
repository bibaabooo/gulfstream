// The YCbCr pass of `xstest --cpu-video` (xstest_video.cpp): host DXIL declared by the binding rule
// (src\shader\xs_rootsig.h): root parameter i at space 100 + i; root views at register 0, table entry k at register k.
RWByteAddressBuffer result : register(u0, space100);   // root UAV: title memory of a pool, read back by the CPU
Texture2D<float> plane0 : register(t0, space101);       // table entries 0..2: Y, Cb, Cr (R8_UNORM)
Texture2D<float> plane1 : register(t1, space101);
Texture2D<float> plane2 : register(t2, space101);

// Thread i samples plane i / 4096 at grid point i % 4096 of a 64 x 64 grid over the whole plane (corners included)
// and stores the texel as one 32-bit word.
float sample_grid(Texture2D<float> t, uint g) {
    uint w, h;
    t.GetDimensions(w, h);
    const uint x = (g % 64) * (w - 1) / 63, y = (g / 64) * (h - 1) / 63;
    return t.Load(int3(x, y, 0));
}
[numthreads(64, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
    const uint p = id.x / 4096, g = id.x % 4096;
    const float v = p == 0 ? sample_grid(plane0, g) : p == 1 ? sample_grid(plane1, g) : sample_grid(plane2, g);
    result.Store(id.x * 4, uint(round(v * 255.0)));
}
