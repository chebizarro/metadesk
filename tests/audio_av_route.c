/* Real-route live audio and A/V playout measurement (md-72z1.24, plan §5
 * phase 4). Included by test_host_binding.c, which compiles the real host.
 *
 * Path: injected PCM with frequency-coded click markers → HostAudio (real
 * normalization and libopus encoder) → host writer lane (real feature frames,
 * credits and video_clock stamps) → md_stream over loopback TCP through a
 * shaping relay (delay, jitter, bottleneck rate and buffer, outages) →
 * md_stream_recv → md_audio_playback (real jitter buffer, Opus decoder, PLC)
 * → SDL queue → SDL "disk" audio driver, whose output file is the audible
 * signal. Video frames carry capture stamps paired by the host writer, and
 * presentation follows the client's on_decoded/present_held_video with the
 * product's md_audio_video_schedule. Video codec time is not modelled.
 *
 * Capture→playout latency is when each marker reaches the SDL output (from
 * the output file's growth) minus its capture time, including the 20 ms
 * packetization of a real capture device. A/V skew is the capture time
 * audible when a frame is presented minus that frame's capture time. SDL
 * consumes in real time, so real time is essential here: the source and the
 * relay run on the monotonic clock with absolute deadlines, and every wait
 * is on a socket or condition variable, never a sleep. Resolution is about
 * one SDL period (±11 ms). The disk driver paces itself with sleeps and runs
 * several percent off real time on a loaded machine; like a real device's
 * clock drift, playout must absorb that, and the measured rate is printed. */
#include "../src/client/audio_playback.h"

#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

#define ROUTE_MS UINT64_C(1000000)
#define ROUTE_BLOCK_NS (20 * ROUTE_MS)
#define ROUTE_MARKER_EVERY 5u /* one marker block per 100 ms */
#define ROUTE_BURST 720u      /* 15 ms tone burst at the start of a marker block */
#define ROUTE_WINDOW 672u     /* frequency window inside the burst */
#define ROUTE_FRAME_NS UINT64_C(33333333)
#define ROUTE_MAX 4096u
#define ROUTE_WARMUP_NS (500 * ROUTE_MS)

static const double route_tones[8] = {600, 900, 1350, 2025, 3038, 4556, 6834, 10252};

typedef struct {
    const char *name;
    uint64_t delay_ns, jitter_ns; /* one-way base delay and uniform extra delay */
    uint64_t delay_step_ns;       /* add 25 ms each way after this time */
    uint64_t bytes_per_s;         /* host→viewer bottleneck rate; 0 is unlimited */
    size_t buffer;                /* bottleneck buffer before TCP backpressure */
    unsigned idr_bytes;           /* zero uses the ordinary 30 KiB keyframe */
    uint64_t outage_every_ns, outage_ns;
    uint64_t duration_ns;
    double download_min_mib_s;
    bool download_progress_only;
    bool direct_tcp;              /* external shaper owns the actual TCP path */
    bool video_overload;
    bool internet_jitter;         /* 50–500 ms base RTT, varying reverse delay */
    bool large_recovery;
    enum { ROUTE_CLEAN, ROUTE_STALLS, ROUTE_CONGESTED } kind;
} RouteShape;

typedef struct RouteChunk {
    struct RouteChunk *next;
    uint64_t due;
    size_t len, off;
    uint8_t data[];
} RouteChunk;

typedef struct {
    RouteChunk *head, *tail;
    size_t queued;
    uint64_t link_free, last_due;
} RouteLane;

/* Lane 0 carries host→viewer bytes, lane 1 viewer→host. TCP keeps order, so
 * jitter delays bytes but never reorders them. */
typedef struct {
    int fd[2]; /* 0: viewer side, 1: host side */
    RouteLane lane[2];
    const RouteShape *shape;
    uint64_t start, rng;
    uint64_t wake_late_ns; /* relay-owned; read after join */
    bool trace_tls;
    uint8_t tls_header[5];
    unsigned tls_header_used, tls_remaining, tls_records, tls_small, tls_max;
    uint64_t tls_bytes;
    int wake[2];
    pthread_t thread;
} RouteRelay;

static uint64_t route_due(RouteRelay *r, unsigned lane, size_t n, uint64_t now) {
    const RouteShape *s = r->shape;
    RouteLane *l = &r->lane[lane];
    r->rng ^= r->rng << 13; r->rng ^= r->rng >> 7; r->rng ^= r->rng << 17;
    uint64_t start = now > l->link_free ? now : l->link_free;
    l->link_free = start + (lane == 0 && s->bytes_per_s ? n * UINT64_C(1000000000) / s->bytes_per_s : 0);
    uint64_t due = l->link_free + s->delay_ns + (s->jitter_ns ? r->rng % (s->jitter_ns + 1) : 0);
    if (s->delay_step_ns && now - r->start >= s->delay_step_ns) due += 25 * ROUTE_MS;
    /* Keep the media direction steady and vary the return path delay in
     * repeatable 600 ms epochs. The FIFO models TCP head-of-line blocking. */
    if (s->internet_jitter && lane == 1) {
        static const unsigned extra_ms[] = {0, 220, 450, 90, 310, 30, 165};
        due += extra_ms[((now - r->start) / (600 * ROUTE_MS)) %
                         (sizeof(extra_ms) / sizeof(extra_ms[0]))] * ROUTE_MS;
    }
    if (s->outage_every_ns) {
        uint64_t phase = (due - r->start) % s->outage_every_ns;
        if (phase < s->outage_ns) due += s->outage_ns - phase;
    }
    if (due < l->last_due) due = l->last_due;
    return l->last_due = due;
}

/* The proxy sees ciphertext only. Reassemble the five-byte record headers
 * across TCP reads to observe record sizes without decrypting anything. */
static void route_tls_count(RouteRelay *r, const uint8_t *buf, size_t n) {
    while (n) {
        if (r->tls_remaining) {
            size_t take = n < r->tls_remaining ? n : r->tls_remaining;
            r->tls_remaining -= (unsigned)take;
            n -= take;
            buf += take;
            continue;
        }
        r->tls_header[r->tls_header_used++] = *buf++;
        --n;
        if (r->tls_header_used != sizeof(r->tls_header)) continue;
        unsigned len = (unsigned)r->tls_header[3] * 256u + r->tls_header[4];
        r->tls_remaining = len;
        r->tls_header_used = 0;
        ++r->tls_records;
        r->tls_bytes += len;
        if (len <= 256) ++r->tls_small;
        if (len > r->tls_max) r->tls_max = len;
    }
}

static void *route_relay_main(void *arg) {
    RouteRelay *r = arg;
    uint8_t buf[16384];
    for (;;) {
        uint64_t now = md_monotonic_ns();
        int timeout = -1;
        struct pollfd p[3] = {{.fd = r->wake[0], .events = POLLIN}, {.fd = r->fd[0]}, {.fd = r->fd[1]}};
        for (unsigned lane = 0; lane < 2; ++lane) {
            RouteLane *l = &r->lane[lane];
            size_t limit = lane == 0 ? r->shape->buffer : 65536;
            if (l->queued < limit) p[lane == 0 ? 2 : 1].events |= POLLIN;
            if (!l->head) continue;
            if (l->head->due <= now) p[lane == 0 ? 1 : 2].events |= POLLOUT;
            else {
                int ms = (int)((l->head->due - now + ROUTE_MS - 1) / ROUTE_MS);
                if (timeout < 0 || ms < timeout) timeout = ms;
            }
        }
        uint64_t deadline = timeout >= 0 ? now + (uint64_t)timeout * ROUTE_MS : 0;
        int ready = poll(p, 3, timeout);
        if (ready < 0 && errno != EINTR) break;
        if (p[0].revents) break;
        now = md_monotonic_ns();
        if (deadline && now > deadline && now - deadline > r->wake_late_ns)
            r->wake_late_ns = now - deadline;
        for (unsigned lane = 0; lane < 2; ++lane) {
            RouteLane *l = &r->lane[lane];
            struct pollfd *src = &p[lane == 0 ? 2 : 1];
            if (src->revents & (POLLIN | POLLHUP | POLLERR)) {
                size_t limit = lane == 0 ? r->shape->buffer : 65536, room = limit - l->queued;
                ssize_t n = read(src->fd, buf, room < sizeof(buf) ? room : sizeof(buf));
                if (n <= 0 && !(n < 0 && (errno == EAGAIN || errno == EINTR))) goto done;
                if (n > 0) {
                    if (r->trace_tls && lane == 0) route_tls_count(r, buf, (size_t)n);
                    RouteChunk *c = malloc(sizeof(*c) + (size_t)n);
                    if (!c) goto done;
                    *c = (RouteChunk){.due = route_due(r, lane, (size_t)n, now), .len = (size_t)n};
                    memcpy(c->data, buf, (size_t)n);
                    if (l->tail) l->tail->next = c; else l->head = c;
                    l->tail = c;
                    l->queued += (size_t)n;
                }
            }
            int dst = r->fd[lane == 0 ? 0 : 1];
            while (l->head && l->head->due <= now) {
                RouteChunk *c = l->head;
                ssize_t w = write(dst, c->data + c->off, c->len - c->off);
                if (w < 0) { if (errno == EAGAIN || errno == EINTR) break; goto done; }
                c->off += (size_t)w;
                l->queued -= (size_t)w;
                if (c->off < c->len) break;
                l->head = c->next;
                if (!l->head) l->tail = NULL;
                free(c);
            }
        }
    }
done:
    for (unsigned lane = 0; lane < 2; ++lane)
        while (r->lane[lane].head) {
            RouteChunk *c = r->lane[lane].head;
            r->lane[lane].head = c->next;
            free(c);
        }
    return NULL;
}

