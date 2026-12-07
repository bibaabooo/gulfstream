// xshader_cook: makes offline graphics pipelines of our own, the ground truth for the reader of the title's
// offline pipelines (README.md, section 2b).
//
// A console title of ours: compiled against the console SDK's header only and linked against its import library,
// it runs against the SDK's own PC driver (gdkx-ref\sdk\devpctools, null GPU; start it with that folder first on
// PATH and from a folder without our d3d12_xs.dll). It creates a graphics pipeline from console containers that
// the SDK's compiler made from our HLSL, with a state chosen on the command line, and writes what
// SerializeGraphicsPipelineStateX returns: exactly the blobs a title stores in its shader cache and later passes
// to DeserializeGraphicsPipelineStateX.
//
//   xshader_cook <out prefix> --vs vs.cdxil --ps ps.cdxil [--gs gs.cdxil] [key=value ...]
//
// writes <prefix>.packet, <prefix>.meta (pipeline metadata) and <prefix>.<stage>.gpu / .meta for each stage the
// driver fills (ps vs gs es hs ls fs). Keys (numbers are the D3D12 enum values):
//   il=NAME:index:format:slot:offset[:instance step];...   input layout (default POSITION/COLOR/TEXCOORD of the bench)
//   topo=<type>  rt=<count>  fmt<k>=<DXGI format>  dsv=<DXGI format>  samples=<count>  mask=<sample mask>
//   blend<k>=on,src,dst,op,srcA,dstA,opA   write<k>=<mask>   logic<k>=op   a2c=1  independent=1
//   depth=enable,write,func  stencil=enable,readmask,writemask,fail,dfail,pass,func[,backfail,backdfail,backpass,backfunc]
//   fill=<mode> cull=<mode> ccw=1 bias=<int>,<clamp>,<slope> clip=0 msaa=1 aaline=1 forced=<n> conservative=1
//   strip=<index buffer strip cut value>
//   psround=keep   a test variant, not a pipeline state: the pixel program's s_setreg_imm32_b32 of the MODE rounding
//                  bits in its first 16 dwords becomes two s_nop, so that it runs with the float mode's rounding (to
//                  nearest even) as the title's programs do where the SDK's compiler would set "toward zero"
//   pshigh=1       a test variant: every 16-bit interpolation of the pixel program reads the high half of its
//                  parameter word (packed f16 parameters, which the SDK's compiler does not make for our programs)
//   vsswap=a:b,... a test variant: the vertex program's exports to parameters a and b exchange their numbers
//   patch=<stage>:<byte offset>:<old word>:<new word>,...   a test variant: one code word of a stage (gs, ps, vs) is
//                  replaced, and only if it holds the old word (else the cook fails): material for instruction forms
//                  the SDK's compilers never make for our programs (e.g. the title's null test of a descriptor word)
//   nostatic=1     a test variant: the used-resource records (0x41) of static samplers (root type 4) are dropped
//                  from every stage's metadata, as in the title's recorded pipelines (their code builds the sampler
//                  words, no record names a static sampler); fails if no record was dropped
//   unname=1       a test variant: the descriptor-kind records (0x42) of every stage's metadata lose their code
//                  offsets, as in the title's recorded pipelines (their records name no load), so that the translator
//                  takes each heap view's kind from the code (fails if no record had an offset)
#include <d3d12_xs.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static bool read_all(const char* path, std::vector<unsigned char>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") || !f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

static void write_blob(const std::string& path, ID3DBlob* blob) {
    if (!blob || !blob->GetBufferSize()) return;
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") || !f) {
        fprintf(stderr, "cook: cannot write %s\n", path.c_str());
        return;
    }
    fwrite(blob->GetBufferPointer(), 1, blob->GetBufferSize(), f);
    fclose(f);
    printf("  %s: %zu bytes\n", path.c_str(), (size_t)blob->GetBufferSize());
}

