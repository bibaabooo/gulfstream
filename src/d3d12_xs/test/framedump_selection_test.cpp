#include "xs_framedump_selection.h"

#include <cstdio>

#define EXPECT(expr) do { if (!(expr)) { std::printf("line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main() {
    xs::dump::Selection s;
    EXPECT(s.list(943) && s.program(0) && s.target(0));
    EXPECT(s.parse_lists(L" 0 , 3-5, 10, 12-15 "));
    EXPECT(s.list(0) && s.list(3) && s.list(4) && s.list(5) && s.list(10) && s.list(15));
    EXPECT(!s.list(1) && !s.list(6) && !s.list(11) && !s.list(16));
    EXPECT(!s.parse_lists(L"5-3") && !s.parse_lists(L"5,") && !s.parse_lists(L"1-2-3"));
    EXPECT(!s.parse_lists(L"18446744073709551616") && s.list(4));
    EXPECT(xs::dump::hex_list(L"0xAB, 11, ab, 0X9", s.programs));
    EXPECT(s.programs.size() == 3 && s.program(0xab) && s.program(0x11) && !s.program(0));
    EXPECT(!xs::dump::hex_list(L"0x,ff", s.programs) && !xs::dump::hex_list(L"-1", s.programs));
    EXPECT(xs::dump::hex_list(L"121da2fb00", s.addresses));
    EXPECT(s.target(0x121da2fb00) && !s.target(0x121da2fb01));
    EXPECT(xs::dump::sample_row(1, 0) == 0 && xs::dump::sample_row(4, 3) == 3);
    // A constant buffer view written in place: the tonemap's table entry 42 of world run t1 (claude-tonemap), whose
    // dump record was an older placed typeless view of the slot. The SDK's tags (d3d12_xs.h), not included here.
    {
        const uint64_t stride_tag = 0x0010000000000000ull, format_tag = 0x0002403C00000000ull;
        const uint32_t cbv[4] = {0x817ed210, 0x00100000, 0x00000057, 0x0002403c};
        uint64_t at = 0, bytes = 0;
        EXPECT(xs::dump::inplace_cbv(cbv, stride_tag, format_tag, &at, &bytes) && at == 0x817ed210 && bytes == 1392);
        const uint32_t high[4] = {0x00000000, 0x00100012, 0x00000001, 0x0002403c};   // address 0x12'00000000, 16 bytes
        EXPECT(xs::dump::inplace_cbv(high, stride_tag, format_tag, &at, &bytes) && at == 0x1200000000ull && bytes == 16);
        // negative: the module's identity words of a view (tag 'XB'), and each tag on its own
        const uint32_t tag[4] = {0x58420001, 0x404bf68b, 0x00000066, 0x1809f6ed};
        const uint32_t no_stride[4] = {0x817ed210, 0x00000000, 0x00000057, 0x0002403c};
        const uint32_t no_format[4] = {0x817ed210, 0x00100000, 0x00000057, 0x00024030};
        EXPECT(!xs::dump::inplace_cbv(tag, stride_tag, format_tag, &at, &bytes));
        EXPECT(!xs::dump::inplace_cbv(no_stride, stride_tag, format_tag, &at, &bytes));
        EXPECT(!xs::dump::inplace_cbv(no_format, stride_tag, format_tag, &at, &bytes));
    }
    // Raw on the host: the raw flag, or a placed R32_TYPELESS view without a stride (not a resource's typeless view, not
    // a structured one).
    EXPECT(xs::dump::host_raw(true, false, 0, 0) && xs::dump::host_raw(false, true, 39, 0));
    EXPECT(xs::dump::host_raw(false, false, 39, 0) && !xs::dump::host_raw(false, true, 39, 16) &&
           !xs::dump::host_raw(false, true, 42, 0));
    EXPECT(xs::dump::sample_row(9, 0) == 1 && xs::dump::sample_row(9, 1) == 3 &&
           xs::dump::sample_row(9, 2) == 5 && xs::dump::sample_row(9, 3) == 7);
    std::puts("frame dump selection and sample rows passed");
}