typedef struct { MdStreamServer *server; MdStream *stream; } RouteAccept;

static void *route_accept_tls(void *data) {
    RouteAccept *a = data;
    a->stream = md_stream_server_accept(a->server, 3000);
    return NULL;
}

/* host → relay → viewer, all over loopback TCP. */
static bool route_pair(RouteRelay *r, Pair *p) {
    bool tls = r->shape->idr_bytes != 0;
    MdStreamTlsConfig cfg = {.enabled = tls};
    MdStreamServer *srv = tls ? md_stream_server_create_tls("::1", 0, &cfg) :
        md_stream_server_create("::1", 0);
    if (r->shape->direct_tcp) {
        char pin[65];
        RouteAccept a = {.server = srv};
        pthread_t acceptor;
        if (!srv || md_stream_server_tls_fingerprint(srv, pin) ||
            pthread_create(&acceptor, NULL, route_accept_tls, &a)) return false;
        cfg.cert_sha256 = pin;
        p->peer = md_stream_connect_tls("::1", md_stream_server_port(srv), 3000, &cfg);
        pthread_join(acceptor, NULL);
        p->host = a.stream;
        md_stream_server_destroy(srv);
        return p->peer && p->host;
    }
    int listener = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 addr = {.sin6_family = AF_INET6, .sin6_addr = in6addr_loopback};
    socklen_t len = sizeof(addr);
    if (!srv || listener < 0 || bind(listener, (struct sockaddr *)&addr, sizeof(addr)) ||
        listen(listener, 1) || getsockname(listener, (struct sockaddr *)&addr, &len)) return false;
    p->peer = md_stream_connect("::1", ntohs(addr.sin6_port), 1000);
    r->fd[0] = accept(listener, NULL, NULL);
    close(listener);
    struct sockaddr_in6 host = {.sin6_family = AF_INET6, .sin6_addr = in6addr_loopback,
                                .sin6_port = htons(md_stream_server_port(srv))};
    r->fd[1] = socket(AF_INET6, SOCK_STREAM, 0);
    if (!p->peer || r->fd[0] < 0 || r->fd[1] < 0 ||
        connect(r->fd[1], (struct sockaddr *)&host, sizeof(host))) return false;
    if (!tls) p->host = md_stream_server_accept(srv, 1000);
    /* The relay's buffer is the bottleneck queue, not the kernel's. */
    int small = 16384, nodelay = 1;
    for (unsigned i = 0; i < 2; ++i) {
        /* The relay already schedules writes. Do not add Nagle/ACK delay
         * beyond the configured route shape. */
        MD_CHECK(!setsockopt(r->fd[i], IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)));
        setsockopt(r->fd[i], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
        fcntl(r->fd[i], F_SETFL, fcntl(r->fd[i], F_GETFL) | O_NONBLOCK);
    }
    r->start = md_monotonic_ns();
    r->rng = UINT64_C(0x9e3779b97f4a7c15);
    if (pipe(r->wake) || pthread_create(&r->thread, NULL, route_relay_main, r)) return false;
    if (tls) {
        char pin[65];
        RouteAccept a = {.server = srv};
        pthread_t acceptor;
        if (md_stream_server_tls_fingerprint(srv, pin) ||
            pthread_create(&acceptor, NULL, route_accept_tls, &a)) return false;
        cfg.cert_sha256 = pin;
        int rc = md_stream_start_tls(p->peer, 3000, &cfg);
        pthread_join(acceptor, NULL);
        p->host = a.stream;
        if (rc) return false;
    }
    md_stream_server_destroy(srv);
    return p->host != NULL;
}

static void route_relay_stop(RouteRelay *r) {
    (void)!write(r->wake[1], "x", 1);
    pthread_join(r->thread, NULL);
    close(r->wake[0]); close(r->wake[1]);
    close(r->fd[0]); close(r->fd[1]);
}

typedef struct { uint64_t t, frames; } RouteSample;
typedef struct { uint64_t output_frames, capture; } RouteShown;

typedef struct {
    const RouteShape *shape;
    HostCtx *ctx;
    HostAudio *audio;
    uint64_t gen, start, end;
    uint64_t source_wake_late_ns; /* source-owned; read after join */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool stop;
    pthread_t source, reader;
    MdStream *host_stream;
    MdEncoder *encoder;
    MdBitrateCtrl *rate;
    atomic_uint fresh_rtt;
    uint32_t peak_queue_ms; /* reader-owned; read after join */
    uint32_t target, rate_samples, rtt_min, rtt_max;
    double target_sum, target_sq_sum;
    MdFeatureFlow download_send; /* protected by the host's client_mu */
    const char *output;
    uint64_t marker_ns[ROUTE_MAX];
    unsigned markers, frames_sent, blocks, idrs, video_received;
    float block[8][2 * HOST_AUDIO_BLOCK], silence[2 * HOST_AUDIO_BLOCK];
    /* Viewer side, owned by the test thread. */
    RouteSample samples[ROUTE_MAX * 2];
    RouteShown shown[ROUTE_MAX];
    uint64_t estimates[ROUTE_MAX * 4];
    unsigned nsamples, nshown, nestimates, dropped, unpaired, resets, packets, starved;
    uint64_t last_position, last_stamp;
    unsigned held_count;
    struct { uint64_t stamp, since; } held[6];
    uint64_t ready_stamp;
    bool trace_video;
} Route;

static void route_build_markers(Route *r) {
    for (unsigned k = 0; k < 8; ++k)
        for (unsigned i = 0; i < HOST_AUDIO_BLOCK; ++i) {
            double env = 0;
            if (i < 48) env = 0.5 - 0.5 * cos(M_PI * i / 48.0);
            else if (i < ROUTE_BURST - 48) env = 1;
            else if (i < ROUTE_BURST) env = 0.5 - 0.5 * cos(M_PI * (ROUTE_BURST - i) / 48.0);
            float v = (float)(0.5 * env * sin(2 * M_PI * route_tones[k] * i / 48000.0));
            r->block[k][2 * i] = r->block[k][2 * i + 1] = v;
        }
}

static void route_encoded(const MdEncodedPacket *pkt, void *arg) {
    Route *r = arg;
    r->idrs += pkt->is_key;
    pthread_mutex_lock(&r->ctx->client_mu);
    host_enqueue(r->ctx, MD_PKT_VIDEO_FRAME, MD_CAP_VIDEO, pkt->data, pkt->size,
                 pkt->tag, pkt->capture_ns, pkt->is_key);
    pthread_mutex_unlock(&r->ctx->client_mu);
}

enum { ROUTE_WIDTH = 640, ROUTE_HEIGHT = 360 };

static void route_encode_frame(Route *r, uint64_t stamp, bool request) {
    static uint8_t bgra[ROUTE_WIDTH * ROUTE_HEIGHT * 4];
    uint32_t scene = r->frames_sent / 60 + 1, noise = r->frames_sent + 1;
    for (unsigned y = 0; y < ROUTE_HEIGHT; ++y)
        for (unsigned x = 0; x < ROUTE_WIDTH; ++x) {
            uint32_t v = (x / 32 + y / 32 + scene) * 7u;
            if (x < 112 && y < 80) {
                noise = noise * 1664525u + 1013904223u;
                v = noise >> 16;
            }
            size_t i = (y * ROUTE_WIDTH + x) * 4u;
            bgra[i] = v;
            bgra[i + 1] = v >> 1;
            bgra[i + 2] = v >> 2;
            bgra[i + 3] = 255;
        }
    if (request) md_encoder_force_keyframe(r->encoder);
    MD_CHECK(!md_encoder_submit_stamped(r->encoder, bgra, ROUTE_WIDTH * 4, MD_PIX_FMT_BGRA,
        -1, host_frame_tag(r->ctx->control_epoch, 0), stamp, route_encoded, r));
}

