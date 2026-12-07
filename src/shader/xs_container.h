// xshader: reader for the console's shader container.
//
// A console shader is an ordinary DXBC container whose DXIL part carries, beside (or instead of) the LLVM
// bitcode, the program precompiled for the console's GPU. README.md describes the layout and says for each
// field how it was established. Nothing here is taken from the old layer; the offsets were checked against the
// field listing the console compiler's own dump (`dxc -dumpbin`) prints for the same files.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace xs {

// Hardware stages in the order of the container's slot table (and of the stage byte in a record).
enum class HwStage : uint8_t { LS, HS, ES, GS, VS, PS, CS, MS, Unknown };
const char* hw_stage_name(HwStage);

// How one root parameter reaches the program (the record's "root signature layout").
struct RootLayout {
    uint32_t root_type;            // see root_type_name
    uint32_t table_offset_dwords;  // position of the range inside its descriptor table
    uint32_t num_user_regs;        // user-data dwords the parameter takes
    uint32_t base_register;        // HLSL register of the range's first resource
    uint8_t user_dword;            // first user-data dword = number of the SGPR that holds it at entry
    uint8_t root_slot;             // the title's root parameter index
};

// One resource range the code really uses.
struct UsedResource {
    uint8_t resource_type;  // 0 SRV, 1 sampler (assumed), 2 CBV, 3 UAV
    uint8_t root_type;
    uint32_t table_offset_dwords;
    uint32_t lower_bound;  // HLSL register
    uint32_t stride;
    uint8_t descriptor_dwords;  // 4: buffer, 8: texture
    uint8_t user_dword;
    uint8_t root_slot;
};

// "This scalar load at this code offset fetches the descriptor of this HLSL resource": written by the
// compiler itself, so the translator need not trace descriptor operands back to root parameters.
struct DescriptorLoad {
    uint32_t code_offset;
    uint8_t resource_class;  // 0 SRV, 1 UAV, 2 CBV, 3 sampler (D3D12 shader-model numbering)
    uint8_t resource_kind;   // DXIL resource kind: 2 Texture2D, 11 RawBuffer, 12 StructuredBuffer, 13 CBuffer ...
    uint32_t index;          // register
    uint32_t space;
};

// One element of an input or output signature (the container's ISG1 / OSG1 parts).
struct SigElement {
    std::string name;       // semantic name
    uint32_t index = 0;     // semantic index
    uint32_t sysval = 0;    // D3D_NAME: 0 none, 1 position, 6 vertex id, 7 primitive id, 8 instance id, 9 front face ...
    uint32_t comp_type = 3; // 1 uint, 2 int, 3 float
    uint32_t reg = 0;       // register (row)
    uint8_t mask = 0;       // components
};

// Stage data of the hardware vertex stage: where the fetch shader leaves the inputs, which parameter export
// carries which output row.
struct VsInput {
    uint8_t usage, row, mask, vgpr, last_channel;  // channel k of signature row `row` is in v<vgpr + k>
};
struct VsOutput {
    uint8_t usage, row, param;                     // `exp param<param>` carries signature row `row`
};
// Stage data of the pixel stage: attribute number of the interpolation instructions -> signature row.
struct PsInput {
    uint8_t usage, row, mask, attr, default_value, row2, slot, flags;  // flags: bit 0 flat, bit 1 linear
};
// The code that exports one render target is patched by the driver for the target's format; the variant that
// exports four 32-bit channels tells which registers hold the colour.
struct PsExportPatch {
    int32_t offset_dwords = -1;  // position in the code, -1: this target is not written
    uint32_t full[10] = {};      // the 32-bit-per-channel variant
};

