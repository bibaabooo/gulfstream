// d3d12_xs: XL_DEBUG_VIEW (xs_gview.cpp). One full-screen triangle that samples the layer's copy of a G-buffer target
// bilinearly (stretched to the back buffer). The root signature is part of the blob.
#define RS "DescriptorTable(SRV(t0), visibility = SHADER_VISIBILITY_PIXEL), " \
           "StaticSampler(s0, filter = FILTER_MIN_MAG_MIP_LINEAR, addressU = TEXTURE_ADDRESS_CLAMP, " \
           "addressV = TEXTURE_ADDRESS_CLAMP, addressW = TEXTURE_ADDRESS_CLAMP, visibility = SHADER_VISIBILITY_PIXEL)"

Texture2D<float4> picture : register(t0);
SamplerState linear_clamp : register(s0);

struct V {
    float4 p : SV_Position;
    float2 uv : TEXCOORD0;
};

[RootSignature(RS)]
V vs(uint id : SV_VertexID) {
    V o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

[RootSignature(RS)]
float4 ps(V i) : SV_Target {
    return float4(picture.SampleLevel(linear_clamp, i.uv, 0).rgb, 1);
}