static void route_download_pump(Route *r);

/* The capture device: a 20 ms block is delivered once filled, stamped with
 * its first sample; video is stamped at capture and enqueued at once. */
static void *route_source(void *arg) {
    Route *r = arg;
    static uint8_t video[160 * 1024];
    uint64_t next_audio = r->start + ROUTE_BLOCK_NS, next_video = r->start;
    unsigned block = 0;
    pthread_mutex_lock(&r->mu);
    while (!r->stop) {
        uint64_t next = next_audio < next_video ? next_audio : next_video, now = md_monotonic_ns();
        if (now < next) {
            if (md_cond_timedwait_until(&r->cv, &r->mu, next) == ETIMEDOUT) {
                uint64_t woke = md_monotonic_ns();
                if (woke > next && woke - next > r->source_wake_late_ns)
                    r->source_wake_late_ns = woke - next;
            }
            continue;
        }
        pthread_mutex_unlock(&r->mu);
        if (r->shape->download_min_mib_s) route_download_pump(r);
        if (now >= next_audio) {
            bool marker = block % ROUTE_MARKER_EVERY == 0 && r->markers < ROUTE_MAX;
            HostAudioPcm pcm = {.format = {.rate = HOST_AUDIO_RATE, .channels = 2,
                .layout = HOST_AUDIO_FL_FR, .sample = HOST_AUDIO_F32},
                .planes = {marker ? r->block[r->markers % 8] : r->silence},
                .frames = HOST_AUDIO_BLOCK, .capture_ns = next_audio - ROUTE_BLOCK_NS};
            if (marker) r->marker_ns[r->markers++] = pcm.capture_ns;
            host_audio_push(r->audio, r->gen, &pcm);
            ++r->blocks;
            next_audio += ROUTE_BLOCK_NS;
            ++block;
        }
        if (now >= next_video) {
            bool requested = atomic_exchange(&r->ctx->initial_frame_requested, false);
            if (r->encoder) {
                MdStreamStats st;
                md_stream_get_stats(r->host_stream, &st);
                if (r->frames_sent % 6 == 0) {
                    uint32_t raw = atomic_exchange(&r->fresh_rtt, 0);
                    if (raw) {
                        if (!r->rtt_min || raw < r->rtt_min) r->rtt_min = raw;
                        if (raw > r->rtt_max) r->rtt_max = raw;
                    }
                    uint32_t now_ms = md_stream_now_ms(), target = r->target;
#ifdef MD_ROUTE_BASELINE
                    (void)now_ms;
                    if (r->frames_sent % 30 == 0 && st.avg_rtt_ms) {
                        target = md_bitrate_ctrl_update(r->rate, st.avg_rtt_ms, now_ms);
                        pthread_mutex_lock(&r->ctx->client_mu);
                        r->ctx->writer.video_bitrate = target;
                        pthread_mutex_unlock(&r->ctx->client_mu);
                    }
#else
                    target = host_update_video_rate(r->ctx, r->rate, raw, now_ms);
#endif
                    if (target != r->target) {
                        MD_CHECK(!md_encoder_set_bitrate(r->encoder, target));
                        r->target = target;
                    }
                    r->rate_samples++;
                    r->target_sum += target;
                    r->target_sq_sum += (double)target * target;
                }
                /* Identical ping cadence for A/B. */
                if (r->frames_sent % 30 == 0) {
                    pthread_mutex_lock(&r->ctx->client_mu);
                    host_enqueue_control(r->ctx, MD_PKT_PING, 0, NULL, 0);
                    pthread_mutex_unlock(&r->ctx->client_mu);
                }
                route_encode_frame(r, next_video, requested);
            } else {
                bool narrow_recovery = r->shape->large_recovery && r->shape->bytes_per_s;
                bool half_mbit = narrow_recovery && r->shape->bytes_per_s <= 62500;
                /* Leave 5 s between scene cuts on the half-Mbit link:
                 * a 32 KiB IDR takes ~0.8 s at the audio-safe video rate. */
                bool periodic = r->frames_sent % (half_mbit ? 300 : narrow_recovery ? 240 :
                    r->shape->large_recovery ? 120 : 60) == 0;
                bool key = requested || periodic;
                r->idrs += key;
                /* The periodic scene change is large. Recovery IDRs encode the
                 * now-static scene, not another synthetic scene change. */
                unsigned idr_bytes = r->shape->idr_bytes ?
                    (periodic || r->shape->large_recovery ? r->shape->idr_bytes : 12000) : 30000;
                pthread_mutex_lock(&r->ctx->client_mu);
                if (r->frames_sent % 30 == 0) host_enqueue_control(r->ctx, MD_PKT_PING, 0, NULL, 0);
                /* Leave room for TLS framing and audio, which consume a
                 * larger share at 500 kbit/s. The IDR still takes long
                 * enough to overrun the old 250 ms chain budget. */
                unsigned delta_bytes = narrow_recovery ?
                    (half_mbit ? 400 : r->shape->bytes_per_s / 100) :
                    r->shape->large_recovery ? 10000 : 6000;
                if (!r->shape->large_recovery && r->shape->idr_bytes && !r->shape->video_overload) {
                    /* Keep the 96 KiB/2 s burst but account for it and
                     * framing in the GOP-average rate. The synthetic
                     * producer cannot adapt to the forced file share. */
                    delta_bytes = r->shape->download_progress_only ? 4200 : 5500;
                }
                host_enqueue(r->ctx, MD_PKT_VIDEO_FRAME, MD_CAP_VIDEO, video, key ? idr_bytes : delta_bytes,
                             host_frame_tag(r->ctx->control_epoch, 0), next_video, key);
                pthread_mutex_unlock(&r->ctx->client_mu);
            }
            ++r->frames_sent;
            next_video += r->shape->large_recovery ? UINT64_C(16666667) : ROUTE_FRAME_NS;
        }
        pthread_mutex_lock(&r->mu);
    }
    pthread_mutex_unlock(&r->mu);
    return NULL;
}

/* Synthetic source: keep the real writer supplied up to the credit that
 * actually made the return trip. Disk I/O is covered by the file loopbacks. */
#define ROUTE_DOWNLOAD_SIZE (1024u * 1024u)
static void route_download_pump(Route *r) {
    static const uint8_t body[MD_FEATURE_DATA_MAX] = {0x5a};
    MdFeatureFlow *flow = &r->download_send;
    HostCtx *ctx = r->ctx;
    pthread_mutex_lock(&ctx->client_mu);
    if (flow->next < flow->cap) {
        size_t len = flow->cap - flow->next;
        size_t chunk_limit = host_download_chunk_limit(ctx);
        if (len > chunk_limit) len = chunk_limit;
        const MdFeatureFrame data = {.feature = MD_WIRE_FILES_READ, .kind = MD_FEATURE_DATA,
            .operation_id = 2, .position = flow->next, .body = body, .body_len = len};
        if (host_enqueue_feature(ctx, &data, ctx->control_epoch, MD_SEND_PROGRESS))
            flow->next += len;
    }
    pthread_mutex_unlock(&ctx->client_mu);
}

/* The host's own reader path for viewer feature packets (credits, START);
 * it ends when the route closes, before the writer stops, as in the host. */
static void *route_host_reader(void *arg) {
    Route *r = arg;
    for (;;) {
        MdPacketHeader h;
        uint8_t *payload = NULL;
        if (md_stream_recv(r->host_stream, &h, &payload, 0)) break;
        if (h.type == MD_PKT_FEATURE) {
            MdFeatureFrame f;
            if (r->shape->download_min_mib_s && md_feature_decode(&f, payload, h.payload_len) &&
                f.feature == MD_WIRE_FILES_READ && f.kind == MD_FEATURE_CREDIT) {
                pthread_mutex_lock(&r->ctx->client_mu);
                MD_CHECK(md_feature_credit(&r->download_send, false, f.position, f.value) == MD_FEATURE_OK);
                pthread_mutex_unlock(&r->ctx->client_mu);
                route_download_pump(r);
            } else host_handle_feature(r->ctx, &h, payload);
        }
        else if (h.type == MD_PKT_PONG) {
            md_stream_handle_pong(r->host_stream, &h);
            MdStreamStats st;
            md_stream_get_stats(r->host_stream, &st);
            atomic_store(&r->fresh_rtt, st.last_rtt_ms);
            if (r->shape->delay_step_ns) {
                uint32_t queue_ms;
                if (md_stream_rtt_queue_ms(r->host_stream, &queue_ms) && queue_ms > r->peak_queue_ms)
                    r->peak_queue_ms = queue_ms;
            }
        }
        free(payload);
    }
    return NULL;
}

