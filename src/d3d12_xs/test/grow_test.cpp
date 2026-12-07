// grow_test: the texture record table's commit-as-it-grows (xs_grow.h) reaches every record of its reservation.
// Negative control: the previous rule (always 64 KiB from the current end) fails its last commit, leaving records
// uncommitted, with the record size and count the game used (352 bytes, 131072 records).
#include "xs_grow.h"
#include <stdio.h>
#include <string.h>
static bool old_rule(void* base, uint32_t* committed, size_t record) {
    void* r = VirtualAlloc((char*)base + (size_t)*committed * record, 65536, MEM_COMMIT, PAGE_READWRITE);
    *committed += (uint32_t)(65536 / record);
    return r != nullptr;
}
static bool writable(void* p) {
    MEMORY_BASIC_INFORMATION m{};
    return VirtualQuery(p, &m, sizeof m) && m.State == MEM_COMMIT;
}
int main() {
    const uint32_t max = 1u << 17;
    const size_t record = 352;
    int failed = 0;
    for (int pass = 0; pass < 2; pass++) {
        char* base = (char*)VirtualAlloc(nullptr, record * max, MEM_RESERVE, PAGE_READWRITE);
        if (!base) return 1;
        uint32_t committed = 0, count = 0, refused = 0;
        bool all_writable = true;
        while (count < max) {
            if (count >= committed) {
                const bool ok = pass == 0 ? xs::grow_commit(base, &committed, max, record) : old_rule(base, &committed, record);
                if (!ok) refused++;
                if (!ok && pass == 0) break;
            }
            char* r = base + (size_t)count * record;
            if (!writable(r) || !writable(r + record - 1)) { all_writable = false; break; }
            memset(r, 0x5A, record);
            count++;
        }
        const bool good = count == max && refused == 0 && all_writable && (pass != 0 || !xs::grow_commit(base, &committed, max, record));
        printf("grow_test %s: %u of %u records writable, commits refused %u -> %s\n", pass == 0 ? "bounded rule" : "old rule (control)",
               count, max, refused, good ? "complete" : "INCOMPLETE");
        if (pass == 0 && !good) failed++;
        if (pass == 1 && good) failed++;   // the control must show the defect
        if (pass == 0 && good) {
            // Shrink back to 100 live records, verify trailing pages are decommitted and live ones stay writable,
            // then grow back to max again.
            const size_t dropped = xs::shrink_commit(base, &committed, record, 100);
            const bool shrunk_ok = dropped >= 40 * 1048576ull && writable(base + 99 * record) &&
                                   writable(base + 100 * record - 1) && !writable(base + 65536 * 2);
            count = 100;
            while (shrunk_ok && count < max) {
                if (count >= committed && !xs::grow_commit(base, &committed, max, record)) break;
                char* r = base + (size_t)count * record;
                if (!writable(r) || !writable(r + record - 1)) break;
                memset(r, 0xA5, record);
                count++;
            }
            if (!shrunk_ok || count != max) {
                printf("grow_test shrink/regrow FAILED: dropped %zu, count %u\n", dropped, count);
                failed++;
            }
        }
        VirtualFree(base, 0, MEM_RELEASE);
    }
    printf(failed ? "grow_test: FAILED\n" : "grow_test: passed (and its control failed as it must)\n");
    return failed;
}
