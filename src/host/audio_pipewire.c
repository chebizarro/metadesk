#include "audio_pipewire.h"
#include "audio_pipewire_state.h"
#include "host_audio.h"

#include <cjson/cJSON.h>
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct Sink {
    struct Sink *next;
    uint32_t id;
    char name[256], serial[24];
} Sink;

typedef struct {
    struct pw_thread_loop *thread;
    struct pw_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct pw_metadata *metadata;
    struct pw_stream *stream;
    struct spa_source *wake;
    struct spa_hook core_hook, registry_hook, metadata_hook, stream_hook;
    Sink *sinks;
    char default_sink[256], serial[24];
    int sync, done;
    bool started, use_default, negotiated, timed;
    uint32_t metadata_id;
    uint64_t tick, next_ns;
    unsigned previous_frames, link_count;
    uint32_t links[SPA_AUDIO_MAX_CHANNELS];
    HostAudio *audio;
    uint64_t generation;
    AudioPipeWireState state;
} Capture;

static void notify(void *data) {
    Capture *c = data;
    pw_loop_signal_event(c->loop, c->wake);
}

static void lost(void *data) {
    Capture *c = data;
    if (c->audio) host_audio_source_lost(c->audio, c->generation);
    notify(c);
}

static void stop_stream(void *data) {
    Capture *c = data;
    if (!c->stream) return;
    spa_hook_remove(&c->stream_hook);
    pw_stream_destroy(c->stream);
    c->stream = NULL;
    c->negotiated = c->timed = false;
    c->link_count = 0;
}

static void stream_state(void *data, enum pw_stream_state old, enum pw_stream_state state,
                         const char *error) {
    (void)old;
    (void)error;
    Capture *c = data;
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED)
        audio_pw_fail(&c->state);
}

static void stream_format(void *data, uint32_t id, const struct spa_pod *param) {
    Capture *c = data;
    if (id != SPA_PARAM_Format) return;
    c->negotiated = false;
    if (!param) return;
    struct spa_audio_info_raw info = {0};
    if (spa_format_audio_raw_parse(param, &info) < 0 ||
        info.format != SPA_AUDIO_FORMAT_F32 || info.rate != HOST_AUDIO_RATE ||
        info.channels != 2 || info.position[0] != SPA_AUDIO_CHANNEL_FL ||
        info.position[1] != SPA_AUDIO_CHANNEL_FR) {
        audio_pw_fail(&c->state);
        return;
    }
    c->negotiated = true;
}

#define FRAME_BYTES (2u * sizeof(float))
static uint64_t frame_ns(unsigned frames) {
    return (uint64_t)frames * 1000000000u / HOST_AUDIO_RATE;
}

static void submit(Capture *c, const struct spa_buffer *buf, const struct pw_time *time) {
    const struct spa_data *d = buf->n_datas == 1 ? &buf->datas[0] : NULL;
    const struct spa_chunk *chunk = d ? d->chunk : NULL;
    if (!chunk || !chunk->size || chunk->size % FRAME_BYTES ||
        chunk->offset > d->maxsize || chunk->size > d->maxsize - chunk->offset ||
        (chunk->stride && chunk->stride != FRAME_BYTES) ||
        (!d->data && !(chunk->flags & SPA_CHUNK_FLAG_EMPTY)) ||
        (chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) ||
        time->now <= 0 || !time->rate.num || !time->rate.denom) {
        /* Do not return an undisclosed partial recording. */
        host_audio_push(c->audio, c->generation, NULL);
        c->timed = false;
        return;
    }
    unsigned frames = chunk->size / FRAME_BYTES;
    bool gap = c->timed &&
        (time->ticks < c->tick ||
         (double)(time->ticks - c->tick) * time->rate.num * HOST_AUDIO_RATE /
             time->rate.denom != c->previous_frames);
    const struct spa_meta_header *header =
        spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*header));
    if (header && (header->flags & (SPA_META_HEADER_FLAG_DISCONT | SPA_META_HEADER_FLAG_CORRUPTED)))
        gap = true;
    if (!c->timed || gap) {
        uint64_t duration = frame_ns(frames);
        c->next_ns = (uint64_t)time->now > duration ? (uint64_t)time->now - duration : 0;
    }
    c->timed = true;
    c->tick = time->ticks;
    c->previous_frames = frames;

    static const float silence[HOST_AUDIO_SOURCE_MAX_FRAMES * 2];
    for (unsigned offset = 0; offset < frames;) {
        unsigned n = SPA_MIN(frames - offset, HOST_AUDIO_SOURCE_MAX_FRAMES);
        HostAudioPcm pcm = {
            .format = { .rate = HOST_AUDIO_RATE, .channels = 2,
                        .layout = HOST_AUDIO_FL_FR, .sample = HOST_AUDIO_F32 },
            .planes = { (chunk->flags & SPA_CHUNK_FLAG_EMPTY) ? (const void *)silence :
                        (const uint8_t *)d->data + chunk->offset + offset * FRAME_BYTES },
            .frames = n, .capture_ns = c->next_ns + frame_ns(offset), .discontinuity = gap,
        };
        if (!host_audio_push(c->audio, c->generation, &pcm)) break;
        offset += n;
        gap = false;
    }
    c->next_ns += frame_ns(frames);
}

