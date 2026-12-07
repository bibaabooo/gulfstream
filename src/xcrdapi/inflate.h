// xcrdapi: zlib (RFC 1950) streams with raw deflate (RFC 1951) inside, decoded into a buffer of known size.
//
// Our own decoder, written for DirectStorage's zlib stage: the output size is known up front (DestinationSize or
// IntermediateSize), the whole input is in memory, and the result is checked with the stream's Adler-32. No state
// survives a call, nothing is allocated (the Huffman tables live on the caller's stack, 20 KiB).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace xl_inflate {

enum Result : int {
    Ok = 0,
    BadHeader,   // not a zlib header (method, window, check bits) or it asks for a preset dictionary
    BadData,     // the deflate data is invalid (block type, code lengths, codes, distance too far back)
    Parity,      // the data decoded, but the Adler-32 at the end does not match
    Overflow,    // the stream produces more bytes than the output holds
    Truncated,   // the input ends before the stream does
};

struct Outcome {
    Result result;
    size_t produced;   // bytes written to the output
    size_t consumed;   // bytes of input used, header and Adler-32 included (on success)
};

// Decodes one zlib stream from `in` into `out` (at most `out_size` bytes). Bytes of `out` beyond `produced` may be
// overwritten by up to 8 bytes of garbage: callers give the real destination size.
Outcome zlib(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size);

// Raw deflate without the zlib wrapper (exposed for the tests).
Outcome deflate(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size);

uint32_t adler32(uint32_t adler, const uint8_t* data, size_t size);

const char* name(Result r);

}  // namespace xl_inflate
