// Independent per-lane reference for the native W64 minimum-index waterfall.
// All data is supplied by the benchmark: varying list lengths, ordering,
// sentinel indices and early result thresholds. The reference does not
// reproduce the native wave scheduler.
StructuredBuffer<uint> Input : register(t0);
RWStructuredBuffer<uint> Output : register(u0);
[RootSignature("DescriptorTable(UAV(u0)), DescriptorTable(SRV(t0))")]
[numthreads(64,1,1)]
void main(uint3 tid:SV_GroupThreadID) {
    float maximum=0.0;
    const uint lane=tid.x;
    if(lane<61) {
        const uint count=(lane&3)+1;
        for(uint i=0;i<count;++i) {
            uint index=Input[256+lane*4+i];
            if(index==0xffffffffu)break;
            maximum=max(maximum,asfloat(Input[12*index]));
#ifdef XL_WRONG_WATERFALL
            if(maximum>=0.5)break;
#else
            if(maximum>=1.0)break;
#endif
        }
    }
    Output[lane]=asuint(maximum);
}