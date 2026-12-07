// own test program: one heap index read raw or typed, chosen by a flag, the view loaded into the same registers on both
// paths (the title's vertex programs read their index buffers so: a sign bit picks ByteAddressBuffer with 16-bit
// indices or Buffer<uint>). The offline (ACO) form loads both views into s[8:11]; its records name no load, so each
// heap load is keyed by the next buffer instruction on its registers (typed when it converts by the descriptor's
// format). The bench's heap: b0, t0 (raw), t1 (typed R32_UINT), u0, u1 at 0..4; the flag differs between groups.
// target cs_6_6
// gpu --raw t0,u0 --typed 1 42
#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), RootConstants(num32BitConstants=2, b1), " \
           "DescriptorTable(CBV(b0), SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
cbuffer K : register(b1) { uint k0, k1; };
RWByteAddressBuffer O : register(u0);
RWStructuredBuffer<uint> P : register(u1);
[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID)
{
    uint sel = (k0 & 1u) | (((id >> 6) & 1u) << 31);  // sign bit: the raw view (the title's index-buffer form)
    uint idx = (sel & 0x7fffffffu) + 1u + ((sel >> 31) ^ 1u);
    uint v;
    [branch] if ((int)sel < 0) {
        ByteAddressBuffer b = ResourceDescriptorHeap[idx - 1u];
        v = b.Load((id * 2u) & ~3u);
        v = (id & 1u) ? v >> 16 : v & 0xffffu;
    } else {
        Buffer<uint> b = ResourceDescriptorHeap[idx];
        v = b[id ^ 3u];
    }
    O.Store(id * 4u, v);
    P[id] = v * 3u + id;
}
