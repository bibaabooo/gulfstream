#include <cstdint>
#include <cstdio>
#include "../xs_range.h"
#include "../xs_buffer_uav.h"
using namespace xs;

// The dword-view span rule (xs_range.h dword_span, translator 118), rule by rule, table-driven. Each row is checked
// against the rule and against the rule with that row's own rule removed (the row's `without` expectation, e.g. a start
// off 4 bytes that would otherwise give a view): a rule that is removed, reordered or weakened fails here. Then every
// start 0..15 (dword views at 4/8/12 mod 16: what raw views refused), every tail 1..3, both size limits and the
// created-resource form (dword_view_range).
struct DwordRow { uint64_t start, bytes, host; bool structured; DwordSpan want; uint64_t first; uint32_t count; bool tail; };
static DwordSpan dword_span_without(int rule, uint64_t start, uint64_t bytes, uint64_t host, bool structured, DwordView* v) {
    // The same rule with rule `rule` (1..5) left out: a mutation of dword_span.
    if (rule != 1 && start % 4) return DwordSpan::NotOn4;
    if (rule != 2 && bytes / 4 == 0) return DwordSpan::NoElements;
    if (rule != 3 && (start > host || bytes > host - start)) return DwordSpan::Extent;
    const uint64_t dwords = rule == 4 ? (bytes + 3) / 4 : bytes / 4;   // (rule 4 removed: ceil, the spec's first draft)
    if (rule != 5 && (dwords > UINT32_MAX || (!structured && dwords > 0x3fffffffull))) return DwordSpan::Huge;
    v->first = start / 4;
    v->count = uint32_t(dwords);
    v->tail = bytes % 4 != 0;
    return DwordSpan::Ok;
}
static int dword_rules() {
    const DwordRow rows[] = {
        {12, 40, 4096, false, DwordSpan::Ok, 3, 10, false},                 // raw view at 12 mod 16: a dword view now
        {4, 48, 4096, true, DwordSpan::Ok, 1, 12, false},                   // structured s24 x 2 at 4 mod 16
        {2, 16, 4096, false, DwordSpan::NotOn4, 0, 0, false},               // rule 1
        {0x120000aec1ull, 16, UINT64_MAX, false, DwordSpan::NotOn4, 0, 0, false},   // the CBV of t1 off 4 bytes
        {8, 3, 4096, true, DwordSpan::NoElements, 0, 0, false},             // rule 2
        {8, 0, 4096, false, DwordSpan::NoElements, 0, 0, false},
        {4092, 8, 4096, false, DwordSpan::Extent, 0, 0, false},             // rule 3
        {4100, 4, 4096, false, DwordSpan::Extent, 0, 0, false},
        {16, 10, 4096, true, DwordSpan::Ok, 4, 2, true},                     // rule 4: floor, tail counted
        {0, 0x100000000ull * 4, UINT64_MAX, true, DwordSpan::Huge, 0, 0, false},        // rule 5, structured
        {0, 0x40000000ull * 4, UINT64_MAX, false, DwordSpan::Huge, 0, 0, false},        // rule 5, raw / CBV
        {0, 0x40000000ull * 4, UINT64_MAX, true, DwordSpan::Ok, 0, 0x40000000u, false}, // structured may pass 1 GiB dwords
        {0, 0x3fffffffull * 4, UINT64_MAX, false, DwordSpan::Ok, 0, 0x3fffffffu, false},
    };
    int n = 0;
    for (const DwordRow& r : rows) {
        ++n;
        DwordView v;
        const DwordSpan got = dword_span(r.start, r.bytes, r.host, r.structured, &v);
        if (got != r.want || (got == DwordSpan::Ok && (v.first != r.first || v.count != r.count || v.tail != r.tail))) {
            printf("dword span row %d: got %d (%llu, %u, %d), want %d\n", n, int(got), (unsigned long long)v.first, v.count,
                   int(v.tail), int(r.want));
            return 1;
        }
    }
    // Negative controls: each rule removed in turn must change at least one row's verdict or view.
    for (int rule = 1; rule <= 5; ++rule) {
        bool caught = false;
        for (const DwordRow& r : rows) {
            DwordView a, b;
            const DwordSpan x = dword_span(r.start, r.bytes, r.host, r.structured, &a);
            const DwordSpan y = dword_span_without(rule, r.start, r.bytes, r.host, r.structured, &b);
            caught |= x != y || (x == DwordSpan::Ok && (a.first != b.first || a.count != b.count));
        }
        if (!caught) {
            printf("dword span: removing rule %d changes no row (the table does not test it)\n", rule);
            return 2;
        }
    }
    // Every start 0..15 with 64 bytes: on 4 -> a view at start / 4, else null; raw views took 0 only.
    for (uint64_t s = 0; s < 16; ++s) {
        DwordView v;
        const DwordSpan got = dword_span(s, 64, 4096, false, &v);
        if ((s % 4 == 0) != (got == DwordSpan::Ok) || (got == DwordSpan::Ok && (v.first != s / 4 || v.count != 16))) return 3;
        if (s % 4 && got != DwordSpan::NotOn4) return 3;
    }
    for (uint64_t t = 1; t <= 3; ++t) {   // tails: floor, the view is written
        DwordView v;
        if (dword_span(32, 20 + t, 4096, true, &v) != DwordSpan::Ok || v.count != 5 || !v.tail) return 4;
    }
    // Created resources: the view's elements in the resource, the resource at its offset in the host buffer.
    DwordView v;
    if (dword_view_range(4096, 65536, 1028, 24, 2, 3, true, &v) != DwordSpan::Ok || v.first != (1028 + 48) / 4 || v.count != 18)
        return 5;
    if (dword_view_range(4096, 65536, 1026, 4, 0, 1, false, &v) != DwordSpan::NotOn4 ||          // offset off 4 bytes
        dword_view_range(64, 65536, 0, 24, 2, 1, true, &v) != DwordSpan::Extent ||                  // past the title resource
        dword_view_range(4096, 4096, 4080, 4, 2, 4, false, &v) != DwordSpan::Extent ||              // past the host buffer
        dword_view_range(4096, 65536, 0, 4, 1, 0, false, &v) != DwordSpan::NoElements ||
        dword_view_range(UINT64_MAX, UINT64_MAX, 0, 24, UINT64_MAX / 8, 1, true, &v) != DwordSpan::Extent ||   // overflow
        dword_view_range(4096, 65536, 0, 0, 0, 1, true, &v) != DwordSpan::Extent)
        return 6;
    puts("dword view span rule: 13 rows, 5 rule mutations caught, starts 0..15, tails 1..3, created resources: pass");
    return 0;
}

