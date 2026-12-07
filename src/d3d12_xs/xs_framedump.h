// Selected passes and address-value series. With XL_FRAME_DUMP unset the
// function tables are untouched. See the frame dump section of README.md.
#pragma once

namespace xs {
void framedump_init();   // after the tables are filled (tables_init)
bool framedump_on();     // XL_FRAME_DUMP is set (the pipeline builders keep the stages' bindings for it)
void framedump_copied(uint64_t dest, uint64_t source);   // a descriptor copy the module makes itself (descriptor_sync)
}  // namespace xs
