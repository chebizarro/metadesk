#include "host_services.h"
#ifdef MD_HAVE_HOST_AUDIO
#include "host_audio.h"
#endif

#include <openssl/rand.h>
#include <string.h>

bool host_services_init(HostServices *s, const MdCapabilityPolicy *policy) {
    uint64_t generation = 1;
    if (policy->enabled && RAND_bytes((unsigned char *)&generation, sizeof(generation)) != 1)
        return false;
    *s = (HostServices){ .policy = policy };
    atomic_init(&s->generation, generation ? generation : 1);
    atomic_init(&s->fenced, false);
#ifdef MD_HAVE_HOST_AUDIO
    /* Optional, initially not ready; failure must not disable accessibility. */
    host_audio_init_slot(s);
#endif
    return true;
}

bool host_services_same_owner(const HostServices *s, const HostOperationOwner *a,
                              const HostOperationOwner *b) {
    uint64_t generation = atomic_load(&s->generation);
    if (atomic_load(&s->fenced) || a->generation != generation ||
        b->generation != generation || a->kind != b->kind) return false;
    switch (a->kind) {
    case HOST_OWNER_VIEWER:
        return a->id.viewer.session[0] && a->id.viewer.peer[0] &&
            !strcmp(a->id.viewer.session, b->id.viewer.session) &&
            !strcmp(a->id.viewer.peer, b->id.viewer.peer);
    case HOST_OWNER_HTTP:
        return a->id.http_peer[0] && !strcmp(a->id.http_peer, b->id.http_peer);
    case HOST_OWNER_STDIO:
        return a->id.stdio_connection && a->id.stdio_connection == b->id.stdio_connection;
    }
    return false;
}

bool host_services_pin_source(const HostServices *s, bool capture_allowed) {
    return capture_allowed && (s->policy->enabled &
        (MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD));
}

#define SERVICE_PHASE(s, phase) do { \
    HostServiceSlot *slots[] = { &(s)->screenshot, &(s)->audio, &(s)->files, &(s)->pty }; \
    for (size_t i = 0; i < sizeof(slots) / sizeof(*slots); ++i) \
        if (slots[i]->instance && slots[i]->phase) slots[i]->phase(slots[i]->instance); \
} while (0)

void host_services_fence(HostServices *s) {
    atomic_store(&s->fenced, true);
}

void host_services_invalidate(HostServices *s) {
    atomic_fetch_add(&s->generation, 1);
    host_capture_owner_fence(s->capture);
    SERVICE_PHASE(s, invalidate);
}

void host_services_wake(HostServices *s) {
    SERVICE_PHASE(s, wake);
}

void host_services_stop(HostServices *s) {
    SERVICE_PHASE(s, stop);
}

void host_services_destroy(HostServices *s) {
    SERVICE_PHASE(s, destroy);
    host_capture_owner_destroy(s->capture);
    s->capture = NULL;
}