static bool route_send(MdStream *peer, uint32_t *seq, const MdFeatureFrame *frame) {
    uint8_t wire[MD_FEATURE_HEADER_SIZE + 16];
    size_t len = md_feature_encode(frame, wire, sizeof(wire));
    return len && !md_stream_send(peer, MD_PKT_FEATURE, (*seq)++, wire, (uint32_t)len);
}

static void route_show(Route *r, uint64_t stamp) {
    if (!stamp || r->nshown == ROUTE_MAX) return;
    /* Reading the SDL playhead is the fixture's presentation event. Don't
     * pair an earlier recv timestamp with a later stat: the viewer can be
     * descheduled between those operations while the SDL thread plays on. */
    struct stat st;
    if (!stat(r->output, &st))
        r->shown[r->nshown++] = (RouteShown){(uint64_t)st.st_size / (2 * sizeof(float)), stamp};
}

/* Encoded comparison mirrors the viewer's bounded hold and latest-ready
 * behavior. Keep the original one-slot workload for the existing guards. */
static void route_ready(Route *r, uint64_t stamp) {
    if (!r->encoder && !r->shape->large_recovery) { route_show(r, stamp); return; }
    if (r->ready_stamp) ++r->dropped;
    r->ready_stamp = stamp;
}

static void route_remove_held(Route *r) {
    --r->held_count;
    memmove(r->held, r->held + 1, r->held_count * sizeof(r->held[0]));
}

static void route_present_held(Route *r, MdAudioPlayback *pb, uint64_t now) {
    uint64_t clock = md_audio_playback_clock(pb, now);
    while (r->held_count) {
        MdAudioVideo action = md_audio_video_schedule(clock, r->held[0].stamp,
                                                      now - r->held[0].since);
        if (action == MD_AUDIO_VIDEO_HOLD) return;
        if (action == MD_AUDIO_VIDEO_SHOW) route_ready(r, r->held[0].stamp);
        else ++r->dropped;
        route_remove_held(r);
    }
}

static void route_decoded(Route *r, MdAudioPlayback *pb, uint64_t stamp, uint64_t now) {
    route_present_held(r, pb, now);
    uint64_t clock = md_audio_playback_clock(pb, now);
    MdAudioVideo action = md_audio_video_schedule(clock, stamp, 0);
    if (r->trace_video && stamp)
        printf("  video at %.1f ms: capture %.1f ms ago, audio minus video %.1f ms, action %s, held %u\n",
               (now - r->start) / 1e6, ((double)now - stamp) / 1e6,
               clock ? ((double)clock - stamp) / 1e6 : 0,
               action == MD_AUDIO_VIDEO_DROP ? "drop" : action == MD_AUDIO_VIDEO_HOLD ? "hold" : "show",
               r->held_count);
    if (action == MD_AUDIO_VIDEO_DROP) { ++r->dropped; return; }
    if (action == MD_AUDIO_VIDEO_HOLD) {
        bool bounded_hold = r->encoder || r->shape->large_recovery;
        if (bounded_hold && r->held_count == sizeof(r->held) / sizeof(r->held[0])) {
            ++r->dropped;
            route_remove_held(r);
        } else if (!bounded_hold && r->held_count) { ++r->dropped; return; }
        r->held[r->held_count].stamp = stamp;
        r->held[r->held_count++].since = now;
        return;
    }
    r->dropped += r->held_count;
    r->held_count = 0;
    route_ready(r, stamp);
}

static int route_compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t route_pct(const uint64_t *values, unsigned n, unsigned pct) {
    if (!n) return UINT64_MAX;
    uint64_t sorted[ROUTE_MAX * 4];
    memcpy(sorted, values, n * sizeof(*values));
    qsort(sorted, n, sizeof(*sorted), route_compare);
    unsigned i = (pct * n + 99) / 100;
    return sorted[i ? i - 1 : 0];
}

static void route_print(const char *what, const uint64_t *v, unsigned n) {
    if (!n) { printf("  %s: no samples\n", what); return; }
    printf("  %s: n=%u p50=%.1f p90=%.1f p95=%.1f max=%.1f ms\n", what, n,
           route_pct(v, n, 50) / 1e6, route_pct(v, n, 90) / 1e6, route_pct(v, n, 95) / 1e6,
           route_pct(v, n, 100) / 1e6);
}

/* When the SDL output contained frame o: the first observation past it. */
static uint64_t route_time_of(const Route *r, uint64_t o) {
    for (unsigned i = 0; i < r->nsamples; ++i)
        if (r->samples[i].frames > o) return r->samples[i].t;
    return 0;
}

typedef struct {
    uint64_t latency[ROUTE_MAX], skew[ROUTE_MAX], offset[ROUTE_MAX], capture[ROUTE_MAX];
    unsigned found, measured, mismatched, skews;
} RouteResult;

static void route_measure(const Route *r, const float *pcm, uint64_t frames, RouteResult *out) {
    unsigned last = UINT_MAX;
    uint64_t quiet = 0;
    for (uint64_t i = 1; i + ROUTE_BURST < frames; ++i) {
        if (fabsf(pcm[2 * i]) < 0.01f) { ++quiet; continue; }
        bool onset = quiet >= 480; /* a burst after at least 10 ms of silence */
        quiet = 0;
        float peak = 0;
        for (uint64_t j = i; onset && j < i + 96; ++j) peak = fmaxf(peak, fabsf(pcm[2 * j]));
        if (peak < 0.1f) continue;
        unsigned rising = 0;
        for (uint64_t j = i + 48; j < i + 48 + ROUTE_WINDOW; ++j)
            rising += pcm[2 * (j - 1)] < 0 && pcm[2 * j] >= 0;
        double hz = rising * 48000.0 / ROUTE_WINDOW, err = 1e9;
        unsigned tone = 0;
        for (unsigned k = 0; k < 8; ++k)
            if (fabs(log(hz / route_tones[k])) < err) { err = fabs(log(hz / route_tones[k])); tone = k; }
        uint64_t t = route_time_of(r, i);
        if (err < log(1.2) && t) {
            ++out->found;
            unsigned m = UINT_MAX;
            if (last == UINT_MAX) {
                for (unsigned k = tone; k < r->markers && r->marker_ns[k] <= t; k += 8) m = k;
            } else {
                m = last + 1 + (tone + 8 - (last + 1) % 8) % 8;
            }
            if (m >= r->markers || r->marker_ns[m] > t) ++out->mismatched;
            else {
                last = m;
                if (r->marker_ns[m] >= r->start + ROUTE_WARMUP_NS) {
                    out->latency[out->measured] = t - r->marker_ns[m];
                    out->offset[out->measured] = i;
                    out->capture[out->measured++] = r->marker_ns[m];
                }
            }
        }
        i += ROUTE_BURST;
    }
    for (unsigned k = 0; k < r->nshown; ++k) {
        uint64_t o = r->shown[k].output_frames;
        if (!o || r->shown[k].capture < r->start + ROUTE_WARMUP_NS) continue;
        --o;
        unsigned m = UINT_MAX;
        for (unsigned j = 0; j < out->measured && out->offset[j] <= o; ++j) m = j;
        if (m == UINT_MAX || o - out->offset[m] > 6000) continue; /* no marker in the last 125 ms */
        uint64_t audible = out->capture[m] + (o - out->offset[m]) * UINT64_C(1000000000) / 48000;
        uint64_t v = r->shown[k].capture;
        out->skew[out->skews++] = audible > v ? audible - v : v - audible;
    }
}

static uint64_t route_thread_cpu_ns(pthread_t thread) {
#ifdef __APPLE__
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(thread), THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS)
        return 0;
    return ((uint64_t)info.user_time.seconds + info.system_time.seconds) * UINT64_C(1000000000) +
        ((uint64_t)info.user_time.microseconds + info.system_time.microseconds) * 1000u;
