#include "audio_wasapi.h"
#include "host_audio.h"

#include <stdlib.h>

typedef struct {
    HostServices *services;
    HostAudio *audio;
    AudioWasapi *source;
    uint64_t generation;
} Capture;

static void notify(void *data) {
    Capture *c = data;
    audio_wasapi_wake(c->source);
}

static void destroy(void *data) {
    Capture *c = data;
    audio_wasapi_stop(c->source);
    free(c);
}

static bool arm(void *data, AudioWasapi *source) {
    Capture *c = data;
    /* Publish the wake target before installing the HostAudio hooks. Only
     * this worker accesses audio/generation after the handoff. */
    c->source = source;
    c->audio = host_audio_arm_independent(c->services, &c->generation, notify, destroy, c);
    return c->audio != NULL;
}

static bool demand(void *data) {
    Capture *c = data;
    return host_audio_demand(c->audio, c->generation) != 0;
}

static bool push(void *data, const HostAudioPcm *pcm) {
    Capture *c = data;
    return host_audio_push(c->audio, c->generation, pcm);
}

static void lost(void *data) {
    Capture *c = data;
    host_audio_source_lost(c->audio, c->generation);
}

bool host_audio_wasapi_start(HostServices *services) {
    if (!services->audio.instance) return false;
    Capture *c = calloc(1, sizeof(*c));
    if (c) {
        c->services = services;
        AudioWasapiSink sink = {c, arm, demand, push, lost};
        if (audio_wasapi_start(services->policy->audio_source, sink)) return true;
        free(c);
    }
    if (services->policy->enabled & MD_FEATURE_AUDIO_RECORD)
        host_services_status_set(services, MD_FEATURE_AUDIO_RECORD, HOST_FEATURE_FAILED);
    if (services->policy->enabled & MD_FEATURE_AUDIO_LIVE)
        host_services_status_set(services, MD_FEATURE_AUDIO_LIVE, HOST_FEATURE_FAILED);
    return false;
}
