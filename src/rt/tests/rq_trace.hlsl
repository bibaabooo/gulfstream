// rq_trace.hlsl: our own inline ray query program, one source for both sides.
//   host (-DXL_HOST): DXR RayQuery on the host GPU (bvh_gputest.exe, against the brute-force reference);
//   console: the SDK's traversal header (ShortStack, or HT with -DXL_HT), compiled by the SDK's compiler into
//            test material for the translator (tests\console.ps1; outputs outside the tree).
// Rays from a buffer, the committed hit's fields to a buffer (layouts = rt_scene.h Ray / Hit). Ray flags, mask and
// the any-hit stand-in come as root constants, uniform per dispatch (the HT traversal needs uniform flags).
// Options: XL_WAVE 32|64 (thread group = wave, the header's requirement), XL_ITER_LIMIT (iteration limit compiled
// in, as the title's programs have it), XL_NO_AHS (no candidate loop: every candidate committed by the traversal).
struct RayIn { float3 o; float tmin; float3 d; float tmax; };
struct HitOut { uint status; float t; uint instanceId; uint instanceIndex; uint prim; uint geom; float2 bary; uint front; uint pad0; uint pad1; uint pad2; };
RaytracingAccelerationStructure Scene : register(t0);
StructuredBuffer<RayIn> Rays : register(t1);
RWStructuredBuffer<HitOut> Hits : register(u0);
cbuffer Mode : register(b0) { uint g_flags; uint g_mask; uint g_anyhit; uint g_bary_rule; uint g_count; };
#define RS "SRV(t0), DescriptorTable(SRV(t1)), DescriptorTable(UAV(u0)), RootConstants(num32BitConstants=5, b0)"

#ifndef XL_WAVE
#define XL_WAVE 32
#endif
#ifndef XL_HOST
#define XDXR_TRAVERSAL_WAVE_SIZE XL_WAVE
#ifdef XL_ITER_LIMIT
#define XDXR_ENABLE_ITERATION_LIMIT 1
#endif
#ifdef XL_HT
#include "XDXRStandaloneTraverseHT.hlsli"
#else
#include "XDXRStandaloneTraverseShortStack.hlsli"
#endif
#endif

bool accept(uint prim, uint id, float2 b) {
    return ((prim ^ id) & 1u) == 0u && (g_bary_rule == 0u || b.x + b.y < 0.75f);
}

[RootSignature(RS)]
[numthreads(XL_WAVE, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    // every lane runs (the HT header works with whole waves); lanes past the end trace a copy of ray 0
    uint i = tid.x < g_count ? tid.x : 0u;
    RayIn r = Rays[i];
    RayDesc ray;
    ray.Origin = r.o; ray.Direction = r.d; ray.TMin = r.tmin; ray.TMax = r.tmax;
    HitOut h = (HitOut)0;
#ifdef XL_HOST
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(Scene, g_flags, g_mask, ray);
#else
    XboxRayQuery q;
#ifdef XL_NO_AHS
    q.TraceRayInlineNoAHSNoIS(Scene, g_flags, g_mask, ray);
#else
    q.TraceRayInlineNoIS(Scene, g_flags, g_mask, ray);
#endif
#ifdef XL_ITER_LIMIT
    q.SetMaxNumIterations(65534);
#endif
#endif
    while (q.Proceed()) {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
            if (g_anyhit == 0u || accept(q.CandidatePrimitiveIndex(), q.CandidateInstanceID(), q.CandidateTriangleBarycentrics()))
                q.CommitNonOpaqueTriangleHit();
        }
    }
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        h.status = 1u;
        h.t = q.CommittedRayT();
        h.instanceId = q.CommittedInstanceID();
        h.instanceIndex = q.CommittedInstanceIndex();
        h.prim = q.CommittedPrimitiveIndex();
        h.geom = q.CommittedGeometryIndex();
        h.bary = q.CommittedTriangleBarycentrics();
        h.front = q.CommittedTriangleFrontFace() ? 1u : 0u;
    }
    if (tid.x < g_count) Hits[tid.x] = h;
}