#else
    clockid_t id;
    struct timespec ts;
    if (pthread_getcpuclockid(thread, &id) || clock_gettime(id, &ts)) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#endif
}

static void route_send_download_credit(MdStream *peer, uint32_t *seq, MdFeatureFlow *flow) {
    uint32_t window;
    if (!md_feature_file_credit(flow, flow->next, ROUTE_DOWNLOAD_SIZE, MD_FEATURE_BYTE_WINDOW, &window)) return;
    MD_CHECK(route_send(peer, seq, &(MdFeatureFrame){.feature = MD_WIRE_FILES_READ,
        .kind = MD_FEATURE_CREDIT, .operation_id = 2, .position = flow->next, .value = window}));
    MD_CHECK(md_feature_credit(flow, false, flow->next, window) == MD_FEATURE_OK);
}

static const char *route_audio_reset_name(MdAudioResetReason reason) {
    switch (reason) {
    case MD_AUDIO_RESET_ANCHOR: return "anchor";
    case MD_AUDIO_RESET_SOURCE: return "source-reset";
    case MD_AUDIO_RESET_TIMELINE: return "timeline-jump";
    case MD_AUDIO_RESET_DEADLINE: return "deadline";
    case MD_AUDIO_RESET_MISSING: return "missing-block-limit";
    case MD_AUDIO_RESET_DECODE: return "decoder-error";
    }
    return "unknown";
}

static bool route_invalid;

static int route_report(void) {
    if (md_test_failures) return md_test_report();
    if (route_invalid) return 77;
    return md_test_report();
}

/* Consecutive observations with the same file size bound a disk-sink stall
 * from below. If the viewer missed a poll but the sink kept writing, it does
 * not look like a sink stall. Ignore device startup. */
static uint64_t route_disk_stall(const Route *r) {
    uint64_t max = 0;
    for (unsigned i = 0, first = 0; i < r->nsamples; ++i) {
        if (!i || r->samples[i].t < r->start + ROUTE_WARMUP_NS ||
            r->samples[i].frames != r->samples[first].frames) first = i;
        uint64_t gap = r->samples[i].t - r->samples[first].t;
        if (gap > max) max = gap;
    }
    return max;
}

