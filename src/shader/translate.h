// xshader: native program -> host shader source. Design: README.md ("Translator").
#pragma once
#include <string>

#include "xs_container.h"
#include "xshader.h"

namespace xs {

struct Translation {
    bool ok = false;
    std::string error;    // what the translator does not handle yet (an opcode name, a construct), or empty
    std::string hlsl;     // host shader source
    std::string profile;  // DXC target profile, e.g. "cs_6_0"
    std::string entry;    // entry point name in `hlsl`
    size_t instructions = 0, statements = 0;
    Reflection refl;      // model, thread sizes, bindings (hash and stage are filled by the caller)
};

// Translates one program of a container. Never throws; a program it cannot translate yet names the reason.
Translation translate_program(const Container& c, const Program& g, const Options& options = {}, bool compiler_retry = false);

namespace ir { struct Function; }
// Buffers read as dwords (translator 118; translate.cpp): kinds 12/13 of tables become kind 11, entries read two ways are
// merged, and resources with signed min/max atomics get int elements (signed_dwords); signed AND unsigned min/max on one
// resource is refused by name (gate M3). Exposed for shader_test.
bool raw_buffers(ir::Function& f, std::string& error);

}  // namespace xs