struct Program {
    HwStage stage = HwStage::Unknown;
    uint64_t record_offset = 0;      // in the unpacked native blob, for dumps
    std::span<const uint8_t> code;   // little-endian 32-bit words
    uint16_t flags = 0;              // bit 0 uses the global table, bit 5 wave32 (assumed, none seen)
    bool wave32 = false;
    uint16_t top_user_dword = 0;     // number of user-data dwords (SGPRs s0..) the root signature fills
    bool dx10_clamp = false;
    bool ieee_mode = false;  // true when a native state packet explicitly enables IEEE arithmetic
    uint32_t float_mode = 0;
    // RSRC1 FP16_OVFL (an overflowing f16 result is clamped to the largest half); a container's record does not carry it,
    // its programs keep the hardware default (off)
    bool fp16_ovfl = false;
    uint32_t lds_bytes = 0;
    uint32_t num_vgprs = 0, num_sgprs = 0;
    std::string name;                // entry symbol
    std::vector<RootLayout> root_layout;
    std::vector<UsedResource> used;
    std::vector<DescriptorLoad> loads;
    // graphics stages
    bool uses_fetch_shader = false;  // flags bit 2: the program calls the driver's vertex fetch routine first
    uint8_t fetch_reg = 0xff;        // the scalar register pair holding its address
    std::vector<VsInput> vs_in;
    std::vector<VsOutput> vs_out;
    std::vector<PsInput> ps_in;
    uint32_t ps_input_addr = 0;      // SPI_PS_INPUT_ADDR: which barycentrics and system values arrive in VGPRs
    uint32_t db_shader_control = 0;
    uint32_t pos_float_location = 0; // 0 center, 1 centroid, 2 sample
    uint32_t patch_dwords = 0;
    PsExportPatch patches[8];
    // compute only
    uint32_t pgm_rsrc2 = 0;          // COMPUTE_PGM_RSRC2: which system values arrive in SGPRs/VGPRs
    uint32_t threads[3] = {0, 0, 0};
    std::vector<std::string> notes;  // what the reader saw but does not decode yet
    bool offline = false;            // from an offline pipeline (code + metadata + state packet): the root layout
                                     // is synthesized from the used-resource entries (README.md, section 2a)
    bool paired_derivatives = false;  // measured single-wave compute image samples with native quad ordering
    bool single_wave_loops = false;  // offline pipeline measured with paired single-wave loop exits
    bool gi_hybrid = false;          // measured offline compute: the hybrid form with its g-loop (README 11.25)
    uint32_t gi_hybrid_sites = 0;    // the measured hybrid text's order sites (one g-loop): any other text is held back
    bool short_f16 = false;          // measured offline compute: shorter, proven-equal bodies of the f16 helpers (README 11.24)
    bool tile_hybrid = false;        // measured offline compute: the hybrid form with UAV order sites (README 11.24)
    uint32_t tile_hybrid_sites = 0;  // the measured hybrid text's order sites (one g-loop): any other text is not taken
    // offline graphics pipelines (README.md, section 2b): the code is final (the driver compiled it for this
    // pipeline: export conversions for the target formats, vertex fetch inlined or in a fetch stage)
    bool offline_gfx = false;
    bool mesh_link = false;        // preceding host stage of an offline PS is a mesh shader
    bool export_packing_id = false; // linked PS needs a primitive/instance discriminator
    std::span<const uint8_t> fetch_code;  // vertex stage: the fetch stage (FS) its s_swappc calls, if any
    struct LayoutElement {                // the pipeline's input layout (pipeline metadata)
        std::string semantic;
        uint32_t index = 0, format = 0, slot = 0, offset = 0, per_instance = 0, step_rate = 0;
    };
    std::vector<LayoutElement> layout;
    uint32_t col_format = 0;           // SPI_SHADER_COL_FORMAT: export format of each render target (4 bits each)
    uint32_t z_format = 0;             // SPI_SHADER_Z_FORMAT
    uint8_t target_type[8] = {};       // the pipeline's render target formats: 0 none, 1 uint, 2 sint, 3 float
    uint32_t vs_params = 0;            // vertex stage: parameter exports the pixel stage receives
    uint32_t pos_format = 0;           // SPI_SHADER_POS_FORMAT
    uint32_t ps_cntl[32] = {};         // SPI_PS_INPUT_CNTL_n: which parameter attribute n reads, flat, defaults
    uint32_t ps_num_interp = 0;
    uint8_t out_prim = 2;              // mesh stage: output primitive (0 points, 1 lines, 2 triangles)
    uint32_t vb_table_offset = 0;      // vertex stage: byte offset of the vertex buffer descriptors in the table s[0:1]
                                       // points at (not 0 when user data spills: the spilled dwords come first)
    uint32_t spill_base = 16;          // the first user dword that spills (compute 16, graphics 32)
    uint32_t vs_out_cntl = 0;          // PA_CL_VS_OUT_CNTL: clip (bits 0..7) and cull (8..15) distances, the vectors exported
    uint8_t flat_dup_row[32] = {};     // parameter p is also read flat (v_interp_mov) where it is interpolated: the row of
                                       // its flat copy, which the vertex stage exports too (0: none)
};

struct Part {
    char fourcc[5];
    uint32_t offset, size;  // of the part's data inside the file
};

struct XdatEntry {
    uint32_t kind, offset, size;  // offset relative to the DXIL part's data
};

struct Container {
    std::vector<uint8_t> file;
    std::vector<Part> parts;
    uint8_t digest[16] = {};          // container digest (DXBC header)
    uint8_t hash[16] = {};            // HASH part: the compiler's 16-byte shader label
    bool has_hash = false;
    uint32_t program_version = 0;     // DXIL program header: kind << 16 | major << 4 | minor
    std::vector<XdatEntry> xdat;
    std::vector<SigElement> isg, osg; // input and output signature
    std::vector<uint8_t> native;      // the unpacked native blob ("FSSM")
    std::vector<Program> programs;    // spans point into `native`
    std::string error;                // empty when read completely
};

