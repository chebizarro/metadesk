#include "audio_pipewire_state.h"
#undef NDEBUG
#include <assert.h>

typedef struct { unsigned starts, stops, losses; bool fail; } Fake;
static bool start(void *p) { Fake *f = p; ++f->starts; return !f->fail; }
static void stop(void *p) { ++((Fake *)p)->stops; }
static void lost(void *p) { ++((Fake *)p)->losses; }

int main(void) {
    Fake f = {0};
    AudioPipeWireState s = { .sink_id = 37, .start = start, .stop = stop,
                            .lost = lost, .data = &f };
    audio_pw_update(&s, false);
    assert(!s.running && !f.starts);
    audio_pw_update(&s, true);
    audio_pw_update(&s, true);
    audio_pw_removed(&s, 38);
    assert(s.running && f.starts == 1 && !f.losses);
    audio_pw_update(&s, false);
    assert(!s.running && f.stops == 1);
    audio_pw_update(&s, true);
    audio_pw_removed(&s, 37);
    audio_pw_update(&s, true);
    assert(!s.running && f.starts == 2 && f.stops == 2 && f.losses == 1);
    audio_pw_removed(&s, 37);
    audio_pw_update(&s, true);
    assert(f.starts == 2 && f.losses == 1);

    s.failed = false;
    audio_pw_removed(&s, 37);
    audio_pw_update(&s, true);
    assert(f.starts == 2 && f.losses == 2);

    s.failed = false;
    f.fail = true;
    audio_pw_update(&s, true);
    audio_pw_update(&s, true);
    assert(!s.running && f.starts == 3 && f.stops == 2 && f.losses == 3);
    return 0;
}
