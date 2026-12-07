// Opt-in per-present CPU measurements. Report CPU cycles inside an outer D3D
// entry separately from elapsed time blocked in that entry. The thread start
// module distinguishes title jobs from the layer's workers in the residual.
#include "xs_cost.h"
#include "xl_mem.h"
#include <tlhelp32.h>
namespace xs {
namespace {
struct Row {
    DWORD tid;
    HANDLE thread;
    char module[MAX_PATH];
    std::atomic<uint64_t> api, deserial, calls, compile, builds;
    uint64_t last[7];
    bool sampled;
};
constexpr unsigned limit = 1024;
Row rows[limit];
unsigned count;
SRWLOCK lock = SRWLOCK_INIT;
thread_local Row* local;
thread_local unsigned depth;
std::atomic<bool> stopped;
uint64_t qpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
Row* add(DWORD tid) {  // lock held
    for (unsigned i=0; i<count; ++i) if (rows[i].tid == tid) return &rows[i];
    if (count == limit) return nullptr;
    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) return nullptr;
    Row& r = rows[count++];
    r.thread = h; r.tid = tid;
    using Query = LONG(NTAPI*)(HANDLE,int,void*,ULONG,ULONG*);
    static auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    void* start = nullptr;
    HMODULE m = nullptr;
    char name[MAX_PATH]{};
    if (query && query(h,9,&start,sizeof(start),nullptr) >= 0 &&
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          static_cast<const char*>(start), &m) && GetModuleFileNameA(m,name,MAX_PATH)) {
        const char* slash = strrchr(name,'\\');
        strcpy_s(r.module,slash ? slash+1 : name);
    }
    return &r;
}
Row* current() {
    if (!local && !stopped) {
        AcquireSRWLockExclusive(&lock);
        if (!stopped) local = add(GetCurrentThreadId());
        ReleaseSRWLockExclusive(&lock);
    }
    return local;
}
void discover() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 t{sizeof(t)};
    if (Thread32First(snapshot,&t)) do {
        if (t.th32OwnerProcessID == GetCurrentProcessId()) add(t.th32ThreadID);
    } while (Thread32Next(snapshot,&t));
    CloseHandle(snapshot);
}
}
ProfileScope::ProfileScope(bool d) : cycles(0), ticks(0), deserialize(d) {
    if (!depth++) { current(); QueryThreadCycleTime(GetCurrentThread(), &cycles); }
    if (d) ticks = qpc();
}
ProfileScope::~ProfileScope() {
    if (deserialize && local) { ++local->calls; local->deserial += qpc()-ticks; }
    if (!--depth && cycles && local) {
        ULONG64 end;
        if (QueryThreadCycleTime(GetCurrentThread(),&end)) local->api += end-cycles;
    }
}
void profile_compile(uint64_t tsc) {
    if (auto* r = current()) { ++r->builds; r->compile += tsc; }
}
void profile_frame(FILE* file, uint64_t frame) {
    static uint64_t last_qpc, last_pacing, last_wait[W_COUNT], last_faults, last_ns;
    static LARGE_INTEGER freq{};
    AcquireSRWLockExclusive(&lock);
    if (!last_qpc || frame % 30 == 0) discover();
    if (!last_qpc) {
        QueryPerformanceFrequency(&freq);
        fprintf(file,"# thread frame tid start_module cpu_ms cycles d3d_cycles deserialize_calls deserialize_ms cold_host_builds cold_host_ms\n");
        fprintf(file,"# frame frame elapsed_ms X4_faults X4_ms pacing_ms fence_present_ring_ms title_event_ms drain_ms item_capacity_ms other_fence_ms raw_directory_ms\n");
    }
    uint64_t now = qpc(), pacing = frame_pacing_ticks();
    xl_mem_watch_stats w{}; xl_mem_get_watch_stats(&w);
    fprintf(file,"frame\t%llu\t%.5f\t%llu\t%.6f\t%.6f",frame,last_qpc ? (now-last_qpc)*1000./freq.QuadPart : 0.,
        w.handler_faults-last_faults,(w.handler_ns_sum-last_ns)/1e6,(pacing-last_pacing)*1000./freq.QuadPart);
    last_qpc=now; last_ns=w.handler_ns_sum; last_faults=w.handler_faults; last_pacing=pacing;
    for (unsigned i=0;i<W_COUNT;++i) {
        uint64_t t=submit_counters.cpu_wait_ticks[i].load();
        fprintf(file,"\t%.6f",(t-last_wait[i])*1000./freq.QuadPart);
        last_wait[i]=t;
    }
    fputc('\n',file);
    for (unsigned i=0;i<count;++i) {
        Row& r=rows[i]; FILETIME create,exit,k,u; ULONG64 total;
        if (!GetThreadTimes(r.thread,&create,&exit,&k,&u) || !QueryThreadCycleTime(r.thread,&total)) continue;
        ULARGE_INTEGER kernel{},user{};
        kernel.LowPart=k.dwLowDateTime; kernel.HighPart=k.dwHighDateTime;
        user.LowPart=u.dwLowDateTime; user.HighPart=u.dwHighDateTime;
        uint64_t data[]={kernel.QuadPart+user.QuadPart,total,r.api.load(),r.calls.load(),r.deserial.load(),r.builds.load(),r.compile.load()};
        uint64_t delta[7];
        for (int j=0;j<7;++j) { delta[j]=data[j]-r.last[j]; r.last[j]=data[j]; }
        if (r.sampled && (delta[0] || delta[1] || delta[2]))
            fprintf(file,"thread\t%llu\t%lu\t%s\t%.4f\t%llu\t%llu\t%llu\t%.6f\t%llu\t%.6f\n",frame,r.tid,
                r.module,delta[0]/10000.,delta[1],delta[2],delta[3],delta[4]*1000./freq.QuadPart,delta[5],tsc_ms(delta[6]));
        r.sampled=true;
    }
    ReleaseSRWLockExclusive(&lock);
}
void profile_stop() {
    AcquireSRWLockExclusive(&lock);
    stopped=true;
    for (unsigned i=0;i<count;++i) CloseHandle(rows[i].thread);
    xl::log("d3d12_xs world CPU profile: %u thread handles released (capacity %u)",count,limit);
    ReleaseSRWLockExclusive(&lock);
}
}
