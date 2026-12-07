// Console-compiled fixture for xmem_vram_test --root-far (translator 132, src\shader\README.md "Root views past their
// run (132)"): with a source pointer, four lanes copy 64 bytes from it to the destination (the GPU write before the
// read); without one they copy 64 bytes of the root SRV, a raw view read with dword loads (routed under XL_ROOT_FAR=all).
cbuffer Arguments : register(b0) { uint64_t source; uint64_t destination; };
ByteAddressBuffer R : register(t0);

[RootSignature("RootConstants(num32BitConstants=4,b0), SRV(t0)")]
[numthreads(4,1,1)]
void main(uint l : SV_GroupIndex) {
    uint4 value;
    [branch] if (source != 0) value = __XB_global_load_dwordx4(source + l * 16);
    else value = R.Load4(l * 16);
    __XB_global_store_dwordx4(destination + l * 16, value);
}