/* Deliberately not RT_PROCESS: HostAudio copies under its own short mutex. */
static void process(void *data) {
    Capture *c = data;
    struct pw_buffer *buffer;
    while ((buffer = pw_stream_dequeue_buffer(c->stream))) {
        if (c->negotiated && c->link_count && !c->state.failed &&
            host_audio_demand(c->audio, c->generation)) {
            struct pw_time time = {0};
            if (pw_stream_get_time_n(c->stream, &time, sizeof(time)) < 0)
                host_audio_push(c->audio, c->generation, NULL);
            else
                submit(c, buffer->buffer, &time);
        }
        pw_stream_queue_buffer(c->stream, buffer);
    }
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = stream_state, .param_changed = stream_format, .process = process,
};

static bool start_stream(void *data) {
    Capture *c = data;
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_STREAM_CAPTURE_SINK, "true", PW_KEY_TARGET_OBJECT, c->serial,
        "node.dont-fallback", "true", "node.dont-move", "true",
        "node.follow-default-target", "false", "stream.restore-target", "false",
        "state.restore-target", "false", NULL);
    if (!props) return false;
    c->stream = pw_stream_new(c->core, "MetaDesk sink monitor", props);
    if (!c->stream) return false;
    pw_stream_add_listener(c->stream, &c->stream_hook, &stream_events, c);
    uint8_t pod[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
    const struct spa_pod *format = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat,
        &SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32, .rate = HOST_AUDIO_RATE,
                                .channels = 2, .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }));
    if (pw_stream_connect(c->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_DONT_RECONNECT,
        &format, 1) >= 0) return true;
    stop_stream(c);
    return false;
}

static void on_wake(void *data, uint64_t count) {
    (void)count;
    Capture *c = data;
    audio_pw_update(&c->state, c->audio && host_audio_demand(c->audio, c->generation));
}

static int metadata_property(void *data, uint32_t subject, const char *key,
                             const char *type, const char *value) {
    (void)type;
    Capture *c = data;
    if (subject != PW_ID_CORE || (key && strcmp(key, "default.audio.sink"))) return 0;
    cJSON *json = key && value ? cJSON_Parse(value) : NULL;
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "name"));
    if (c->serial[0]) {
        /* Changing the OS default is not permission to record a new sink. */
        if (!name || strcmp(name, c->default_sink)) audio_pw_fail(&c->state);
    } else {
        c->default_sink[0] = 0;
        if (name && strlen(name) < sizeof(c->default_sink)) strcpy(c->default_sink, name);
    }
    cJSON_Delete(json);
    return 0;
}

static const struct pw_metadata_events metadata_events = {
    PW_VERSION_METADATA_EVENTS, .property = metadata_property,
};

static void global(void *data, uint32_t id, uint32_t perms, const char *type,
                   uint32_t version, const struct spa_dict *props) {
    (void)perms;
    (void)version;
    Capture *c = data;
    if (!props) return;
    if (!strcmp(type, PW_TYPE_INTERFACE_Link) && c->stream) {
        const char *in = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);
        const char *out = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE);
        if (in && strtoul(in, NULL, 10) == pw_stream_get_node_id(c->stream)) {
            if (!out || strtoul(out, NULL, 10) != c->state.sink_id ||
                c->link_count == SPA_AUDIO_MAX_CHANNELS)
                audio_pw_fail(&c->state);
            else
                c->links[c->link_count++] = id;
        }
    }
    if (c->serial[0]) return;
    if (c->use_default && !strcmp(type, PW_TYPE_INTERFACE_Metadata) && !c->metadata) {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (name && !strcmp(name, "default")) {
            c->metadata = pw_registry_bind(c->registry, id, type, PW_VERSION_METADATA, 0);
            if (c->metadata) {
                c->metadata_id = id;
                pw_metadata_add_listener(c->metadata, &c->metadata_hook, &metadata_events, c);
            }
        }
    }
    if (strcmp(type, PW_TYPE_INTERFACE_Node)) return;
    const char *klass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    const char *serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
    if (!klass || strcmp(klass, "Audio/Sink") || !name || !*name || strlen(name) >= sizeof(c->default_sink) ||
        !serial || !*serial || strlen(serial) >= sizeof(c->serial)) return;
    Sink *sink = calloc(1, sizeof(*sink));
    if (!sink) { audio_pw_fail(&c->state); return; }
    sink->id = id;
    strcpy(sink->name, name);
    strcpy(sink->serial, serial);
    sink->next = c->sinks;
    c->sinks = sink;
}

