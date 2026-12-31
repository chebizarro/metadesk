#ifndef MD_STREAM_RTT_WINDOW_H
#define MD_STREAM_RTT_WINDOW_H

#include <stdbool.h>
#include <stdint.h>

/* Keep two completed 5 s buckets and the current partial bucket. A sample
 * survives for 10–15 s; older minima expire without promoting a lone spike
 * over the samples from the intervening buckets. */
#define MD_RTT_BUCKET_MS 5000u
#define MD_RTT_BUCKETS 3u

typedef struct {
    uint32_t start_ms, min[MD_RTT_BUCKETS];
    unsigned current;
    bool initialized;
} MdRttWindow;

static inline uint32_t md_rtt_window_add(MdRttWindow *w, uint32_t now_ms, uint32_t rtt_ms) {
    uint32_t steps = (now_ms - w->start_ms) / MD_RTT_BUCKET_MS;
    if (!w->initialized || steps >= MD_RTT_BUCKETS) {
        w->initialized = true;
        w->start_ms = now_ms;
        w->current = 0;
        for (unsigned i = 0; i < MD_RTT_BUCKETS; ++i) w->min[i] = UINT32_MAX;
    } else {
        w->start_ms += steps * MD_RTT_BUCKET_MS;
        while (steps--) {
            w->current = (w->current + 1) % MD_RTT_BUCKETS;
            w->min[w->current] = UINT32_MAX;
        }
    }
    if (rtt_ms < w->min[w->current]) w->min[w->current] = rtt_ms;
    uint32_t min = rtt_ms;
    for (unsigned i = 0; i < MD_RTT_BUCKETS; ++i)
        if (w->min[i] < min) min = w->min[i];
    return min;
}

#endif
