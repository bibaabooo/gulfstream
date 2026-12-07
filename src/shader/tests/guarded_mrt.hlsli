#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), RootConstants(num32BitConstants=1, b0)"
cbuffer K : register(b0) { uint read_record; };

struct Pixel {
    float4 rt0 : SV_Target0;
    float4 rt1 : SV_Target1;
    float4 rt2 : SV_Target2;
    float4 rt3 : SV_Target3;
    float4 rt4 : SV_Target4;
    float4 rt5 : SV_Target5;
    float depth : SV_Depth;
};

[RootSignature(RS)]
float4 vs_main(float3 position : POSITION) : SV_Position {
    return float4(position, 1.0);
}

[RootSignature(RS)]
float4 pixel_pair32() : SV_Target0 {
    float flag = read_record != 0 ? 1.0 : 0.0;
    return float4(flag, flag, 1.0, 1.0);
}

[RootSignature(RS)]
float4 sdwa_entry() : SV_Target0 {
    return float4(1.0, 0.0, 0.0, 1.0);
}

[RootSignature(RS)]
float4 sdwa_tail_reference() : SV_Target0 {
#ifdef XLP_WRONG_SDWA_TAIL
    return float4(0.0, 0.0, 0.0, 1.0);
#else
    return float4(1.0, 0.0, 0.0, 1.0);
#endif
}

[RootSignature(RS)]
float4 dead_vector_copy(float4 position : SV_Position) : SV_Target0 {
#ifdef XLP_WRONG_DEAD_VECTOR
    return float4(1.0, 0.0, 0.0, 1.0);
#else
    return float4(position.x < 128.0 ? 0.5 : 1.0, 0.0, 0.0, 1.0);
#endif
}
[RootSignature(RS)]
float4 dead_vector_pair(float4 position : SV_Position) : SV_Target0 {
#ifdef XLP_WRONG_DEAD_VECTOR
    return float4(1.0, 0.5, 0.0, 1.0);
#else
    return position.x < 128.0 ? float4(0.5, 0.0, 0.0, 1.0) : float4(1.0, 0.5, 0.0, 1.0);
#endif
}

struct PackedVertex {
    // The translated PS uses XL1 in physical signature register 0.
    nointerpolation uint4 packed : XL1;
    float4 position : SV_Position;
};
[RootSignature(RS)]
PackedVertex interp_taint_vs(float3 position : POSITION) {
    PackedVertex o;
    o.position = float4(position, 1.0);
    o.packed = uint4(0, 0x3800u, 0, 0);
    return o;
}
[RootSignature(RS)]
float4 interp_taint() : SV_Target0 {
    return float4(0.5, read_record == 0 ? 1.0 : 0.0, 0.0, 1.0);
}

[RootSignature(RS)]
float4 dpp_guard_taint() : SV_Target0 {
    return float4(read_record == 0 ? 1.0 : 0.0, 1.0, 0.0, 1.0);
}

[RootSignature(RS)]
float4 dead_mask_pair_guard() : SV_Target0 {
    float r = (read_record & 1u) == 0 ? asfloat(read_record ^ 0x3f800000u) : 0.0;
#ifdef XLP_WRONG_DEAD_PAIR
    r = (read_record & 1u) != 0 ? 1.0 : 0.0;
#endif
    return float4(r, 0.0, 0.0, 1.0);
}
[RootSignature(RS)]
float4 isolated_read() : SV_Target0 {
    return float4(read_record == 0 ? 1.0 : 0.0, read_record == 1 ? 2.0 : 0.0, 0.0, 1.0);
}

// Independent double-precision division followed by one float rounding.
// Exercise both the floating-point export and the title's R16_UNORM RTV.
float snorm16_reference(uint word) {
    int x = (int)(word << 16) >> 16;
    return x <= -32767 ? -1.0 : (float)((double)x / 32767.0L);
}
[RootSignature(RS)]
float4 snorm_export() : SV_Target0 {
#ifdef XLP_SNORM_UNSIGNED
    return float4((float)(read_record & 65535u) / 65535.0, (float)(read_record >> 16) / 65535.0, 1, -1);
#else
    return float4(snorm16_reference(read_record), snorm16_reference(read_record >> 16), 1, -1);
#endif
}

