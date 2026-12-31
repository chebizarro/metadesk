#ifndef MD_PERF_H
#define MD_PERF_H

#include "md_time.h"
#include <stdbool.h>
#include <stdint.h>

#define MD_PERF_STAGES(X) \
    X(acquire) X(owner_copy) X(scale) X(encode_convert) X(encode) \
    X(video_queue) X(video_send) X(video_receive) X(decode_submit) X(decode) \
    X(decode_convert) X(upload) X(present) X(capture_to_present) \
    X(frame_interval) X(first_frame) X(reconnect_first_frame) \
    X(audio_playout_estimate) X(audio_missing_block)

#define MD_PERF_ENUM(name) MD_PERF_##name,
typedef enum { MD_PERF_STAGES(MD_PERF_ENUM) MD_PERF_COUNT } MdPerfStage;
#undef MD_PERF_ENUM

/* Written before worker threads start; never changed by a worker. */
extern bool md_perf_enabled;
void md_perf_init(void);
void md_perf_finish(void);
void md_perf_record(MdPerfStage stage, uint64_t ns);
unsigned md_perf_bucket(uint64_t ns);
uint64_t md_perf_bucket_max(unsigned bucket);

#define MD_PERF_START() (md_perf_enabled ? md_monotonic_ns() : UINT64_C(0))
#define MD_PERF_END(stage, start) do { \
    if (start) md_perf_record(MD_PERF_##stage, md_monotonic_ns() - (start)); \
} while (0)
#define MD_PERF_SINCE(stage, start, now) do { \
    if ((start) && (now) >= (start)) md_perf_record(MD_PERF_##stage, (now) - (start)); \
} while (0)

#endif
