// Console-compiled fixture for xmem_vram_test --global-window.
cbuffer Arguments : register(b0) { uint64_t source; uint64_t destination; };

[RootSignature("RootConstants(num32BitConstants=4,b0)")]
[numthreads(1,1,1)]
void main() {
    uint4 value = __XB_global_load_dwordx4(source);
    __XB_global_store_dwordx4(destination, value ^ 0x17a458ebu);
}
