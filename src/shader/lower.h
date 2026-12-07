// xshader: machine program -> IR (lower.cpp) and IR -> HLSL (emit_hlsl.cpp).
#pragma once
#include <string>
#include <vector>

#include "ir.h"
#include "xs_container.h"

namespace xs {

bool light_packing_enabled();
bool pixel_depth_enabled();       // XS_PIXEL_DEPTH=0 selects the v81 pixel depth mapping for A/B
bool per_lane_forms_enabled();    // XS_PER_LANE=0: cross-lane compute stays in the wave model (part of the cache key)
// The host-wave layout `hybrid_step0 probe` confirmed on this PC's driver for a 1-D group of n threads (README.md 11.12)
bool paired_layout_confirmed(uint32_t threads);
// XS_PER_LANE_GLOOPS=1: the per-lane forms also for programs with group barriers inside loops (held back, README.md 11.15)
bool per_lane_gloops_enabled();
// XS_PER_LANE_BREAK_LOOPS=1: paired programs keep their plain loops in the first shape, `while (true)` with `continue`
// and `break` (README.md 11.16 / 11.18: the control; that shape hung the RTX 5080). Part of the cache key.
bool per_lane_break_loops();
// XL_F16_TRANSCENDENTAL_EXACT=1: refuse v_rcp/sqrt/rsq/log/exp_f16 instead of using the host's functions (part of the
// cache key)
bool f16_transcendentals_exact();
bool images_wave_enabled();       // XS_IMAGES_WAVE=1: translator 54 forms in the wave model (cache key)
bool mixed_wave_enabled();        // XS_MIXED_WAVE=1: translator 104 mixed-texture programs in the wave model (cache key)
bool refusal_offsets_enabled();   // XS_WHERE, also part of the cache key for refusal messages

// Lowers a program in the lane model (wave = false) or the wave model. False with `error` naming the first
// thing in the way; `needs_wave` is set when the lane model is the wrong tool (cross-lane code) rather than
// something neither model does yet. `retry_verdict` (optional): the lane model's verdict is a cross-lane refusal that
// only a retry of the scalar proof reached (RetryOrder): a program the wave model may now run that it was never offered
// before translator 109 (translate.cpp keeps it out of the software wave model).
bool lower_program(const Program& g, bool wave, ir::Function& f, size_t& instructions, std::string& error, bool& needs_wave,
                   const std::vector<SigElement>* input_signature = nullptr, const std::vector<SigElement>* output_signature = nullptr,
                   bool runtime_samplers = false, bool* retry_verdict = nullptr, bool explicit_lane_cs = false);

// Test-only: same native schedule proof, no automatic CS admission.
bool lower_min_waterfall_fixture(const Program& g, ir::Function& f, std::string& error);

// The order of lower_program's attempts and the verdict when all fail (translator 109; AUDIT-fable M1 of gbcull). Attempt
// 0 is the plain lowering; 1 the guarded scalar proof; 2-4 the correlated proof, each adding a duplicated join at the
// instruction of the last scalar refusal. A scalar (path) refusal of attempt 0 goes on to the retries, also in the wave
// model; any other refusal of attempt 0 is the verdict. A retry that fails at a scalar refusal goes on (attempt 2 on adds
// the split point); one that fails otherwise at attempt 2 or later ends the retries. The verdict is attempt 0's refusal,
// except when a retry of the LANE model got past its scalar refusal to a cross-lane refusal that is not itself a path
// refusal: then the first such refusal, with needs_wave, so the program goes on to the wave model. That refusal never ends
// the retries early: a later attempt that translates the program in the lane model keeps it there.
struct RetryOrder {
    enum class Step { Next, Split, Fail };
    explicit RetryOrder(bool wave) : wave(wave) {}
    // `scalar`: a path refusal (lower.cpp scalar_refusal); `at_instruction`: the refusal names an instruction to split at
    Step refused(unsigned attempt, const std::string& what, bool needs_wave, bool scalar, bool at_instruction) {
        if (attempt == 0) {
            first = what, first_needs_wave = needs_wave;
            return scalar ? Step::Next : Step::Fail;
        }
        if (!wave && needs_wave && !scalar && cross_lane.empty()) cross_lane = what;
        if (attempt < 2) return Step::Next;
        return scalar && at_instruction ? Step::Split : Step::Fail;
    }
    void verdict(std::string& error, bool& needs_wave) const {
        if (!cross_lane.empty()) error = cross_lane, needs_wave = true;
        else error = first, needs_wave = first_needs_wave;
    }
    bool retry_verdict() const { return !cross_lane.empty(); }

private:
    bool wave;
    std::string first, cross_lane;
    bool first_needs_wave = false;
};

// Lane model, thread group no larger than one wave: the native program has no barriers and relies on the wave
// running every instruction in all lanes before the next. Puts group barriers at points every thread passes
// exactly once, between the LDS accesses whose order matters. False (needs the wave model) when no such point
// separates two of them.
bool restore_lds_order(ir::Function& f, std::string& why);

// The program's code as it is translated: for the pixel stage, with the export code of every render target
// replaced by the variant for 32-bit channels (the driver patches this code per target format).
std::vector<uint8_t> translated_code(const Program& g, std::string* error = nullptr);

// What the emission of a per-lane form (ir::Function::form, README.md 11.11) found: why it does not apply (the text is
// empty then), and its sites (group barriers), order sites, ballot dwords and g-loops.
struct EmitInfo {
    std::string error;
    uint32_t sites = 0, order_sites = 0, ballots = 0, gloops = 0, barrier_loops = 0;
};
std::string emit_hlsl(const ir::Function& f, const Container& c, const Program& g, EmitInfo* info = nullptr);
// DXC target profile of a lowered program ("ps_6_6" where the quad model or descriptor heaps need shader model 6.6).
std::string shader_profile(const ir::Function& f);

}  // namespace xs
