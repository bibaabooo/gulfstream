// The kernels of `xstest --jobs` (xstest_jobs.cpp): two passes of one job that hand memory to each other at a raw
// address, as the title's ray tracing structure builder does. Host DXIL declared by the binding rule
// (src\shader\xs_rootsig.h): root parameter 0 = a root UAV at u0, space 100.

// The second pass: its loop runs as often as the first pass said in dword 0 (bounded here; the builder's are not).
RWByteAddressBuffer job_memory : register(u0, space100);
[numthreads(1, 1, 1)] void fill_cs() {
    const uint count = job_memory.Load(0);
    for (uint i = 0; i < count && i < 256; i++) {
        job_memory.Store(64 + i * 4, 0x600D0000 + i);
    }
}

// spill_cs (check 4): root parameter 1 = three root constants, parameter 2 = one; both are written out.
RWByteAddressBuffer spill_out : register(u0, space100);
cbuffer spill_three : register(b0, space101) { uint three_a, three_b, three_c; };
cbuffer spill_one : register(b0, space102) { uint one_a; };
[numthreads(1, 1, 1)] void spill_cs() {
    spill_out.Store4(0, uint4(three_a, three_b, three_c, one_a));
}

// The first pass, as a program the host cannot be given: it names a register the derived root signature does not
// have, so the host refuses the pipeline and it stays a stand-in (in the game: a program the translator refuses).
RWByteAddressBuffer job_unbound : register(u7, space0);
[numthreads(1, 1, 1)] void count_cs() { job_unbound.Store(0, 4); }
