// rt_sdkcpu.cpp: the SDK's CPU traversal header as an oracle (rt_sdkcpu.h). The header expects its includer to
// provide a few HLSL-side names; the shims below are ours.
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

// shims for names the header takes from the HLSL world or from the console's d3d12_xs.h
static const unsigned D3D12XBOX_RAY_FLAG_COHERENT_RAYS_HINT = 0x1000;  // public value of the console's ray flag
enum COMMITTED_STATUS : unsigned { COMMITTED_NOTHING = 0, COMMITTED_TRIANGLE_HIT = 1, COMMITTED_PROCEDURAL_PRIMITIVE_HIT = 2 };
enum CANDIDATE_TYPE : unsigned { CANDIDATE_NON_OPAQUE_TRIANGLE = 0, CANDIDATE_PROCEDURAL_PRIMITIVE = 1 };
inline bool XDXR_PC_AcceptInstance(bool included, unsigned long long, unsigned) { return included; }
struct XlCpuV3 { float x, y, z; };
struct RayDesc { XlCpuV3 Origin; float TMin; XlCpuV3 Direction; float TMax; };

#include "XDXRStandaloneTraverseShortStackCPU.hlsli"

#include "rt_sdkcpu.h"

namespace xl::rt {

void sdk_node_test(uint64_t ptr64, const float o[3], const float d[3], const float inv[3], float extent, bool sort, uint32_t out[4]) {
    uint4 r = SoftwareBvhIntersectRay(ptr64, float3(o[0], o[1], o[2]), float3(d[0], d[1], d[2]), float3(inv[0], inv[1], inv[2]), extent, sort);
    out[0] = r.x;
    out[1] = r.y;
    out[2] = r.z;
    out[3] = r.w;
}

Hit sdk_trace(uint64_t tlas, const Ray& r, const TraceMode& m, uint32_t* iterations) {
    XboxRayQuery<0> q;
    RayDesc rd{{r.o[0], r.o[1], r.o[2]}, r.tmin, {r.d[0], r.d[1], r.d[2]}, r.tmax};
    q.TraceRayInlineNoIS(tlas, m.flags, m.mask, rd);
    q.SetMaxNumIterations(0x7FFFFFFF);
    while (q.Proceed()) {
        if (q.CandidateType() == XDXR_CANDIDATE_NON_OPAQUE_TRIANGLE) {
            bool take = true;
            if (m.anyhit) {
                float2 b = q.CandidateTriangleBarycentrics();
                take = ((q.CandidatePrimitiveIndex() ^ q.CandidateInstanceID()) & 1) == 0 && (!m.bary_rule || b.x + b.y < 0.75f);
            }
            if (take) q.CommitNonOpaqueTriangleHit();
        }
    }
    Hit h{};
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        h.status = 1;
        h.t = q.CommittedRayT();
        h.inst_id = q.CommittedInstanceID();
        h.inst_index = q.CommittedInstanceIndex();
        h.prim = q.CommittedPrimitiveIndex();
        h.geom = q.CommittedGeometryIndex();
        float2 b = q.CommittedTriangleBarycentrics();
        h.bary[0] = b.x;
        h.bary[1] = b.y;
        h.front = q.CommittedTriangleFrontFace() ? 1 : 0;
    }
    if (iterations) *iterations = q.CurrentNumIterations();
    return h;
}

}  // namespace xl::rt
