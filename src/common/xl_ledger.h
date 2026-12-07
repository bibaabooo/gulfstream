// gulfstream: the ledger of what a module holds (docs\unified-memory-design.md, D16). One row per KIND of thing a module
// owns: how many exist now and how many bytes they are, how many were made and destroyed since the start, the peak.
// Rows that exist because the title asked ("title-driven") go back to zero when the title has given everything back;
// rows of the layer's own singletons and pools are bounded and listed separately. A leak is a number that does not go
// back: the harness checks that, and the exit report prints every row.
//
// Header-only. The counters are relaxed atomics changed only where an object of the kind is made or destroyed (one
// locked add each, no lock); a report reads them without stopping anybody, so a row may be one change behind another.
// Used by xmem.dll (xl_mem_ledger) and meant for d3d12_xs.dll (XsMemLedger): both print the same line format.
#pragma once
#include <stddef.h>
#include <stdint.h>

// One row as a module hands it out (C layout, for the exports).
struct xl_ledger_row {
    const char* name;        // static text, e.g. "range.SHARED_WC" or "home.ram.section"
    uint32_t title_driven;   // 1: exists because the title asked; 0 at a clean end. 0: the layer's own (bounded)
    uint32_t reserved;
    int64_t objects_now, bytes_now;
    uint64_t created, destroyed;   // objects since the start
    int64_t peak_bytes;
};

#ifdef __cplusplus
#include <atomic>
#include "xl.h"

namespace xl {

struct LedgerKind {
    std::atomic<int64_t> objects{0}, bytes{0}, peak{0};
    std::atomic<uint64_t> created{0}, destroyed{0};

    void grow(int64_t delta) {
        int64_t now = bytes.fetch_add(delta, std::memory_order_relaxed) + delta;
        int64_t p = peak.load(std::memory_order_relaxed);
        while (now > p && !peak.compare_exchange_weak(p, now, std::memory_order_relaxed)) {
        }
    }
    void make(int64_t b) {
        objects.fetch_add(1, std::memory_order_relaxed);
        created.fetch_add(1, std::memory_order_relaxed);
        grow(b);
    }
    void drop(int64_t b) {
        objects.fetch_sub(1, std::memory_order_relaxed);
        destroyed.fetch_add(1, std::memory_order_relaxed);
        grow(-b);
    }
    void row(xl_ledger_row* out, const char* name, bool title) const {
        out->name = name;
        out->title_driven = title ? 1 : 0;
        out->reserved = 0;
        out->objects_now = objects.load(std::memory_order_relaxed);
        out->bytes_now = bytes.load(std::memory_order_relaxed);
        out->created = created.load(std::memory_order_relaxed);
        out->destroyed = destroyed.load(std::memory_order_relaxed);
        out->peak_bytes = peak.load(std::memory_order_relaxed);
    }
};

inline double ledger_mib(int64_t bytes) { return double(bytes) / 1048576.0; }

// The rows as log lines: in full, or (baseline given) as differences to it; rows that are zero and never changed are
// left out. Each line: "<module> ledger (<why>): <name> objects <n> (<made> made, <gone> gone) bytes <MiB> peak <MiB>".
inline void ledger_log(const char* module, const char* why, const xl_ledger_row* rows, size_t n, const xl_ledger_row* baseline) {
    for (size_t i = 0; i < n; i++) {
        const xl_ledger_row& r = rows[i];
        if (!r.created && !r.objects_now && !r.bytes_now && !r.peak_bytes) {
            continue;
        }
        if (baseline) {
            const xl_ledger_row& b = baseline[i];
            if (r.objects_now == b.objects_now && r.bytes_now == b.bytes_now && r.created == b.created) {
                continue;
            }
            xl::log("%s ledger (%s, since the baseline): %-24s objects %+lld (%llu made, %llu gone) bytes %+.2f MiB, now %lld / %.2f MiB",
                    module, why, r.name, (long long)(r.objects_now - b.objects_now), (unsigned long long)(r.created - b.created),
                    (unsigned long long)(r.destroyed - b.destroyed), ledger_mib(r.bytes_now - b.bytes_now), (long long)r.objects_now,
                    ledger_mib(r.bytes_now));
        } else {
            xl::log("%s ledger (%s): %-24s %s objects %lld (%llu made, %llu gone) bytes %.2f MiB, peak %.2f MiB", module, why, r.name,
                    r.title_driven ? "title" : "layer", (long long)r.objects_now, (unsigned long long)r.created,
                    (unsigned long long)r.destroyed, ledger_mib(r.bytes_now), ledger_mib(r.peak_bytes));
        }
    }
}

// After the title (or a test) gave everything back: every title-driven row must be 0. Prints "LEAK <module> <kind>
// <objects> <bytes>" for each that is not and returns how many.
inline size_t ledger_leaks(const char* module, const xl_ledger_row* rows, size_t n) {
    size_t leaks = 0;
    for (size_t i = 0; i < n; i++) {
        if (rows[i].title_driven && (rows[i].objects_now || rows[i].bytes_now)) {
            xl::log("LEAK %s %s %lld %lld", module, rows[i].name, (long long)rows[i].objects_now, (long long)rows[i].bytes_now);
            leaks++;
        }
    }
    return leaks;
}

}  // namespace xl
#endif