static unsigned route_run(const RouteShape *shape, const char *output) {
    unsigned failures_before = (unsigned)atomic_load(&md_test_failures);
    static Route route;
    Route *r = &route;
    memset(r, 0, sizeof(*r));
    r->shape = shape;
    r->trace_video = getenv("MD_ROUTE_TRACE_VIDEO") != NULL;
    r->output = output;
    route_build_markers(r);

    bool download = shape->download_min_mib_s > 0;
    MdFeatureFlow download_flow = {0};
    uint64_t download_start = 0, download_end = 0;
    uint32_t features = MD_FEATURE_AUDIO_LIVE | (download ? MD_FEATURE_FILES_READ : 0);
    const MdCapabilityPolicy policy = {.enabled = features, .audio_source = "fixture:audio"};
    HostServices services;
    if (!host_services_init(&services, &policy)) abort();
    fake_output_capture = true;
    services.capture = host_capture_owner_create(&(MdCaptureConfig){0});
    HostCaptureFrame first;
    MD_CHECK(!host_capture_owner_arm(services.capture, 0, &first));
    fake_output_capture = false;
    r->audio = host_audio_arm(&services, policy.audio_source, &r->gen);
    if (!r->audio) abort();

    RouteRelay relay = {.shape = shape,
        .trace_tls = shape->idr_bytes && !shape->direct_tcp && getenv("MD_ROUTE_TRACE_TLS")};
    Pair p = {0};
    MD_CHECK(route_pair(&relay, &p));
    MdSession s;
    MdSessionAccept a = reserve_features(&s, MD_CAP_VIDEO, features);
#ifdef MD_VIDEO_CHUNKS_TOKEN
    if (!getenv("MD_ROUTE_LEGACY")) {
        s.video_chunks = true;
        md_stream_enable_video_chunks(p.peer);
    }
#endif
    send_proof(p, &a);
    MD_CHECK(!md_stream_accept_binding(p.host, &s));
    ack_features(p, MD_CAP_VIDEO, features);
    static HostCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.session = &s;
    ctx.services = &services;
    ctx.audio_credit_window = shape->internet_jitter || (download && !shape->download_progress_only);
    ctx.quality.bitrate = shape->bytes_per_s ? (uint32_t)shape->bytes_per_s * 8 : MD_ENCODER_DEFAULT_BITRATE;
    atomic_init(&r->fresh_rtt, 0);
    if (getenv("MD_ROUTE_ENCODED")) {
        r->target = ctx.quality.bitrate;
        r->rate = md_bitrate_ctrl_create(&(MdBitrateCtrlConfig){
            .max_bitrate = r->target, .min_bitrate = r->target / 16, .initial_bitrate = r->target});
        r->encoder = md_encoder_create(&(MdEncoderConfig){.width = ROUTE_WIDTH,
            .height = ROUTE_HEIGHT, .fps = 30, .bitrate = r->target});
        if (!r->encoder || !r->rate) abort();
        printf("  route encoder: %s\n", md_encoder_get_name(r->encoder));
    }
    MD_CHECK(!pthread_mutex_init(&ctx.client_mu, NULL));
    MD_CHECK(!host_start_writer(&ctx, p.host));
    r->ctx = &ctx;
    r->host_stream = p.host;
    MD_CHECK(!pthread_create(&r->reader, NULL, route_host_reader, r));

    MdAudioPlayback *pb = md_audio_playback_create(true);
    MD_CHECK(pb);
    uint32_t seq = 0;
    bool trace_audio = getenv("MD_ROUTE_TRACE_AUDIO") != NULL;
    uint64_t last_audio_arrival = 0;
    MD_CHECK(route_send(p.peer, &seq, &(MdFeatureFrame){.feature = MD_WIRE_AUDIO_LIVE,
        .kind = MD_FEATURE_START, .operation_id = 1, .body = (const uint8_t *)"{}", .body_len = 2}));
    pthread_mutex_init(&r->mu, NULL);
    md_cond_init_monotonic(&r->cv);
    r->start = md_monotonic_ns();
    r->end = r->start + shape->duration_ns;
    MD_CHECK(!pthread_create(&r->source, NULL, route_source, r));

    bool opened = false;
    uint32_t audio_credit = MD_AUDIO_CREDIT;
    uint64_t incoming_stamp = 0;
    uint32_t incoming_seq = 0;
    unsigned revision = pb ? md_audio_playback_revision(pb) : 0;
    for (uint64_t now = md_monotonic_ns(); pb && now < r->end; now = md_monotonic_ns()) {
        if (download && opened && !download_start && (!shape->delay_ns || atomic_load(&r->fresh_rtt))) {
            download_start = now;
            route_send_download_credit(p.peer, &seq, &download_flow);
        }
        MdPacketHeader h;
        uint8_t *payload = NULL;
        int rc = md_stream_recv(p.peer, &h, &payload, 5); /* the client's audio cadence */
        now = md_monotonic_ns();
        MD_CHECK(rc >= 0);
        if (rc < 0) break;
        if (!rc) {
            uint64_t stamp = h.type == MD_PKT_VIDEO_FRAME && incoming_seq == h.sequence ? incoming_stamp : 0;
            incoming_stamp = 0;
            MdFeatureFrame f;
            if (h.type == MD_PKT_VIDEO_FRAME) {
                ++r->video_received;
                if (opened && !stamp) ++r->unpaired;
                route_decoded(r, pb, stamp, now);
            } else if (h.type == MD_PKT_PING) {
                MD_CHECK(!md_stream_send(p.peer, MD_PKT_PONG, seq++, NULL, 0));
            } else if (h.type == MD_PKT_FEATURE && md_feature_decode(&f, payload, h.payload_len) &&
                       f.feature == MD_WIRE_FILES_READ && download) {
                MD_CHECK(f.kind == MD_FEATURE_DATA && f.body_len &&
                         f.body_len <= MD_FEATURE_DATA_MAX && f.body[0] == 0x5a);
                MD_CHECK(md_feature_data(&download_flow, false, f.position, f.body_len));
                if (download_flow.next == ROUTE_DOWNLOAD_SIZE) download_end = now;
                route_send_download_credit(p.peer, &seq, &download_flow);
            } else if (h.type == MD_PKT_FEATURE && md_feature_decode(&f, payload, h.payload_len) &&
                       f.feature == MD_WIRE_AUDIO_LIVE) {
                if (f.kind == MD_FEATURE_STATE) {
                    cJSON *json = md_feature_parse_json(&f);
                    const cJSON *clock = cJSON_GetObjectItemCaseSensitive(json, "video_clock");
                    const cJSON *status = cJSON_GetObjectItemCaseSensitive(json, "status");
                    if (cJSON_IsObject(clock)) {
                        const cJSON *cs = cJSON_GetObjectItemCaseSensitive(clock, "sequence");
                        const cJSON *cn = cJSON_GetObjectItemCaseSensitive(clock, "capture_ns");
                        if (cJSON_IsNumber(cs) && cs->valuedouble == h.sequence + 1u && cJSON_IsString(cn)) {
                            incoming_stamp = strtoull(cn->valuestring, NULL, 10);
                            incoming_seq = h.sequence + 1u;
                        }
                    } else if (!opened && cJSON_IsString(status) && !strcmp(status->valuestring, "ready")) {
                        opened = true;
                        bool extended = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "audio_credit_window"));
                        MD_CHECK(extended == ctx.audio_credit_window);
                        if (extended) audio_credit = MD_FEATURE_AUDIO_CREDIT_MAX;
                        MD_CHECK(route_send(p.peer, &seq, &(MdFeatureFrame){.feature = MD_WIRE_AUDIO_LIVE,
                            .kind = MD_FEATURE_CREDIT, .operation_id = 1, .value = audio_credit}));
                    }
                    cJSON_Delete(json);
                } else if (f.kind == MD_FEATURE_DATA) {
                    uint64_t stamp_ns = md_feature_capture_ns(&f);
                    /* A host without credit drops a block without spending a
                     * position: the next one arrives contiguous but later. */
                    uint64_t capture = stamp_ns & ~MD_FEATURE_AUDIO_RESET;
                    if (r->packets && f.position == r->last_position + 1 &&
                        !(stamp_ns & MD_FEATURE_AUDIO_RESET) && capture > r->last_stamp + 25 * ROUTE_MS)
                        ++r->starved;
                    if (trace_audio && r->packets) {
                        uint64_t arrival_gap = now - last_audio_arrival;
                        uint64_t capture_gap = capture - r->last_stamp;
                        if (arrival_gap > 40 * ROUTE_MS || capture_gap > 25 * ROUTE_MS ||
                            (stamp_ns & MD_FEATURE_AUDIO_RESET) || f.position != r->last_position + 1)
                            printf("  audio at %.1f ms: position %llu (+%llu), capture gap %.1f ms, "
                                   "arrival gap %.1f ms, source reset %d, video received %u\n",
                                   (now - r->start) / 1e6, (unsigned long long)f.position,
                                   (unsigned long long)(f.position - r->last_position),
                                   capture_gap / 1e6, arrival_gap / 1e6,
                                   !!(stamp_ns & MD_FEATURE_AUDIO_RESET), r->video_received);
                    }
                    if (trace_audio) {
                        MdAudioResetReason pending = MD_AUDIO_RESET_ANCHOR;
                        unsigned observed = md_audio_playback_revision_reason(pb, &pending);
                        if (observed != revision)
                            printf("  before audio push at %.1f ms: %s (revision +%u)\n",
                                   (now - r->start) / 1e6, route_audio_reset_name(pending), observed - revision);
                    }
                    last_audio_arrival = now;
                    r->last_position = f.position;
                    r->last_stamp = capture;
                    ++r->packets;
                    MD_CHECK(md_audio_playback_push(pb, f.position, stamp_ns & ~MD_FEATURE_AUDIO_RESET,
                        !!(stamp_ns & MD_FEATURE_AUDIO_RESET), f.body + MD_FEATURE_AUDIO_HEADER,
                        f.body_len - MD_FEATURE_AUDIO_HEADER, now));
                    MD_CHECK(route_send(p.peer, &seq, &(MdFeatureFrame){.feature = MD_WIRE_AUDIO_LIVE,
                        .kind = MD_FEATURE_CREDIT, .operation_id = 1, .position = f.position + 1,
                        .value = audio_credit}));
                }
            }
        }
        free(payload);
        MD_CHECK(md_audio_playback_pump(pb, now));
        MdAudioResetReason reason = MD_AUDIO_RESET_ANCHOR;
        unsigned current = md_audio_playback_revision_reason(pb, &reason);
        if (revision != current) {
            /* clear_video_clock() */
            if (trace_audio)
                printf("  reanchor at %.1f ms: %s (revision +%u), last audio position %llu, last arrival %.1f ms ago\n",
                       (now - r->start) / 1e6, route_audio_reset_name(reason), current - revision,
                       (unsigned long long)r->last_position,
                       last_audio_arrival ? (now - last_audio_arrival) / 1e6 : 0);
            revision = current;
            ++r->resets;
            r->held_count = 0;
            r->ready_stamp = 0;
            incoming_stamp = 0;
        }
        route_present_held(r, pb, now);
        if (r->ready_stamp) {
            route_show(r, r->ready_stamp);
            r->ready_stamp = 0;
        }
        struct stat st;
        if (!stat(output, &st) && r->nsamples < ROUTE_MAX * 2)
            r->samples[r->nsamples++] = (RouteSample){md_monotonic_ns(),
                (uint64_t)st.st_size / (2 * sizeof(float))};
        uint64_t cursor = md_audio_playback_clock(pb, now);
        if (cursor && cursor <= now && r->nestimates < ROUTE_MAX * 4)
            r->estimates[r->nestimates++] = now - cursor;
    }

    pthread_mutex_lock(&r->mu);
    r->stop = true;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    pthread_join(r->source, NULL);
    md_encoder_destroy(r->encoder);
    md_bitrate_ctrl_destroy(r->rate);
    double download_rate = 0;
    if (download) {
        uint64_t stop = download_end ? download_end : r->end;
        download_rate = download_start && stop > download_start ?
            download_flow.next * 1e9 / ((stop - download_start) * 1048576.0) : 0;
        printf("  download '%s': %.3f MiB/s, %llu bytes (%s)\n", shape->name, download_rate,
               (unsigned long long)download_flow.next, download_end ? "complete" : "incomplete");
    }
    uint64_t writer_cpu_ns = route_thread_cpu_ns(ctx.writer.thread);
    MdStreamStats writer_sample;
    md_stream_get_stats(p.host, &writer_sample);
    printf("  writer CPU ns: %llu over %llu framed bytes\n", (unsigned long long)writer_cpu_ns,
           (unsigned long long)writer_sample.bytes_sent);
    if (shape->direct_tcp) md_stream_close(p.peer);
    else route_relay_stop(&relay); /* both ends see EOF */
    if (relay.trace_tls)
        printf("  host TLS records (incl. handshake): %u, <=256 B: %u, payload bytes: %llu, max: %u B\n",
               relay.tls_records, relay.tls_small, (unsigned long long)relay.tls_bytes, relay.tls_max);
    pthread_join(r->reader, NULL);
    host_stop_writer(&ctx, p.host);
    uint32_t queue_ms = 0;
    bool sampled = false;
    if (shape->delay_step_ns) {
        sampled = md_stream_rtt_queue_ms(p.host, &queue_ms);
        printf("  RTT queue estimate: peak %u ms, final %u ms\n", r->peak_queue_ms, queue_ms);
    }
    MdStreamStats transport;
    md_stream_get_stats(p.host, &transport);
    printf("  host wire bytes: %llu, mean RTT: %u ms\n",
           (unsigned long long)transport.bytes_sent, transport.avg_rtt_ms);
    md_audio_playback_destroy(pb); /* SDL closes and flushes the output file */
    destroy_pair(p);
    host_services_destroy(&services);
    pthread_mutex_destroy(&ctx.client_mu);
    pthread_mutex_destroy(&r->mu);
    pthread_cond_destroy(&r->cv);

    FILE *file = fopen(output, "rb");
    MD_CHECK(file);
    static float pcm[48000 * 2 * 30];
    uint64_t frames = file ? fread(pcm, 2 * sizeof(float), sizeof(pcm) / (2 * sizeof(float)), file) : 0;
    if (file) fclose(file);
    unlink(output);
    static RouteResult res;
    memset(&res, 0, sizeof(res));
    route_measure(r, pcm, frames, &res);

    unsigned expected = 0;
    for (unsigned k = 0; k < r->markers; ++k) expected += r->marker_ns[k] >= r->start + ROUTE_WARMUP_NS;
    printf("audio/video route '%s': %u markers sent, %u detected, %u measured, %u mismatched; "
           "%u of %u audio blocks delivered, %u starved, %u playout resets; "
           "video %u offered (%u IDRs), %u completed writes, %u received, %u shown, %u playout drops, %u unpaired\n",
           shape->name, expected, res.found, res.measured, res.mismatched, r->packets, r->blocks, r->starved, r->resets,
           r->frames_sent, r->idrs, ctx.frames_sent, r->video_received, r->nshown, r->dropped, r->unpaired);
    unsigned w = 0;
    while (w < r->nsamples && r->samples[w].t < r->start + ROUTE_WARMUP_NS) ++w;
    double disk_rate = 0;
    bool disk_rate_measured = false;
    if (w + 1 < r->nsamples) {
        const RouteSample *a0 = &r->samples[w], *a1 = &r->samples[r->nsamples - 1];
        disk_rate_measured = a1->t - a0->t >= 1000 * ROUTE_MS;
        if (disk_rate_measured) {
            disk_rate = (double)(a1->frames - a0->frames) * 1e9 / (double)(a1->t - a0->t);
            printf("  SDL device consumed %.0f frames/s of wall clock\n", disk_rate);
        }
    }
    route_print("capture→playout (SDL output)", res.latency, res.measured);
    route_print("capture→playout (playback clock)", r->estimates, r->nestimates);
    route_print("|A/V skew| at presentation", res.skew, res.skews);
    if (r->rate_samples) {
        uint64_t intervals[ROUTE_MAX], latency[ROUTE_MAX];
        unsigned n = 0;
        for (unsigned k = 1; k < r->nshown; ++k) {
            if (r->shown[k - 1].capture < r->start + ROUTE_WARMUP_NS) continue;
            intervals[n] = (r->shown[k].output_frames - r->shown[k - 1].output_frames) *
                UINT64_C(1000000000) / 48000;
            uint64_t t = route_time_of(r, r->shown[k].output_frames);
            latency[n++] = t > r->shown[k].capture ? t - r->shown[k].capture : 0;
        }
        double mean = r->target_sum / r->rate_samples;
        printf("  target mean %.0f bps, stddev %.0f bps; RTT %u–%u ms; "
               "present jitter %.1f ms, capture to present p95 %.1f ms\n",
               mean, sqrt(fmax(0, r->target_sq_sum / r->rate_samples - mean * mean)),
               r->rtt_min, r->rtt_max,
               n ? (route_pct(intervals, n, 95) - route_pct(intervals, n, 50)) / 1e6 : NAN,
               n ? route_pct(latency, n, 95) / 1e6 : NAN);
    }
    uint64_t disk_stall = route_disk_stall(r);
    printf("  fixture lag: source timer %.1f ms, shaper timer %.1f ms, disk stall >= %.1f ms\n",
           r->source_wake_late_ns / 1e6, relay.wake_late_ns / 1e6, disk_stall / 1e6);
    /* A full missed source/shaper block changes the workload; a disk stop
     * spanning the 60 ms playout target invalidates the wall-clock evidence.
     * The disk driver can also slip cumulatively without a single long stop:
     * below 85% of nominal it falls more than seven audio blocks behind per
     * second. This counts all SDL output frames, including silence, rather
     * than depending on what the transport actually delivered.
     * Protocol/IO checks above remain hard failures regardless of lag. */
    if (r->source_wake_late_ns >= ROUTE_BLOCK_NS || relay.wake_late_ns >= ROUTE_BLOCK_NS ||
        disk_stall >= 3 * ROUTE_BLOCK_NS || (disk_rate_measured && disk_rate < 48000 * 0.85)) {
        route_invalid = true;
        printf("INVALID: '%s' exceeded fixture timing budget; no playout verdict\n", shape->name);
        return (unsigned)atomic_load(&md_test_failures) - failures_before;
    }
    if (shape->delay_step_ns) MD_CHECK(sampled && r->peak_queue_ms >= 10 && queue_ms < 10);
    if (download) {
        MD_CHECK((download_end || shape->download_progress_only) && download_rate >= shape->download_min_mib_s);
        if (shape->download_progress_only) MD_CHECK(!r->starved && r->resets == 1);
    }
    /* The encoded jitter run stays observational (residual resets with real
     * video, md-1ujr.39); the synthetic high-RTT credit run asserts below. */
    if (shape->internet_jitter && r->encoder) return (unsigned)atomic_load(&md_test_failures) - failures_before;
    if (shape->large_recovery && !getenv("MD_ROUTE_LEGACY")) {
        /* Keep the dependent frames produced during a large IDR drain,
         * without triggering a loop of encoder recovery requests. The
         * separate clean and starvation profiles assert audio latency. */
        MD_CHECK(r->idrs <= 4);
        MD_CHECK(r->video_received * 10 >= r->frames_sent * 9);
        /* On the shaped links, playout can skip frames that missed their
         * audio clock during serialization, even with intact references. */
        if (shape->bytes_per_s) {
            MD_CHECK(r->nshown * 3 >= r->frames_sent * 2);
            MD_CHECK(!r->starved && r->resets == 1);
        } else MD_CHECK(r->nshown * 4 >= r->frames_sent * 3);
        return (unsigned)atomic_load(&md_test_failures) - failures_before;
    }
    /* The product clock covers every played block; the markers sample the
     * audible output independently and must agree with it. Markers in blocks
     * the playout skipped to absorb device drift are lost, hence 50%. */
    MD_CHECK(res.measured >= 20 && res.measured * 2 >= expected);
    uint64_t m50 = route_pct(res.latency, res.measured, 50), e50 = route_pct(r->estimates, r->nestimates, 50);
    MD_CHECK((m50 > e50 ? m50 - e50 : e50 - m50) <= 40 * ROUTE_MS);
    if (shape->internet_jitter) {
        MD_CHECK(!r->starved && r->resets == 1); /* opening anchor only */
        MD_CHECK(route_pct(res.latency, res.measured, 95) <= 250 * ROUTE_MS);
        MD_CHECK(res.skews >= 30 && route_pct(res.skew, res.skews, 95) <= 100 * ROUTE_MS);
    }
    if (shape->kind == ROUTE_CLEAN) {
        /* Plan §5 phase 4 on a clean local route. */
        MD_CHECK(!res.mismatched);
        MD_CHECK(route_pct(res.latency, res.measured, 95) <= 250 * ROUTE_MS);
        MD_CHECK(route_pct(r->estimates, r->nestimates, 95) <= 250 * ROUTE_MS);
        MD_CHECK(res.skews >= 30 && route_pct(res.skew, res.skews, 95) <= 100 * ROUTE_MS);
        MD_CHECK(r->resets == 1); /* the opening anchor only: no rebuffering */
        MD_CHECK(!r->starved);
        /* Blocks captured before the host took START or still in flight at
         * the end are not delivered; none are lost in between. */
        /* Shaped runs also lose the START/ready/credit round trips at
         * startup and the final one-way flight at the fixed stop time. */
        unsigned in_flight = download ? (unsigned)(4 * shape->delay_ns / ROUTE_BLOCK_NS) : 0;
        MD_CHECK(r->packets + 5 + in_flight >= r->blocks);
        return (unsigned)atomic_load(&md_test_failures) - failures_before;
    }
    /* Under stalls and congestion the plan records the distributions and
     * requires no growth: the last third is no later than the middle third. */
    MD_CHECK(res.mismatched * 10 <= res.found);
    unsigned third = res.measured / 3;
    uint64_t middle = route_pct(res.latency + third, third, 50);
    uint64_t tail = route_pct(res.latency + 2 * third, res.measured - 2 * third, 50);
    printf("  trend: middle-third p50 %.1f ms, last-third p50 %.1f ms\n", middle / 1e6, tail / 1e6);
    MD_CHECK(tail <= middle + 50 * ROUTE_MS);
    /* The viewer's credit (the wire's 160 ms window) outlasts a stall, so
     * the host never drops a block for want of it; four blocks did. */
    if (shape->kind == ROUTE_STALLS) MD_CHECK(!r->starved);