static void global_remove(void *data, uint32_t id) {
    Capture *c = data;
    if (c->metadata && c->metadata_id == id) {
        if (c->serial[0]) audio_pw_fail(&c->state);
        else c->default_sink[0] = 0;
    }
    if (c->serial[0]) {
        audio_pw_removed(&c->state, id);
        for (unsigned i = 0; i < c->link_count; ++i)
            if (c->links[i] == id) audio_pw_fail(&c->state);
        return;
    }
    for (Sink **p = &c->sinks; *p; p = &(*p)->next) {
        if ((*p)->id == id) {
            Sink *removed = *p;
            *p = removed->next;
            free(removed);
            break;
        }
    }
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS, .global = global, .global_remove = global_remove,
};

static void core_done(void *data, uint32_t id, int seq) {
    Capture *c = data;
    if (id == PW_ID_CORE && seq == c->sync) {
        c->done = seq;
        pw_thread_loop_signal(c->thread, false);
    }
}

static void core_error(void *data, uint32_t id, int seq, int res, const char *message) {
    (void)seq;
    (void)res;
    (void)message;
    Capture *c = data;
    if (id == PW_ID_CORE) {
        audio_pw_fail(&c->state);
        pw_thread_loop_signal(c->thread, false);
    }
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS, .done = core_done, .error = core_error,
};

static bool roundtrip(Capture *c, const struct timespec *deadline) {
    c->sync = pw_core_sync(c->core, PW_ID_CORE, c->sync);
    if (c->sync < 0) return false;
    while (c->done != c->sync && !c->state.failed)
        if (pw_thread_loop_timed_wait_full(c->thread, deadline) < 0) return false;
    return !c->state.failed;
}

static void free_sinks(Capture *c) {
    while (c->sinks) {
        Sink *sink = c->sinks;
        c->sinks = sink->next;
        free(sink);
    }
}

static void destroy(void *data) {
    Capture *c = data;
    if (c->started) pw_thread_loop_stop(c->thread);
    stop_stream(c);
    if (c->metadata) pw_proxy_destroy((struct pw_proxy *)c->metadata);
    if (c->registry) pw_proxy_destroy((struct pw_proxy *)c->registry);
    if (c->core) pw_core_disconnect(c->core);
    if (c->context) pw_context_destroy(c->context);
    if (c->wake) pw_loop_destroy_source(c->loop, c->wake);
    if (c->thread) pw_thread_loop_destroy(c->thread);
    free_sinks(c);
    free(c);
}

bool host_audio_pipewire_start(HostServices *services) {
    if (!services->audio.instance) return false;
    Capture *c = calloc(1, sizeof(*c));
    if (!c) return false;
    c->state = (AudioPipeWireState){ .start = start_stream, .stop = stop_stream, .lost = lost, .data = c };
    const char *name = services->policy->audio_source;
    c->use_default = !strcmp(name, "default");
    pw_init(NULL, NULL);
    c->thread = pw_thread_loop_new("md-sink-monitor", NULL);
    if (!c->thread) goto fail;
    c->loop = pw_thread_loop_get_loop(c->thread);
    c->wake = pw_loop_add_event(c->loop, on_wake, c);
    c->context = pw_context_new(c->loop, NULL, 0);
    if (!c->wake || !c->context) goto fail;
    c->core = pw_context_connect(c->context, NULL, 0);
    if (!c->core) goto fail;
    pw_core_add_listener(c->core, &c->core_hook, &core_events, c);
    c->registry = pw_core_get_registry(c->core, PW_VERSION_REGISTRY, 0);
    if (!c->registry) goto fail;
    pw_registry_add_listener(c->registry, &c->registry_hook, &registry_events, c);
    pw_thread_loop_lock(c->thread);
    c->started = pw_thread_loop_start(c->thread) == 0;
    struct timespec deadline;
    pw_thread_loop_get_time(c->thread, &deadline, 3000000000ll);
    if (c->started && roundtrip(c, &deadline) && (!c->use_default || roundtrip(c, &deadline))) {
        if (c->use_default) name = c->default_sink;
        Sink *selected = NULL;
        for (Sink *p = c->sinks; p; p = p->next) {
            if (strcmp(name, p->name)) continue;
            if (selected) { selected = NULL; break; }
            selected = p;
        }
        if (selected) {
            c->state.sink_id = selected->id;
            strcpy(c->serial, selected->serial);
            c->audio = host_audio_arm_independent(services, &c->generation, notify, destroy, c);
        }
        free_sinks(c);
    }
    bool armed = c->audio != NULL;
    pw_thread_loop_unlock(c->thread);
    if (armed) return true;
fail:
    destroy(c);
    if (services->policy->enabled & MD_FEATURE_AUDIO_RECORD)
        host_services_status_set(services, MD_FEATURE_AUDIO_RECORD, HOST_FEATURE_FAILED);
    if (services->policy->enabled & MD_FEATURE_AUDIO_LIVE)
        host_services_status_set(services, MD_FEATURE_AUDIO_LIVE, HOST_FEATURE_FAILED);
    fprintf(stderr, "host: PipeWire audio sink '%s' unavailable\n", services->policy->audio_source);
    return false;
}