// Reads a container. On a malformed file `error` says what and where; what was read so far stays.
bool read_container(std::vector<uint8_t> file, Container& out);

// An offline compute pipeline (D3D12XBOX_DESERIALIZE_COMPUTE_PIPELINE_STATE, the title's own shader cache): the
// stage's native code (CS.pGpuInstructions), its metadata (CS.pMetaData) and the pipeline's state packet
// (pPacket). Fills `out` with one CS program as if it came from a container (no signatures). README.md, 2a.
bool read_offline_compute(std::span<const uint8_t> code, std::span<const uint8_t> meta, std::span<const uint8_t> packet, Container& out);

// An offline graphics pipeline (D3D12XBOX_DESERIALIZE_GRAPHICS_PIPELINE_STATE): the state packet, the pipeline
// metadata (render target formats, input layout, ...) and per stage code + stage metadata. README.md, 2b.
struct OfflineStageBlobs {
    std::span<const uint8_t> code, meta;
    bool empty() const { return code.empty(); }
};
struct OfflinePipelineBlobs {
    std::span<const uint8_t> packet, meta;
    OfflineStageBlobs ps, vs, gs, es, hs, ls, fs;
};
// The registers and descriptions the translator and the host pipeline need, read from packet and metadata.
struct OfflinePipeline {
    uint32_t kind = 0;            // packet word 1: 4 vertex pipeline (VS + PS), 6 mesh pipeline (GS stage + PS)
    uint32_t mesh_lanes = 0, mesh_prim = 2;  // mesh pipeline: lanes of the group (max of threads and outputs), output primitive
    uint32_t vb_table = 0;        // packet word 3 bits 6..16: bit 0 the vertex stage fetches, the rest the dword offset
                                  // of the vertex buffer descriptors in the table s[0:1] points at
    // shader stage registers
    uint32_t rsrc1_vs = 0, rsrc2_vs = 0, rsrc1_ps = 0, rsrc2_ps = 0;
    uint32_t ps_input_ena = 0, ps_num_interp = 0, ps_cntl[32] = {};
    bool ps_w32 = false;
    uint32_t z_format = 0, db_shader_control = 0, col_format = 0, cb_shader_mask = 0, vs_out_config = 0, pos_format = 0;
    uint32_t pa_cl_vs_out_cntl = 0;
    // fixed-function state
    uint32_t cb_color_control = 0, clip_cntl = 0, su_sc_mode_cntl = 0, sc_mode_cntl0 = 0;
    float poly_clamp = 0, poly_slope = 0, poly_offset = 0;
    uint32_t depth_control = 0, stencil_control = 0, stencil_ref_mask = 0, stencil_ref_mask_bf = 0, alpha_to_mask = 0;
    uint32_t target_mask = 0, blend[8] = {}, aa_mask = 0, conservative = 0;
    // pipeline metadata (D3D12 values)
    uint32_t rt_format[8] = {}, num_rt = 0, dsv_format = 0, topology = 0, strip_cut = 0, samples = 1, sample_mask = ~0u;
    uint32_t raster_flags = 0;     // bit 1 multisample, bit 2 antialiased lines, bit 3 conservative
    uint32_t logic_op[8] = {}, logic_enable = 0;
    std::vector<Program::LayoutElement> layout;
    bool has_meta = false;
};
bool read_offline_pipeline(const OfflinePipelineBlobs& in, OfflinePipeline& out, std::string& error);
struct GraphicsState;
bool decode_graphics_state(const OfflinePipeline& p, GraphicsState& s, std::string& error);
// Root layout of an offline program from its used-resource entries (they say where each root argument arrives).
void synthesize_root_layout(Program& g, uint32_t user_sgpr);
// One stage of an offline graphics pipeline as a program (HwStage VS or PS) with signatures of our own: vertex
// outputs and pixel inputs are rows 1.. by parameter number (row 0 the position).
bool read_offline_graphics(const OfflinePipelineBlobs& in, const OfflinePipeline& p, HwStage stage, Container& out);
bool read_file(const char* path, std::vector<uint8_t>& out);

// zlib stream (RFC 1950/1951) to bytes; our own small decoder, the layer has no zlib dependency.
bool inflate_zlib(std::span<const uint8_t> in, std::vector<uint8_t>& out, size_t expected);

const char* root_type_name(uint32_t);
const char* resource_type_name(uint32_t);
const char* resource_class_name(uint32_t);
const char* resource_kind_name(uint32_t);

}  // namespace xs
