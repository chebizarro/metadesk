#include "host_services.h"
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#include "host_files.h"

static void files_invalidate(void *p) { host_files_fence(p); }
static void files_stop(void *p) { host_files_stop(p); }
static void files_destroy(void *p) { host_files_destroy(p); }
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
    return true;
}

void host_services_start_files(HostServices *s, const HostInstanceLock *lock) {
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
    if (s->files.instance || atomic_load(&s->fenced)) return;
    s->files = (HostServiceSlot){
        .instance = host_files_create(s->policy, atomic_load(&s->generation), lock),
        .invalidate = files_invalidate, .stop = files_stop, .destroy = files_destroy,
    };
#else
    (void)s;
    (void)lock;
#endif
}

HostFiles *host_services_files(const HostServices *s) {
    return s->files.instance;
}

bool host_services_same_owner(const HostServices *s, const HostOperationOwner *a,
                              const HostOperationOwner *b) {
    uint64_t generation = atomic_load(&s->generation);
    return !atomic_load(&s->fenced) && a->generation == generation &&
        host_operation_owner_matches(a, b);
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
    if (s->files.instance && s->files.invalidate) s->files.invalidate(s->files.instance);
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
    s->files = (HostServiceSlot){0};
    host_capture_owner_destroy(s->capture);
    s->capture = NULL;
}