[RootSignature(RS)]
Pixel ps_main() {
    Pixel p;
    p.depth = read_record ? 0.5 : 0.75;
    p.rt0 = float4(p.depth, 0.000, 0, 1);
    p.rt1 = float4(p.depth, 0.125, 0, 1);
    p.rt2 = float4(p.depth, 0.250, 0, 1);
    p.rt3 = float4(p.depth, 0.375, 0, 1);
    p.rt4 = float4(p.depth, 0.500, 0, 1);
    p.rt5 = float4(p.depth, 0.625, 0, 1);
    return p;
}

#define SAMPLE_RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), RootConstants(num32BitConstants=1,b0), DescriptorTable(SRV(t0)), DescriptorTable(Sampler(s0))"
Texture2D<float4> dead_sample_texture : register(t0);
SamplerState dead_sample_sampler : register(s0);
[RootSignature(SAMPLE_RS)]
float4 dead_sample_vs(float3 position : POSITION) : SV_Position { return float4(position,1.0); }
[RootSignature(SAMPLE_RS)]
float4 dead_sample_reference() : SV_Target0 {
    float x=dead_sample_texture.Sample(dead_sample_sampler,float2(0.2734375,0.5)).x;
#ifdef XLP_WRONG_DEAD_SAMPLE
    x=0.0;
#endif
    return float4(x,0.0,0.0,1.0);
}

// Independent exact overwrite-window oracles. The initial tainted
// lanes are x<128; only x<64 receive the new, later observed value.
float4 dead_window_color(float4 position,float red) {
    return float4(position.x<64.0?red:0.5,0,0,1);
}
[RootSignature(RS)]
float4 dead_vector_window(float4 position : SV_Position) : SV_Target0 {
    return dead_window_color(position,0.25);
}
[RootSignature(RS)]
float4 dead_mix_window(float4 position : SV_Position) : SV_Target0 {
    // 1.0*0.25+1.0 = f16 0x3d00, preserving the high half of 0.5.
    return dead_window_color(position,asfloat(0x3f003d00u));
}
[RootSignature(RS)]
PackedVertex dead_interp_window_vs(float3 position : POSITION) {
    PackedVertex o; o.position=float4(position,1);o.packed=uint4(0x3e800000u,0,0,0);return o;
}
[RootSignature(RS)]
float4 dead_interp_window(PackedVertex p) : SV_Target0 {
    return dead_window_color(p.position,asfloat(p.packed.x));
}
[RootSignature(SAMPLE_RS)]
float4 dead_sample_window(float4 position : SV_Position) : SV_Target0 {
    return dead_window_color(position,dead_sample_texture.Sample(dead_sample_sampler,float2(0.2734375,0.5)).x);
}
[RootSignature(RS)] float4 dead_alu_window1(float4 p:SV_Position):SV_Target0 {return dead_window_color(p,3.0);}
[RootSignature(RS)] float4 dead_alu_window2(float4 p:SV_Position):SV_Target0 {return dead_window_color(p,3.0);}
[RootSignature(RS)] float4 dead_alu_window3(float4 p:SV_Position):SV_Target0 {return dead_window_color(p,1.25);}
[RootSignature(RS)] float4 dead_alu_window4(float4 p:SV_Position):SV_Target0 {return dead_window_color(p,1.25);}
[RootSignature(RS)] float4 dead_alu_window5(float4 p:SV_Position):SV_Target0 {return dead_window_color(p,0.5);}
[RootSignature(RS)] float4 dead_alu_window6(float4 p:SV_Position):SV_Target0 {return dead_window_color(p,0.75);}
[RootSignature(RS)] float4 dead_alu_window7(float4 p:SV_Position):SV_Target0 {return dead_window_color(p,0.0);}

// W64 mask preserved over an independent VALU between spill dwords.
[RootSignature(RS)]
float4 pixel_spill_gap(float4 position : SV_Position) : SV_Target0 {
    return float4(position.x < 128.0 ? 1.0 : 0.0, 0.5, 0.0, 1.0);
}

[RootSignature(RS)]
float4 sdwa_conversion(float4 position : SV_Position) : SV_Target0 {
    bool halfIsNormal = position.x < 128.0;
    float r = read_record == 0 ? 1.0 : halfIsNormal ? 0.5 : 0.0;
    float b = read_record != 0 && halfIsNormal ? 1.0 : 0.0;
    return float4(r, 0.25, b, 1.0);
}