int main() {
    if (descriptor_span(32, 31, 1) != 1 || descriptor_span(32, 31, 3) != 1 || descriptor_span(32, 32, 1) != 0 ||
        descriptor_span(UINT32_MAX, UINT32_MAX - 1, UINT32_MAX) != 1)
        return 7;
    // The old destination-only check admits three entries when the source only has one.
    if (descriptor_span(256, 0, 3) != 3 || descriptor_span(32, 31, 3) == 3)
        return 8;
    uint64_t first = 63;
    if (!buffer_view_range(256, 4096, 128, 4, 1, false, &first) || first != 95)
        return 1;
    first = 64;
    if (buffer_view_range(256, 4096, 128, 4, 1, false, &first) || first != 64)
        return 2;
    first = UINT64_MAX;
    if (buffer_view_range(256, 4096, 128, 4, 1, false, &first))
        return 3;
    first = 1;
    if (buffer_view_range(256, 4096, 128, 4, 1, true, &first))
        return 4;
    if (!argument_range(64, 4096, 128, 32, 2, 16) || argument_range(64, 4096, 128, 32, 3, 16) ||
        argument_range(64, 144, 128, 16, 1, 4) || argument_range(64, UINT64_MAX, UINT64_MAX - 8, 16, 1, 4) ||
        argument_range(64, 4096, 128, 2, 1, 16))
        return 5;
    // Control: the previous host-only limit accepts a read in the adjacent title allocation.
    if ((uint64_t(64 + 1) * 4 + 128) > 4096)
        return 6;
    const uint32_t a = buffer_uav_publication(5, 32), b = buffer_uav_publication(next_descriptor_generation(a), 32);
    const uint32_t magic = kBufferTag | 3;
    // No data after the four descriptor words participates in the proof.
    const uint32_t words[4] = {magic, 73, a, buffer_uav_check(magic, 73, a, 42)};
    if (!buffer_uav_current(words, 3, 73, a, 42) || buffer_uav_uint_bits(a) != 32 ||
        buffer_uav_current(words, 3, 73, b, 42) || buffer_uav_current(words, 3, 73, a, 43) ||
        buffer_uav_current(words, 3, 74, a, 42))
        return 9;
    if (buffer_uav_uint_bits(buffer_uav_publication(1, 8)) != 8 ||
        buffer_uav_uint_bits(buffer_uav_publication(2, 16)) != 16 ||
        buffer_uav_uint_bits(buffer_uav_publication(3, 0)) != 0)
        return 10;
    uint64_t raw_first = 0;
    uint32_t raw_count = 0;
    if (raw_uav_span(1, 3, 16, 64, &raw_first, &raw_count) != RawUav::Alias || raw_first != 4 || raw_count != 12 ||
        raw_uav_span(4, 1, 4, 32, &raw_first, &raw_count) != RawUav::Alias || raw_first != 4 || raw_count != 1 ||
        raw_uav_span(5, 1, 4, 32, &raw_first, &raw_count) != RawUav::Alias || raw_first != 5 || raw_count != 1 ||
        raw_uav_span(1, 1, 2, 32, &raw_first, &raw_count) != RawUav::Alignment ||
        raw_uav_span(0, 0, 4, 32, &raw_first, &raw_count) != RawUav::Unbacked ||
        raw_uav_span(0, 1, 4, 0, &raw_first, &raw_count) != RawUav::Unbacked ||
        raw_uav_span(UINT64_MAX, 1, 4, 32, &raw_first, &raw_count) != RawUav::Extent ||
        raw_uav_span(4, 5, 4, 32, &raw_first, &raw_count) != RawUav::Extent ||
        raw_uav_span(0, UINT32_MAX, 8, UINT64_MAX, &raw_first, &raw_count) != RawUav::Extent)
        return 11;
    if (int failed = dword_rules()) return 20 + failed;
    puts("buffer and indirect ranges pass, host-only control admits a cross-allocation read");
    puts("buffer UAV publication and alias span checks pass");
}
