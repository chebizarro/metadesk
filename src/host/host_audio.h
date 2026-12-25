/* Host-local system audio from the locally selected endpoint (not a microphone). */
#ifndef HOST_AUDIO_H
#define HOST_AUDIO_H

#include "host_services.h"

#define HOST_AUDIO_RATE 48000u
#define HOST_AUDIO_BLOCK 960u
#define HOST_AUDIO_PACKET_LIMIT 1275u
#define HOST_AUDIO_SOURCE_MAX_FRAMES 4096u

typedef struct HostAudio HostAudio;

typedef enum { HOST_AUDIO_F32, HOST_AUDIO_S16 } HostAudioSample;
/* Only qualified mappings: mono (duplicated) or stereo in FL, FR order. */
typedef enum { HOST_AUDIO_MONO, HOST_AUDIO_FL_FR } HostAudioLayout;
typedef struct {
    uint32_t rate; /* 8000..192000 Hz */
    unsigned channels;
    HostAudioLayout layout;
    HostAudioSample sample; /* native endian */
    bool planar;
} HostAudioFormat;

typedef struct {
    HostAudioFormat format;
    const void *planes[2]; /* tightly packed; plane 0 holds all interleaved samples */
    unsigned frames;
    uint64_t capture_ns; /* first sample, on md_capture_clock_ns() */
    bool discontinuity;
} HostAudioPcm;

typedef struct {
    uint64_t generation, subscription, capture_ns;
    bool discontinuity;
    size_t size;
    uint8_t data[HOST_AUDIO_PACKET_LIMIT];
} HostAudioPacket;

/* Worker callback: copy or enqueue only, never do I/O. Callback context must
 * outlive worker shutdown (or a caller-supplied quiescence barrier). The writer
 * must fence queued packets on cancellation/revoke and check live_current at
 * its publication commit point, including transport authorization. */
typedef void (*HostAudioLiveSink)(void *, const HostAudioPacket *);

typedef enum { HOST_AUDIO_WAV, HOST_AUDIO_OGG_OPUS } HostAudioClipFormat;
typedef struct {
    HostAudioClipFormat format;
    unsigned duration_ms;
    uint64_t start_ns; /* capture time of the first 48 kHz sample */
    uint8_t *bytes; /* caller frees after a successful take */
    size_t size;
} HostAudioClip;

typedef enum {
    HOST_AUDIO_OK, HOST_AUDIO_PENDING, HOST_AUDIO_BUSY, HOST_AUDIO_DENIED,
    HOST_AUDIO_UNAVAILABLE, HOST_AUDIO_INVALID, HOST_AUDIO_INTERRUPTED,
    HOST_AUDIO_ERROR,
} HostAudioResult;

/* Local startup only, after the capture owner and named endpoint have been
 * approved/armed without starting sample acquisition. Installs the one HostServices
 * slot. Stop native callbacks before destroying the slot; the platform owner
 * must stop acquisition on zero demand or generation invalidation. Neither
 * remote admission nor this core opens/reopens an OS source. */
HostAudio *host_audio_arm(HostServices *, const char *selected_endpoint, uint64_t *generation);
uint32_t host_audio_demand(HostAudio *, uint64_t generation);
/* Copies before returning; never waits for codec, sink, or OS I/O. Deliver
 * backend silence as zero PCM. Split larger buffers with adjusted timestamps.
 * False means not queued (no demand, stale generation, or rejected input);
 * do not retry. Overrun drops the oldest block and aborts affected recordings. */
bool host_audio_push(HostAudio *, uint64_t generation, const HostAudioPcm *);
/* Terminal source loss/revoke. This generation cannot be re-armed remotely. */
void host_audio_source_lost(HostAudio *, uint64_t generation);

/* Pass only trusted owner and effective grants. Adapters own deadlines and
 * must cancel on loss of grant, owner eviction or disconnect; take rechecks
 * grants. IDs are local, scoped to the authenticated owner and host generation. */
HostAudioResult host_audio_live_begin(HostAudio *, const HostOperationOwner *, uint32_t grants,
                                      unsigned bitrate, HostAudioLiveSink, void *, uint64_t *id);
bool host_audio_live_current(HostAudio *, uint64_t generation, uint64_t id);
HostAudioResult host_audio_record_begin(HostAudio *, const HostOperationOwner *, uint32_t grants,
                                        HostAudioClipFormat, unsigned duration_ms, uint64_t *id);
HostAudioResult host_audio_record_take(HostAudio *, const HostOperationOwner *, uint32_t grants,
                                       uint64_t id, HostAudioClip *);
void host_audio_cancel(HostAudio *, const HostOperationOwner *, uint64_t id);

#endif