static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> v;
    size_t a = 0;
    for (;;) {
        size_t b = s.find(sep, a);
        v.push_back(s.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) break;
        a = b + 1;
    }
    return v;
}
static unsigned num(const std::string& s) { return (unsigned)strtoul(s.c_str(), nullptr, 0); }

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        fprintf(stderr, "usage: xshader_cook <out prefix> --vs vs.cdxil --ps ps.cdxil [--gs gs.cdxil] [key=value ...]\n");
        return 64;
    }
    std::string prefix = argv[1];
    std::vector<unsigned char> vs, ps, gs, ms;
    std::vector<std::string> keys;
    bool psround_keep = false;  // psround=keep (a test variant, see above)
    bool pshigh = false;        // pshigh=1 (a test variant, see above)
    std::vector<std::pair<uint32_t, uint32_t>> vsswap;  // vsswap=a:b,... (a test variant, see above)
    struct Patch {
        std::string stage;
        uint32_t offset, old_word, new_word;
    };
    std::vector<Patch> patches;  // patch=... (a test variant, see above)
    bool unname = false;         // unname=1 (a test variant, see above)
    bool nostatic = false;       // nostatic=1 (a test variant, see above)
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--vs") && i + 1 < argc) {
            if (!read_all(argv[++i], vs)) return fprintf(stderr, "cook: cannot read %s\n", argv[i]), 1;
        } else if (!strcmp(argv[i], "--ps") && i + 1 < argc) {
            if (!read_all(argv[++i], ps)) return fprintf(stderr, "cook: cannot read %s\n", argv[i]), 1;
        } else if (!strcmp(argv[i], "--ms") && i + 1 < argc) {
            if (!read_all(argv[++i], ms)) return fprintf(stderr, "cook: cannot read %s\n", argv[i]), 1;
        } else if (!strcmp(argv[i], "--gs") && i + 1 < argc) {
            if (!read_all(argv[++i], gs)) return fprintf(stderr, "cook: cannot read %s\n", argv[i]), 1;
        } else if (!strcmp(argv[i], "--targets") && i + 1 < argc) {
            // the options of xshader_gfxtest, so that a bench line serves both: the targets' formats ...
            auto t = split(argv[++i], ',');
            keys.push_back("rt=" + std::to_string(t.size()));
            for (size_t k = 0; k < t.size(); k++)
                keys.push_back("fmt" + std::to_string(k) + "=" + (t[k] == "f" ? "2" : t[k] == "u" ? "3" : t[k]));
        } else if (!strcmp(argv[i], "--depth-compare") && i + 1 < argc) {
            std::string mode = argv[++i];
            if (mode != "less" && mode != "greater") return 64;
            keys.push_back("dsv=40");
            keys.push_back(mode == "less" ? "depth=1,1,2" : "depth=1,1,5");
        } else if (!strcmp(argv[i], "--depth-counter") && i + 1 < argc) {
            std::string mode = argv[++i];
            if (mode != "read" && mode != "write" && mode != "stencil") return 64;
            keys.push_back(mode == "stencil" ? "dsv=20" : "dsv=40");
            keys.push_back(mode == "read" ? "depth=1,0,2" : "depth=1,1,2");
            if (mode == "stencil") keys.push_back("stencil=1,255,255,1,1,3,8");
        } else if (!strcmp(argv[i], "--depth-promise") && i + 1 < argc) {
            std::string mode = argv[++i];
            if (mode != "greater-equal" && mode != "less-equal") return 64;
            keys.push_back("dsv=20"); // D32_FLOAT_S8X24_UINT
            keys.push_back(mode == "greater-equal" ? "depth=1,1,7" : "depth=1,1,4");
            keys.push_back("stencil=1,255,255,1,1,3,8");
        } else if (!strcmp(argv[i], "--depth")) {
            keys.push_back("dsv=40"), keys.push_back("depth=1,1,8");  // ... its depth buffer (D32, ALWAYS, written)
        } else if (!strcmp(argv[i], "--layout") && i + 1 < argc) {
            keys.push_back(std::string("il=") + argv[++i]);  // the reference's input layout is the pipeline's
        } else if ((!strcmp(argv[i], "--srv") || !strcmp(argv[i], "--samplers") || !strcmp(argv[i], "--consts") || !strcmp(argv[i], "--ulps") ||
                    !strcmp(argv[i], "--layout0") || !strcmp(argv[i], "--instances")) && i + 1 < argc) {
            ++i;  // ... and the ones that do not concern the pipeline
        } else {
            keys.push_back(argv[i]);
        }
    }
    if (vs.empty() && ms.empty()) return fprintf(stderr, "cook: no vertex or mesh shader\n"), 64;
    std::vector<unsigned char>& first = vs.empty() ? ms : vs;

    D3D12XBOX_CREATE_DEVICE_PARAMETERS parameters{};
    parameters.Version = D3D12_SDK_VERSION;
    parameters.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    parameters.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
    ID3D12Device* device = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, &parameters, IID_GRAPHICS_PPV_ARGS(&device));
    if (FAILED(hr)) return fprintf(stderr, "cook: D3D12XboxCreateDevice %#lx\n", hr), 1;
    ID3D12RootSignature* signature = nullptr;
    hr = device->CreateRootSignature(0, first.data(), first.size(), IID_GRAPHICS_PPV_ARGS(&signature));
    if (FAILED(hr)) return fprintf(stderr, "cook: CreateRootSignature from the vertex shader's container %#lx\n", hr), 1;

    std::vector<D3D12_INPUT_ELEMENT_DESC> layout = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    std::vector<std::string> names;  // keeps the semantic names alive
    names.reserve(32);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = signature;
    if (!vs.empty()) d.VS = {vs.data(), vs.size()};
    if (!ps.empty()) d.PS = {ps.data(), ps.size()};
    if (!gs.empty()) d.GS = {gs.data(), gs.size()};
    for (int k = 0; k < 8; k++) d.BlendState.RenderTarget[k].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    for (int k = 0; k < 8; k++) {
        auto& b = d.BlendState.RenderTarget[k];
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE, b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD, b.LogicOp = D3D12_LOGIC_OP_NOOP;
    }
    d.SampleMask = ~0u;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.DepthStencilState.StencilReadMask = d.DepthStencilState.StencilWriteMask = 0xff;
    for (auto* f : {&d.DepthStencilState.FrontFace, &d.DepthStencilState.BackFace}) {
        f->StencilFailOp = f->StencilDepthFailOp = f->StencilPassOp = D3D12_STENCIL_OP_KEEP;
        f->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    d.SampleDesc.Count = 1;
    for (auto& kv : keys) {
        size_t eq = kv.find('=');
        if (eq == std::string::npos) return fprintf(stderr, "cook: %s is not key=value\n", kv.c_str()), 64;
        std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
        auto a = split(v, ',');
        auto at = [&](size_t i) { return i < a.size() ? num(a[i]) : 0u; };
        int idx = isdigit((unsigned char)k.back()) ? k.back() - '0' : 0;
        std::string base = isdigit((unsigned char)k.back()) ? k.substr(0, k.size() - 1) : k;
        if (k == "il") {
            layout.clear();
            if (!v.empty())
                for (auto& e : split(v, ';')) {
                    auto f = split(e, ':');
                    if (f.size() < 5) return fprintf(stderr, "cook: input element %s\n", e.c_str()), 64;
                    names.push_back(f[0]);
                    D3D12_INPUT_ELEMENT_DESC el{};
                    el.SemanticName = names.back().c_str();
                    el.SemanticIndex = num(f[1]), el.Format = (DXGI_FORMAT)num(f[2]), el.InputSlot = num(f[3]);
                    el.AlignedByteOffset = num(f[4]);
                    if (f.size() > 5) el.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, el.InstanceDataStepRate = num(f[5]);
                    layout.push_back(el);
                }
        } else if (k == "topo") d.PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)num(v);
        else if (k == "rt") d.NumRenderTargets = num(v);
        else if (base == "fmt") d.RTVFormats[idx] = (DXGI_FORMAT)num(v);
        else if (k == "dsv") d.DSVFormat = (DXGI_FORMAT)num(v);
        else if (k == "samples") d.SampleDesc.Count = num(v);
        else if (k == "mask") d.SampleMask = num(v);
        else if (base == "blend") {
            auto& b = d.BlendState.RenderTarget[idx];
            b.BlendEnable = at(0), b.SrcBlend = (D3D12_BLEND)at(1), b.DestBlend = (D3D12_BLEND)at(2), b.BlendOp = (D3D12_BLEND_OP)at(3);
            b.SrcBlendAlpha = (D3D12_BLEND)at(4), b.DestBlendAlpha = (D3D12_BLEND)at(5), b.BlendOpAlpha = (D3D12_BLEND_OP)at(6);
        } else if (base == "write") d.BlendState.RenderTarget[idx].RenderTargetWriteMask = (UINT8)num(v);
        else if (base == "logic") d.BlendState.RenderTarget[idx].LogicOpEnable = TRUE, d.BlendState.RenderTarget[idx].LogicOp = (D3D12_LOGIC_OP)num(v);
        else if (k == "a2c") d.BlendState.AlphaToCoverageEnable = num(v);
        else if (k == "independent") d.BlendState.IndependentBlendEnable = num(v);
        else if (k == "depth") {
            d.DepthStencilState.DepthEnable = at(0), d.DepthStencilState.DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)at(1);
            d.DepthStencilState.DepthFunc = (D3D12_COMPARISON_FUNC)at(2);
        } else if (k == "stencil") {
            auto& s = d.DepthStencilState;
            s.StencilEnable = at(0), s.StencilReadMask = (UINT8)at(1), s.StencilWriteMask = (UINT8)at(2);
            s.FrontFace = {(D3D12_STENCIL_OP)at(3), (D3D12_STENCIL_OP)at(4), (D3D12_STENCIL_OP)at(5), (D3D12_COMPARISON_FUNC)at(6)};
            s.BackFace = a.size() > 7 ? D3D12_DEPTH_STENCILOP_DESC{(D3D12_STENCIL_OP)at(7), (D3D12_STENCIL_OP)at(8), (D3D12_STENCIL_OP)at(9),
                                                                   (D3D12_COMPARISON_FUNC)at(10)}
                                      : s.FrontFace;
        } else if (k == "fill") d.RasterizerState.FillMode = (D3D12_FILL_MODE)num(v);
        else if (k == "cull") d.RasterizerState.CullMode = (D3D12_CULL_MODE)num(v);
        else if (k == "ccw") d.RasterizerState.FrontCounterClockwise = num(v);
        else if (k == "bias") {
            d.RasterizerState.DepthBias = (INT)strtol(a[0].c_str(), nullptr, 0);
            d.RasterizerState.DepthBiasClamp = a.size() > 1 ? (float)atof(a[1].c_str()) : 0.0f;
            d.RasterizerState.SlopeScaledDepthBias = a.size() > 2 ? (float)atof(a[2].c_str()) : 0.0f;
        } else if (k == "clip") d.RasterizerState.DepthClipEnable = num(v);
        else if (k == "msaa") d.RasterizerState.MultisampleEnable = num(v);
        else if (k == "aaline") d.RasterizerState.AntialiasedLineEnable = num(v);
        else if (k == "forced") d.RasterizerState.ForcedSampleCount = num(v);
        else if (k == "conservative") d.RasterizerState.ConservativeRaster = (D3D12_CONSERVATIVE_RASTERIZATION_MODE)num(v);
        else if (k == "strip") d.IBStripCutValue = (D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)num(v);
        else if (k == "psround" && v == "keep") psround_keep = true;
        else if (k == "pshigh" && v == "1") pshigh = true;
        else if (k == "unname" && v == "1") unname = true;
        else if (k == "nostatic" && v == "1") nostatic = true;
        else if (k == "patch") {
            for (auto& one : split(v, ',')) {
                auto f = split(one, ':');
                if (f.size() != 4) return fprintf(stderr, "cook: patch=<stage>:<offset>:<old>:<new>,...\n"), 64;
                patches.push_back({f[0], num(f[1]), (uint32_t)strtoul(f[2].c_str(), nullptr, 16), (uint32_t)strtoul(f[3].c_str(), nullptr, 16)});
            }
        }
        else if (k == "vsswap") {
            for (size_t at = 0; at < v.size();) {
                size_t c = v.find(',', at), e = c == std::string::npos ? v.size() : c, m = v.find(':', at);
                if (m == std::string::npos || m > e) return fprintf(stderr, "cook: vsswap=a:b,...\n"), 64;
                vsswap.push_back({(uint32_t)atoi(v.substr(at, m - at).c_str()), (uint32_t)atoi(v.substr(m + 1, e - m - 1).c_str())});
                at = e + 1;
            }
        }
        else return fprintf(stderr, "cook: unknown key %s\n", k.c_str()), 64;
    }
    d.InputLayout = {layout.data(), (UINT)layout.size()};
    ID3D12PipelineState* pipeline = nullptr;
    if (!ms.empty()) {
        // a mesh pipeline: the same state as a stream of subobjects (each 8-byte aligned)
        std::vector<unsigned char> stream;
        auto add = [&](D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const void* data, size_t size) {
            size_t at = stream.size();
            // the payload sits at its own alignment: 8 for pointers (root signature, bytecode), 4 for the rest
            bool pointers = type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS ||
                            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
            size_t payload = pointers ? 8 : 4;
            stream.resize(at + payload + size, 0);
            memcpy(stream.data() + at, &type, sizeof type);
            memcpy(stream.data() + at + payload, data, size);
            stream.resize((stream.size() + 7) & ~size_t(7), 0);
        };
        D3D12_SHADER_BYTECODE msb{ms.data(), ms.size()};
        D3D12_RT_FORMAT_ARRAY rts{};
        rts.NumRenderTargets = d.NumRenderTargets;
        memcpy(rts.RTFormats, d.RTVFormats, sizeof rts.RTFormats);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, &signature, sizeof signature);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, &msb, sizeof msb);
        if (!ps.empty()) add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, &d.PS, sizeof d.PS);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, &d.BlendState, sizeof d.BlendState);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, &d.SampleMask, sizeof d.SampleMask);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, &d.RasterizerState, sizeof d.RasterizerState);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, &d.DepthStencilState, sizeof d.DepthStencilState);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, &rts, sizeof rts);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, &d.DSVFormat, sizeof d.DSVFormat);
        add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, &d.SampleDesc, sizeof d.SampleDesc);
        D3D12_PIPELINE_STATE_STREAM_DESC sd{stream.size(), stream.data()};
        ID3D12Device2* device2 = nullptr;
        hr = device->QueryInterface(IID_GRAPHICS_PPV_ARGS(&device2));
        if (FAILED(hr)) return fprintf(stderr, "cook: no ID3D12Device2 %#lx\n", hr), 1;
        hr = device2->CreatePipelineState(&sd, IID_GRAPHICS_PPV_ARGS(&pipeline));
    } else {
        hr = device->CreateGraphicsPipelineState(&d, IID_GRAPHICS_PPV_ARGS(&pipeline));
    }
    if (FAILED(hr)) return fprintf(stderr, "cook: CreateGraphicsPipelineState %#lx\n", hr), 1;
    D3D12XBOX_SERIALIZE_GRAPHICS_PIPELINE_STATE out{};
    hr = device->SerializeGraphicsPipelineStateX(pipeline, 0, &out);
    if (FAILED(hr)) return fprintf(stderr, "cook: SerializeGraphicsPipelineStateX %#lx\n", hr), 1;
    printf("cook: %s\n", prefix.c_str());
    write_blob(prefix + ".packet", out.pPacket);
    write_blob(prefix + ".meta", out.pMetaData);
    const struct {
        const char* name;
        D3D12XBOX_SERIALIZE_SHADER* s;
    } stages[] = {{"ps", &out.PS}, {"vs", &out.VS}, {"gs", &out.GS}, {"es", &out.ES}, {"hs", &out.HS}, {"ls", &out.LS}, {"fs", &out.FS}};
    size_t patched_words = 0, unnamed = 0, dropped = 0;
    for (auto& s : stages) {
        if (!vsswap.empty() && !strcmp(s.name, "vs") && s.s->pGpuInstructions) {
            // exp param<a> <-> exp param<b> (EXP: bits 31..26 = 111110, target in bits 9..4, parameters from 32 on)
            ID3DBlob* b = s.s->pGpuInstructions;
            uint32_t* w = (uint32_t*)b->GetBufferPointer();
            size_t n = b->GetBufferSize() / 4, patched = 0;
            for (size_t i = 0; i + 1 < n; i++) {
                if (w[i] == 0xbf810000u) break;  // s_endpgm: data may follow
                if ((w[i] & 0xfc000000u) != 0xf8000000u) continue;
                uint32_t t = w[i] >> 4 & 0x3f;
                for (auto& ab : vsswap)
                    if (t == 32 + ab.first || t == 32 + ab.second) {
                        uint32_t u = t == 32 + ab.first ? 32 + ab.second : 32 + ab.first;
                        w[i] = (w[i] & ~(0x3fu << 4)) | u << 4, patched++;
                        break;
                    }
                i++;  // an export is two words
            }
            printf("cook: vsswap: %zu parameter exports renumbered\n", patched);
            if (patched != 2 * vsswap.size()) return fprintf(stderr, "cook: vsswap: %zu exports renumbered, expected %zu\n", patched, 2 * vsswap.size()), 1;
        }
        if (pshigh && !strcmp(s.name, "ps") && s.s->pGpuInstructions) {
            // every v_interp_p1ll_f16 (VOP3 0x342) / v_interp_p2_f16 (0x35a) reads the HIGH half of its parameter
            // word (operand bit 8 of the second dword, LLVM's "high"): test material for packed f16 parameters,
            // which the SDK's compiler does not make for our programs
            ID3DBlob* b = s.s->pGpuInstructions;
            uint32_t* w = (uint32_t*)b->GetBufferPointer();
            size_t n = b->GetBufferSize() / 4, patched = 0;
            for (size_t i = 0; i + 1 < n; i++) {
                if (w[i] == 0xbf810000u) break;  // s_endpgm: data may follow
                uint32_t op = w[i] >> 16;
                if (op == 0xd742u || op == 0xd75au) w[i + 1] |= 1u << 8, patched++, i++;
            }
            printf("cook: pshigh=1: %zu interpolation instructions read the high half\n", patched);
            if (!patched) return fprintf(stderr, "cook: pshigh=1: no 16-bit interpolation in the pixel program\n"), 1;
        }
        if (psround_keep && !strcmp(s.name, "ps") && s.s->pGpuInstructions) {
            ID3DBlob* b = s.s->pGpuInstructions;
            uint32_t* w = (uint32_t*)b->GetBufferPointer();
            size_t n = b->GetBufferSize() / 4, patched = 0;
            // SOPK s_setreg_imm32_b32 (opcode 0x15) of hardware register 1 (MODE), offset < 4: the word and its literal
            for (size_t i = 0; i + 1 < n && i < 16; i++)
                if ((w[i] & 0xff800000u) == 0xba800000u && (w[i] & 0x3f) == 1 && (w[i] >> 6 & 0x1f) < 4) w[i] = w[i + 1] = 0xbf800000u, patched++;
            printf("cook: psround=keep: %zu s_setreg of MODE replaced\n", patched);
            if (!patched) return fprintf(stderr, "cook: psround=keep: no s_setreg of MODE in the pixel program's prologue\n"), 1;
        }
        for (auto& pt : patches) {
            if (pt.stage != s.name) continue;
            ID3DBlob* b = s.s->pGpuInstructions;
            if (!b || pt.offset % 4 || pt.offset + 4 > b->GetBufferSize()) return fprintf(stderr, "cook: patch %s:%#x outside the code\n", pt.stage.c_str(), pt.offset), 1;
            uint32_t* w = (uint32_t*)((unsigned char*)b->GetBufferPointer() + pt.offset);
            if (*w != pt.old_word) return fprintf(stderr, "cook: patch %s:%#x holds %08x, not %08x\n", pt.stage.c_str(), pt.offset, *w, pt.old_word), 1;
            *w = pt.new_word, patched_words++;
            printf("cook: patch %s:%#x %08x -> %08x\n", pt.stage.c_str(), pt.offset, pt.old_word, pt.new_word);
        }
        if (unname && s.s->pMetaData) {
            // u32 2, size - 12, u32, flags; then 32-byte records (tag, then the record; 0x42: code offset first)
            ID3DBlob* b = s.s->pMetaData;
            unsigned char* m = (unsigned char*)b->GetBufferPointer();
            for (size_t o = 0x10; o + 32 <= b->GetBufferSize(); o += 32) {
                uint32_t tag, off;
                memcpy(&tag, m + o, 4);
                if (tag == 0x43) break;
                memcpy(&off, m + o + 4, 4);
                if (tag == 0x42 && off) memset(m + o + 4, 0, 4), unnamed++;
            }
        }
        write_blob(prefix + "." + s.name + ".gpu", s.s->pGpuInstructions);
        if (nostatic && s.s->pMetaData) {
            // u32 2, size - 12, u32, flags | records << 16; 32-byte records; 0x41: resource type, root type, ...
            const unsigned char* m = (const unsigned char*)s.s->pMetaData->GetBufferPointer();
            std::vector<unsigned char> o(m, m + 0x10);
            size_t n = s.s->pMetaData->GetBufferSize(), drop = 0, at = 0x10;
            for (; at + 32 <= n; at += 32) {
                uint32_t tag;
                memcpy(&tag, m + at, 4);
                if (tag == 0x43) break;
                if (tag == 0x41 && m[at + 5] == 4) {
                    drop++;
                    continue;
                }
                o.insert(o.end(), m + at, m + at + 32);
            }
            o.insert(o.end(), m + at, m + n);
            uint32_t size = (uint32_t)o.size() - 12, flags;
            memcpy(&o[4], &size, 4);
            memcpy(&flags, &o[12], 4);
            flags -= (uint32_t)drop << 16;
            memcpy(&o[12], &flags, 4);
            dropped += drop;
            std::string path = prefix + "." + s.name + ".meta";
            FILE* f = nullptr;
            if (fopen_s(&f, path.c_str(), "wb") || !f) return fprintf(stderr, "cook: cannot write %s\n", path.c_str()), 1;
            fwrite(o.data(), 1, o.size(), f);
            fclose(f);
            printf("  %s: %zu bytes (%zu static sampler records dropped)\n", path.c_str(), o.size(), drop);
        } else {
            write_blob(prefix + "." + s.name + ".meta", s.s->pMetaData);
        }
    }
    if (nostatic && !dropped) return fprintf(stderr, "cook: nostatic=1: no static sampler record\n"), 1;
    if (unname) {
        printf("cook: unname=1: %zu descriptor-kind records lost their code offsets\n", unnamed);
        if (!unnamed) return fprintf(stderr, "cook: unname=1: no descriptor-kind record names a load\n"), 1;
    }
    if (patched_words != patches.size()) return fprintf(stderr, "cook: %zu of %zu patches applied (a stage without code?)\n", patched_words, patches.size()), 1;
    return 0;
}
