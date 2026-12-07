// Kernels of gpumem_probe (M7 of docs\unified-memory-design.md): how fast the host GPU reads and writes a buffer,
// depending on where the buffer's memory lies. Root signature (in the probe): root SRV t0, root UAV u0, root CBV b0,
// 4 root constants b1.
ByteAddressBuffer source : register(t0);
RWByteAddressBuffer target : register(u0);
cbuffer Small : register(b0) { uint4 small[16]; }
cbuffer Args : register(b1) { uint words; uint passes; uint stamp; uint pad; }

// Every thread reads 16 bytes `passes` times, a grid's width apart; the sum goes to target only if it is impossible,
// so that the loads are not dropped.
[numthreads(256, 1, 1)] void read_cs(uint3 id : SV_DispatchThreadID, uint3 groups : SV_GroupID) {
    uint4 sum = 0;
    uint stride = 256 * 4096 * 16;
    for (uint p = 0; p < passes; p++) {
        uint at = (id.x * 16 + p * stride) % (words * 4);
        sum ^= source.Load4(at);
    }
    if (sum.x == 0x12345678 && sum.y == stamp) {
        target.Store(0, sum.z);
    }
}

// Every thread writes 16 bytes `passes` times: the stamp xor the byte offset (so the CPU can check every word).
[numthreads(256, 1, 1)] void write_cs(uint3 id : SV_DispatchThreadID) {
    uint stride = 256 * 4096 * 16;
    for (uint p = 0; p < passes; p++) {
        uint at = (id.x * 16 + p * stride) % (words * 4);
        target.Store4(at, uint4(stamp ^ at, stamp ^ (at + 4), stamp ^ (at + 8), stamp ^ (at + 12)));
    }
}

// The pattern of small draws: one group reads 256 bytes of constants and writes one word.
[numthreads(64, 1, 1)] void small_cs(uint3 id : SV_DispatchThreadID) {
    uint4 v = small[id.x & 15];
    if (v.x == 0x12345678 && v.y == stamp) {
        target.Store(id.x * 4, v.z);
    }
}
