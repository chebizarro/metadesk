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
    X(audio_playout_estimate) X(audio_missing_block) \
    X(video_payload_acquire) X(video_payload_alloc)

#define MD_PERF_ENUM(name) MD_PERF_##name,
typedef enum { MD_PERF_STAGES(MD_PERF_ENUM) MD_PERF_COUNT } MdPerfStage;
#undef MD_PERF_ENUM

/* First observed setup milestones on the local monotonic clock. */
#define MD_PERF_MILESTONES(X) \
    X(process_start) X(signer_pubkey) X(relay_connect) X(req_registered) X(eose) \
    X(sdl_start) X(sdl_ready) X(request_prepare) X(request_publish) X(request_ok) \
    X(host_receive) X(host_decrypt) X(host_policy) X(pending_start) X(pending_ok) \
    X(capture_start) X(capture_ready) X(encoder_start) X(encoder_ready) \
    X(accept_prepare) X(accept_publish) X(accept_ok) X(viewer_accept_receive) \
    X(tcp_start) X(tcp_connected) X(tls_ready) X(host_tcp_tls_ready) X(session_bind) \
    X(first_idr) X(first_packet) X(first_decode) X(first_present)
#define MD_PERF_MARK_ENUM(name) MD_PERF_MARK_##name,
typedef enum { MD_PERF_MILESTONES(MD_PERF_MARK_ENUM) MD_PERF_MARK_COUNT } MdPerfMark;
#undef MD_PERF_MARK_ENUM
void md_perf_mark(MdPerfMark mark);
#define MD_PERF_MARK(name) do { if (md_perf_enabled) md_perf_mark(MD_PERF_MARK_##name); } while (0)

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
