// xstest_mw.dll: a middleware module of the test title's package (xstest --jobs): it makes compute pipelines on the
// device the title gives it, as the game's ray tracing structure builder does on the game's. The graphics module sees
// the pipelines a module other than the executable makes as the passes of one job (xs_pipeline.cpp, job groups).
#include <d3d12_xs.h>

extern "C" __declspec(dllexport) ID3D12PipelineState* XsMwPipeline(ID3D12Device* device, ID3D12RootSignature* root,
                                                                    const void* code, size_t size) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.CS = {code, size};
    ID3D12PipelineState* p = nullptr;
    device->CreateComputePipelineStateX(&d, 0, nullptr, IID_GRAPHICS_PPV_ARGS(&p));   // the call the builder makes
    return p;
}
