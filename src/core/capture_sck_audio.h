#ifndef MD_CAPTURE_SCK_AUDIO_H
#define MD_CAPTURE_SCK_AUDIO_H

#include <stdbool.h>
#include <stdint.h>

/* Borrowed for the capture lifetime. watch(NULL, NULL) synchronously
 * unregisters the wakeup; wakeups may enqueue work but must not do I/O. */
typedef struct MdSckAudioSource {
    void *data;
    void (*watch)(void *, void (*wake)(void *), void *);
    bool (*demand)(void *);
    void (*pcm)(void *, unsigned rate, unsigned channels, bool planar,
                const float *const planes[2], unsigned frames, uint64_t ns);
    void (*lost)(void *);
} MdSckAudioSource;

bool md_sck_audio_available(void);

#ifdef __OBJC__
#import <CoreMedia/CoreMedia.h>
/* Borrow PCM only during the sink call; false means malformed/unsupported. */
bool md_sck_audio_deliver(CMSampleBufferRef, const MdSckAudioSource *, uint64_t ns);
#endif
#endif
