#include "perf.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#endif

/* Eight subdivisions per power of two; exact for the first eight ns.
 * Bucket zero counts zero; unused low buckets are never populated. */
enum { BUCKETS = 1 + 64 * 8 };
typedef struct {
    _Atomic uint64_t bins[BUCKETS], max;
} Histogram;

static Histogram hist[MD_PERF_COUNT];
#define MD_PERF_NAME(name) #name,
static const char *const names[] = { MD_PERF_STAGES(MD_PERF_NAME) };
#undef MD_PERF_NAME

bool md_perf_enabled;
static const char *report;
static uint64_t started, cpu_started;
static _Atomic uint64_t timeline[MD_PERF_MARK_COUNT];
#define MD_PERF_MARK_NAME(name) #name,
static const char *const mark_names[] = { MD_PERF_MILESTONES(MD_PERF_MARK_NAME) };
#undef MD_PERF_MARK_NAME

void md_perf_mark(MdPerfMark mark) {
    uint64_t unset = 0;
    if (!atomic_load_explicit(&timeline[mark], memory_order_relaxed))
        atomic_compare_exchange_strong_explicit(&timeline[mark], &unset, md_monotonic_ns(),
                                                memory_order_relaxed, memory_order_relaxed);
}

unsigned md_perf_bucket(uint64_t ns) {
    if (!ns) return 0;
    unsigned p = 0;
    uint64_t v = ns;
    for (unsigned s = 32; s; s >>= 1) {
        if (v >> s) { v >>= s; p += s; }
    }
    uint64_t base = UINT64_C(1) << p;
    unsigned part = p >= 3 ? (unsigned)((ns - base) >> (p - 3))
                           : (unsigned)((ns - base) << (3 - p));
    return 1 + p * 8 + part;
}

uint64_t md_perf_bucket_max(unsigned bucket) {
    if (!bucket) return 0;
    unsigned p = (bucket - 1) / 8, part = (bucket - 1) % 8;
    uint64_t base = UINT64_C(1) << p;
    return p >= 3 ? base + (((uint64_t)part + 1) << (p - 3)) - 1
                  : base + (part >> (3 - p));
}

void md_perf_record(MdPerfStage stage, uint64_t ns) {
    Histogram *h = &hist[stage];
    atomic_fetch_add_explicit(&h->bins[md_perf_bucket(ns)], 1, memory_order_relaxed);
    uint64_t max = atomic_load_explicit(&h->max, memory_order_relaxed);
    while (max < ns && !atomic_compare_exchange_weak_explicit(
            &h->max, &max, ns, memory_order_relaxed, memory_order_relaxed)) {}
}

static uint64_t cpu_ns(void) {
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
    return 100 * ((((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) +
                  (((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime));
#else
    struct rusage r;
    if (getrusage(RUSAGE_SELF, &r)) return 0;
    return (uint64_t)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000000u +
           (uint64_t)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1000u;
#endif
}

void md_perf_init(void) {
    report = getenv("MD_PERF_REPORT");
    if (!report || !*report) return;
    started = md_monotonic_ns();
    atomic_store_explicit(&timeline[MD_PERF_MARK_process_start], started, memory_order_relaxed);
    cpu_started = cpu_ns();
    md_perf_enabled = true;
}

static uint64_t quantile(const Histogram *h, uint64_t count, unsigned pct, uint64_t max) {
    if (!count) return 0;
    uint64_t rank = (count * pct + 99) / 100;
    for (unsigned i = 0; i < BUCKETS; i++) {
        uint64_t n = atomic_load_explicit(&h->bins[i], memory_order_relaxed);
        if (n >= rank) {
            uint64_t upper = md_perf_bucket_max(i);
            return upper < max ? upper : max;
        }
        rank -= n;
    }
    return max;
}

void md_perf_finish(void) {
    if (!md_perf_enabled) return;
    uint64_t wall = md_monotonic_ns() - started, cpu = cpu_ns() - cpu_started;
    FILE *out = fopen(report, "w");
    if (!out) { perror("MD_PERF_REPORT"); return; }
    fprintf(out, "{\"wall_ns\":%" PRIu64 ",\"cpu_ns\":%" PRIu64 ",\"stages\":{", wall, cpu);
    for (unsigned s = 0; s < MD_PERF_COUNT; s++) {
        Histogram *h = &hist[s];
        uint64_t count = 0, max = atomic_load_explicit(&h->max, memory_order_relaxed);
        for (unsigned i = 0; i < BUCKETS; i++)
            count += atomic_load_explicit(&h->bins[i], memory_order_relaxed);
        fprintf(out, "%s\n  \"%s\":{\"count\":%" PRIu64 ",\"p50_ns\":%" PRIu64
            ",\"p95_ns\":%" PRIu64 ",\"p99_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 "}",
            s ? "," : "", names[s], count, quantile(h, count, 50, max),
            quantile(h, count, 95, max), quantile(h, count, 99, max), max);
    }
    fputs("\n},\"timeline_monotonic_ns\":{", out);
    const char *separator = "";
    for (unsigned i = 0; i < MD_PERF_MARK_COUNT; i++) {
        uint64_t stamp = atomic_load_explicit(&timeline[i], memory_order_relaxed);
        if (!stamp) continue;
        fprintf(out, "%s\n  \"%s\":%" PRIu64, separator, mark_names[i], stamp);
        separator = ",";
    }
    fputs("\n}}\n", out);
    if (fclose(out)) perror("MD_PERF_REPORT");
}
