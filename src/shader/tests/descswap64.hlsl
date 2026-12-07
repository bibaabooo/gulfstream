// console -D__XBOX_ENABLE_WAVE32=1
// dispatch 32 1 1
// gpu --stride 0 16
// Translator 55: register exchanges of the compiler's parallel copies (a ^= b; b ^= a; a ^= b) in the forms the
// title's programs have (README 2c, "XOR exchanges"): 64-bit pairs, VCC as one side, vector instructions scheduled
// between the XORs. Both cooks are patched after their two descriptor loads: put 13:7 into VCC, exchange the SRV's
// address words s[a:a+1] (two descriptor words, or a word and an edited one in the cook) with VCC by three s_xor_b64
// with v2 = id + 1 between the first two, read SCC (the last XOR's result is 13:7, not zero: 31), exchange them back
// by three s_xor_b64 with VCC first (the native program a v_mov between the last two), then load through the
// restored descriptor and return value ^ 13 ^ 31 ^ 7 ^ (id + 1).
// patch-native 40:8104C10A:BEEA038D,44:26020004:BEEB0387,48:93048D0A:89886A08,4c:E0302008:4A040081,50:80020101:89EA6A08,54:BF8C3F70:BF800000,58:3A020204:89886A08,5c:3A0202FF:8507809F,60:000001F0:89EA086A,64:E0702000:8988086A,68:80000100:7E060300,6c:BF810000:89EA086A,70:BF9F0000:E0302008,74:BF9F0000:80020100,78:BF9F0000:BF8C3F70,7c:BF9F0000:D5780001,80:BF9F0000:001CD501,84:BF9F0000:D5780001,88:BF9F0000:0408D701,8c:BF9F0000:E0702000,90:BF9F0000:80000100,94:BF9F0000:BF810000
// patch-offline 8c:E0301008:BEEA038D,90:80030101:BEEB0387,94:34000082:898C6A0C,98:9394FF09:4A040081,9c:000E0010:89EA6A0C,a0:93138D13:898C6A0C,a4:84948114:8507809F,a8:870BFF0B:89EA0C6A,ac:CFFFFFFF:898C0C6A,b0:930A140A:89EA0C6A,b4:880BFF0B:E0301008,b8:30000000:80030101,bc:8709FF09:34000082,c0:C000FFFF:9394FF09,c4:BF8C3F70:000E0010,c8:D5780001:84948114,cc:03FC2701:870BFF0B,d0:000001F0:CFFFFFFF,d4:E0701000:930A140A,d8:80020100:880BFF0B,dc:BF810000:30000000,e0:BF9F0000:8709FF09,e4:BF9F0000:C000FFFF,e8:BF9F0000:BF8C3F70,ec:BF9F0000:D5780001,f0:BF9F0000:001CD501,f4:BF9F0000:D5780001,f8:BF9F0000:0408D701,fc:BF9F0000:E0701000,100:BF9F0000:80020100,104:BF9F0000:BF810000
#define RS "DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0, numDescriptors=2))"
StructuredBuffer<uint4> A : register(t0);
RWStructuredBuffer<uint> O : register(u0);
[RootSignature(RS)]
[numthreads(32,1,1)]
void main(uint3 id : SV_DispatchThreadID)
{
#ifdef XL_HOST
    O[id.x] = A[id.x].z ^ 13u ^ 31u ^ 7u ^ (id.x + 1u);
#else
    uint count, stride;
    A.GetDimensions(count, stride);
    uint val = A[min(id.x, count - 1)].z;
    O[id.x] = val ^ count * 13u ^ stride * 31u;
#endif
}
