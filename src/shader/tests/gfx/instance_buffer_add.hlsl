// gfx --targets u --instances 4,7
// offline only
// refuse-vs an entry value of this stage that is not modelled yet
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), DescriptorTable(CBV(b0))"
cbuffer Params : register(b0) { uint base; };
struct Vertex { float4 pos : SV_Position; nointerpolation uint sum : TEXCOORD; };

[RootSignature(RS)]
Vertex vs_main(float3 pos : POSITION, uint instance : SV_InstanceID) {
    Vertex o;
    o.sum = base + instance;
    // Give each of the four sums its own strip, so all instances reach readback.
    o.pos = float4(pos.x * 0.25 + (float(o.sum & 3) * 0.5 - 0.75), pos.yz, 1);
    return o;
}

[RootSignature(RS)]
uint4 ps_main(Vertex i) : SV_Target { return uint4(i.sum, 0, 0, 1); }