#ifdef MD_VIDEO_CHUNKS_TOKEN
    if (shape->idr_bytes && !getenv("MD_ROUTE_LEGACY")) {
        MD_CHECK(route_pct(res.latency, res.measured, 95) <= 250 * ROUTE_MS);
        /* A source that cannot lower its rate may offer too many video
         * bytes for timely presentation. In that case require bounded
         * audio and file progress; the in-budget run still checks skew. */
        if (!shape->video_overload)
            MD_CHECK(res.skews >= 30 && route_pct(res.skew, res.skews, 95) <= 100 * ROUTE_MS);
        MD_CHECK(!r->starved && !r->unpaired);
    }
#endif
    return (unsigned)atomic_load(&md_test_failures) - failures_before;
}

static int test_audio_av_route(void) {
    char output[] = "/tmp/metadesk-av-route-XXXXXX";
    int fd = mkstemp(output);
    if (fd < 0) return 1;
    close(fd);
    setenv("SDL_AUDIODRIVER", "disk", 1);
    setenv("SDL_DISKAUDIOFILE", output, 1);
    MdAudioPlayback *probe = md_audio_playback_create(true);
    if (!probe) {
        unlink(output);
        printf("SKIP: SDL disk audio driver unavailable\n");
        return 77;
    }
    md_audio_playback_destroy(probe);
    /* Clean local route: loopback with small bursty jitter. */
    static const RouteShape clean = {.name = "clean local", .delay_ns = 1 * ROUTE_MS,
        .jitter_ns = 4 * ROUTE_MS, .buffer = 262144, .duration_ns = 6000 * ROUTE_MS};
    /* Congested: ~80% utilization with keyframe bursts, jitter and outages. */
    static const RouteShape congested = {.name = "congested", .delay_ns = 10 * ROUTE_MS,
        .jitter_ns = 10 * ROUTE_MS, .bytes_per_s = 250000, .buffer = 48000,
        .outage_every_ns = 1500 * ROUTE_MS, .outage_ns = 100 * ROUTE_MS,
        .duration_ns = 8000 * ROUTE_MS, .kind = ROUTE_CONGESTED};
    static const RouteShape large_idr = {.name = "large recovery IDR at 60 fps",
        .delay_ns = 1 * ROUTE_MS, .buffer = 262144, .duration_ns = 6000 * ROUTE_MS,
        .idr_bytes = 160 * 1024, .large_recovery = true};
    static const RouteShape large_idr_2m = {.name = "large recovery IDR at 2 Mbit/s",
        .delay_ns = 10 * ROUTE_MS, .bytes_per_s = 250000, .buffer = 48000,
        .duration_ns = 8000 * ROUTE_MS, .idr_bytes = 96 * 1024, .large_recovery = true};
    static const RouteShape large_idr_500k = {.name = "large recovery IDR at 500 kbit/s",
        .delay_ns = 10 * ROUTE_MS, .bytes_per_s = 62500, .buffer = 16000,
        .duration_ns = 10000 * ROUTE_MS, .idr_bytes = 32 * 1024, .large_recovery = true};
    /* Stalls: an unlimited link that delivers nothing either way for 100 ms
     * each second, so no kernel backlog builds and only credit can starve
     * the host. Held credits make the host's blackout the outage plus a
     * round trip, within 160 ms of credit but well past 80 ms. */
    static const RouteShape stalls = {.name = "stalls", .delay_ns = 1 * ROUTE_MS,
        .jitter_ns = 4 * ROUTE_MS, .buffer = 262144, .outage_every_ns = 1000 * ROUTE_MS,
        .outage_ns = 100 * ROUTE_MS, .duration_ns = 6000 * ROUTE_MS, .kind = ROUTE_STALLS};
    /* A realistic large IDR alone takes ~393 ms at 2 Mbit/s, longer than
     * the entire live-audio credit window. Run this profile standalone to
     * compare performance counters without mixing in other workloads. */
    static const RouteShape starvation = {.name = "md-alwg", .delay_ns = 10 * ROUTE_MS,
        .jitter_ns = 10 * ROUTE_MS, .bytes_per_s = 250000, .buffer = 48000,
        .idr_bytes = 96 * 1024, .duration_ns = 8000 * ROUTE_MS, .kind = ROUTE_CONGESTED};
    static const RouteShape jitter = {.name = "internet jitter", .delay_ns = 25 * ROUTE_MS,
        .internet_jitter = true, .bytes_per_s = 250000, .buffer = 48000,
        .duration_ns = 12000 * ROUTE_MS, .kind = ROUTE_CONGESTED};
    const char *profile = getenv("MD_ROUTE_ENCODED");
    if (profile) {
        const RouteShape *shape = !strcmp(profile, "clean") ? &clean :
            !strcmp(profile, "congested") ? &congested :
            !strcmp(profile, "jitter") ? &jitter : NULL;
        if (!shape) { unlink(output); return 1; }
        md_perf_init();
        route_run(shape, output);
        md_perf_finish();
        return route_report();
    }
    if (getenv("MD_ROUTE_DOWNLOAD_NARROW")) {
        RouteShape files = starvation;
        files.name = "md-alwg with download";
        files.download_min_mib_s = 0.015; /* Over twice the old 6.7 KiB/s cap. */
        files.download_progress_only = true;
        route_run(&files, output);
        /* 6000-byte deltas at 30 Hz plus 96 KiB IDRs every 2 s use
         * ~229 kB/s before audio, files and framing on a 250 kB/s link.
         * Keep the original saturation workload as the audio guard. */
        files.name = "md-alwg with download and video overload";
        files.video_overload = true;
        route_run(&files, output);
        return route_report();
    }
    const char *tcp_delay = getenv("MD_ROUTE_DOWNLOAD_DIRECT_TCP");
    if (tcp_delay) {
        /* The delay is applied by the kernel, not route_due. Keep the same
         * startup/tail accounting and throughput floors as the proxy case. */
        unsigned delay = !strcmp(tcp_delay, "0") ? 0 : !strcmp(tcp_delay, "25") ? 25 :
                         !strcmp(tcp_delay, "75") ? 75 : 0;
        if (!delay && strcmp(tcp_delay, "0")) { unlink(output); return 1; }
        RouteShape files = {.name = "external TCP shaper", .direct_tcp = true,
            .delay_ns = delay * ROUTE_MS, .idr_bytes = 12000, .duration_ns = 8000 * ROUTE_MS,
            .download_min_mib_s = delay == 75 ? 0.25 : delay == 25 ? 0.55 : 0.75};
        route_run(&files, output);
        return route_report();
    }
    if (getenv("MD_ROUTE_DOWNLOAD")) {
        const unsigned delays[] = {0, 25, 75};
        const double floors[] = {0.75, 0.55, 0.25};
        const char *names[] = {"loopback", "50 ms RTT", "150 ms RTT"};
        for (unsigned i = 0; i < 3; ++i) {
            RouteShape files = {.name = names[i], .delay_ns = delays[i] * ROUTE_MS,
                .bytes_per_s = 4000000, .buffer = 512 * 1024, .duration_ns = 6000 * ROUTE_MS,
                .download_min_mib_s = floors[i]};
            route_run(&files, output);
        }
        return route_report();
    }
    if (getenv("MD_ROUTE_DELAY_STEP")) {
        RouteShape step = {.name = "permanent RTT step", .delay_ns = 2 * ROUTE_MS,
            .delay_step_ns = 2500 * ROUTE_MS, .buffer = 262144, .duration_ns = 17000 * ROUTE_MS};
        route_run(&step, output);
        return route_report();
    }
    const char *large_idr_profile = getenv("MD_ROUTE_LARGE_IDR");
    if (large_idr_profile && !strcmp(large_idr_profile, "500k")) {
        route_run(&large_idr_500k, output);
        return route_report();
    }
    if (large_idr_profile) {
        route_run(&large_idr, output);
        route_run(&large_idr_2m, output);
        route_run(&large_idr_500k, output);
        return route_report();
    }
    if (getenv("MD_ROUTE_STARVATION")) {
        md_perf_init();
        route_run(&starvation, output);
        md_perf_finish();
        return route_report();
    }
    static const RouteShape jitter_credit = {.name = "internet jitter credit", .delay_ns = 25 * ROUTE_MS,
        .internet_jitter = true, .bytes_per_s = 250000, .buffer = 48000,
        .duration_ns = 8000 * ROUTE_MS, .kind = ROUTE_CONGESTED};
    if (getenv("MD_ROUTE_AUDIO_HIGH_RTT")) {
        route_run(&jitter_credit, output);
        return route_report();
    }
    route_run(&clean, output);
    route_run(&stalls, output);
    route_run(&congested, output);
    route_run(&starvation, output);
    route_run(&large_idr, output);
    route_run(&large_idr_2m, output);
    route_run(&large_idr_500k, output);
    return route_report();
}
