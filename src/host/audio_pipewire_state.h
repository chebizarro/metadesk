#ifndef AUDIO_PIPEWIRE_STATE_H
#define AUDIO_PIPEWIRE_STATE_H

#include <stdbool.h>
#include <stdint.h>

/* Serialized by the backend event loop. A failure is terminal even when idle. */
typedef struct {
    uint32_t sink_id;
    bool running, failed;
    bool (*start)(void *);
    void (*stop)(void *);
    void (*lost)(void *);
    void *data;
} AudioPipeWireState;

static inline void audio_pw_fail(AudioPipeWireState *s) {
    if (!s->failed) {
        s->failed = true;
        s->lost(s->data);
    }
}

static inline void audio_pw_removed(AudioPipeWireState *s, uint32_t id) {
    if (s->sink_id == id) audio_pw_fail(s);
}

static inline void audio_pw_update(AudioPipeWireState *s, bool demand) {
    if (s->failed || !demand) {
        if (s->running) {
            s->running = false;
            s->stop(s->data);
        }
    } else if (!s->running) {
        s->running = s->start(s->data);
        if (!s->running) audio_pw_fail(s);
    }
}

#endif