struct SDWAVertex {
    float4 position : SV_Position;
    float4 color : XL1;
};
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(64, 1, 1)]
void sdwa_conversion_ms(uint tid : SV_GroupThreadID,
                        out vertices SDWAVertex v[3], out indices uint3 t[1]) {
    SetMeshOutputCounts(3, 1);
    if (tid < 3) {
        v[tid].position = float4(tid == 1 ? 0.5 : -0.5, tid == 2 ? 0.5 : -0.5, 0.5, 1.0);
        float r = read_record == 0 ? 1.0 : tid == 1 ? 0.5 : 0.0;
        float b = read_record != 0 && tid == 1 ? 1.0 : 0.0;
        v[tid].color = float4(r, 0.25, b, 1.0);
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}
[RootSignature(RS)]
float4 sdwa_conversion_mesh_ps(SDWAVertex v) : SV_Target0 { return v.color; }
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(64, 1, 1)]
void mesh_orphan_number_ms(uint tid : SV_GroupThreadID,
                           out vertices SDWAVertex v[3], out indices uint3 t[1]) {
    SetMeshOutputCounts(3, 1);
    if (tid < 3) {
        v[tid].position = float4(tid == 1 ? 0.5 : -0.5, tid == 2 ? 0.5 : -0.5, 0.5, 1.0);
        v[tid].color = float4(tid == 1 ? 1.0 : 0.0, 0.25, 0.0, 1.0);
    }
    if (tid == 0) t[0] = uint3(0, 1, 2);
}

[RootSignature(RS)]
float4 pixel_read_spills(float4 position : SV_Position) : SV_Target0 {
    return float4(position.x < 128.0 ? 1.0 : 0.0, position.x < 64.0 ? 1.0 : 0.0, 0.0, 1.0);
}

[RootSignature(RS)]
float4 pixel_guard_loop() : SV_Target0 {
    return float4(read_record == 0 ? 1.0 : 0.0, 1.0, 0.0, 1.0);
}

// Native high/low-first mask permutation, exact neighboring number.
float4 pixel_mask_permutation(float4 p : SV_Position) : SV_Target0 {
    return float4(p.x < 64.0 ? 1.0 : 0.0, 0.5, 0.0, 1.0);
}

struct GuardedPrimitive { bool cull : SV_CullPrimitive; };
// Primitive 64 is the only visible triangle: a passing comparison
// observes the sibling native wave, not just wave zero.
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void mesh_guarded_primitive_ms(uint tid : SV_GroupThreadID,
        out vertices SDWAVertex v[3], out indices uint3 t[65],
        out primitives GuardedPrimitive p[65]) {
    SetMeshOutputCounts(3, 65);
    if (tid < 3) {
        v[tid].position = float4(tid == 1 ? 0.5 : -0.5, tid == 2 ? 0.5 : -0.5, 0.5, 1);
        v[tid].color = float4(read_record == 0 ? 0.5 : 0.0, 0.5, 0, 1);
    }
    if (tid < 65) { t[tid] = uint3(0, 1, 2); p[tid].cull = tid != 64; }
}
[RootSignature(RS)]
[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void mesh_guarded_number_join_ms(uint tid : SV_GroupThreadID,
        out vertices SDWAVertex v[3], out indices uint3 t[65],
        out primitives GuardedPrimitive p[65]) {
    SetMeshOutputCounts(3, 65);
    if (tid < 3) {
        v[tid].position = float4(tid == 1 ? 0.5 : -0.5, tid == 2 ? 0.5 : -0.5, 0.5, 1);
        v[tid].color = float4((read_record & 2u) == 0 ? 0.5 : 0.0, 0.5, 0, 1);
    }
    if (tid < 65) { t[tid] = uint3(0, 1, 2); p[tid].cull = tid != 64; }
}

// Independent mask OR survives the native spill scheduling gap.
[RootSignature(RS)]
float4 pixel_logic_spill(float4 p : SV_Position) : SV_Target0 {
    return float4(p.x < 64.0 ? 1.0 : 0.0, p.x < 128.0 ? 0.5 : 0.0, 0.0, 1.0);
}

[RootSignature(RS)]
float4 dead_byte0(float4 p:SV_Position):SV_Target0 {
    return float4(p.x<64.0 ? 7.0 : 0.0,0.5,0,1);
}
[RootSignature(RS)]
float4 dead_byte1(float4 p:SV_Position):SV_Target0 {
    return float4(p.x<64.0 ? 9.0 : 0.0,0.5,0,1);
}
[RootSignature(RS)]
float4 dead_mixed_pair(float4 p:SV_Position):SV_Target0 {
    return float4(p.x<64.0 ? asfloat(0x34003800u) : 0.0,0.5,0,1);
}
