/*
 * metadesk — fips_embed.c
 * In-process FIPS node over nostrc's libfipsnode. See fips_embed.h.
 */
#define MD_LOG_TAG "fips-embed"

#include "fips_embed.h"
#include "fips_node_key.h"
#include "log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/crypto.h>

#define MD_FIPS_EMBED_YAML_MAX (64 * 1024)

/* The whole file as a NUL-terminated string, or NULL with errno set. */
static char *read_config(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *text = malloc(MD_FIPS_EMBED_YAML_MAX + 1);
    size_t n = text ? fread(text, 1, MD_FIPS_EMBED_YAML_MAX + 1, f) : 0;
    /* A NUL would end the text early and hide the rest from the parser. */
    int saved = !text ? ENOMEM : ferror(f) ? EIO : n > MD_FIPS_EMBED_YAML_MAX ? EFBIG
              : memchr(text, '\0', n) ? EINVAL : 0;
    fclose(f);
    if (saved) {
        if (text) OPENSSL_cleanse(text, MD_FIPS_EMBED_YAML_MAX + 1);
        free(text);
        errno = saved;
        return NULL;
    }
    text[n] = '\0';
    return text;
}

/* A URL that can sit inside a single-quoted YAML scalar unchanged. */
static bool plain_url(const char *url, const char *const *schemes) {
    if (!url) return false;
    size_t n = strlen(url), skip = 0;
    for (; *schemes; ++schemes)
        if (!strncmp(url, *schemes, strlen(*schemes))) skip = strlen(*schemes);
    if (!skip || n == skip || n > 255) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)url[i];
        bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum && !strchr(".:/-_[]%@~+=?&", c)) return false;
    }
    return true;
}

static bool yaml_list(char *out, size_t cap, size_t *used, const char *key,
                      const char *const *urls, size_t count) {
    int n = snprintf(out + *used, cap - *used, "      %s: [", key);
    for (size_t i = 0; n >= 0 && (size_t)n < cap - *used && i <= count; ++i) {
        *used += (size_t)n;
        n = i < count ? snprintf(out + *used, cap - *used, "%s'%s'", i ? ", " : "", urls[i])
                      : snprintf(out + *used, cap - *used, "]\n");
    }
    if (n < 0 || (size_t)n >= cap - *used) return false;
    *used += (size_t)n;
    return true;
}

char *md_fips_embed_default_yaml(const char *const *relays, size_t relay_count,
                                 const char *const *stun, size_t stun_count,
                                 char *err, size_t err_len) {
    static const char *const relay_schemes[] = { "wss://", "ws://", NULL };
    static const char *const stun_schemes[] = { "stun:", NULL };
    const char *why = NULL, *bad = "";
    if (!relays || !relay_count) why = "the embedded FIPS node needs a relay to meet its counterpart on";
    else if (!stun || !stun_count)
        why = "the embedded FIPS node needs --fips-stun stun:HOST:PORT to learn the address it "
              "advertises (none is built in), or --fips-config FILE";
    else if (relay_count > MD_FIPS_EMBED_RELAYS_MAX || stun_count > MD_FIPS_EMBED_STUN_MAX)
        why = "too many relays or STUN servers for the embedded FIPS node";
    for (size_t i = 0; !why && i < relay_count; ++i)
        if (!plain_url(relays[i], relay_schemes)) { why = "not a ws:// or wss:// relay URL: "; bad = relays[i] ? relays[i] : ""; }
    for (size_t i = 0; !why && i < stun_count; ++i)
        if (!plain_url(stun[i], stun_schemes)) { why = "not a stun:HOST:PORT server: "; bad = stun[i] ? stun[i] : ""; }
    size_t cap = 512 + (relay_count * 2 + stun_count) * 260, used = 0;
    char *yaml = why ? NULL : malloc(cap);
    if (!yaml) {
        if (err && err_len) snprintf(err, err_len, "%s%.200s", why ? why : "out of memory", bad);
        errno = why ? EINVAL : ENOMEM;
        return NULL;
    }
    /* policy configured_only with no peers: nobody is answered until
     * md_fips_embed_admit() names the session's counterpart. Every list is
     * written out, because fipsd's own defaults name public servers.
     * share_local_candidates lets two nodes behind one NAT meet directly. */
    int n = snprintf(yaml, cap,
                     "node:\n"
                     "  rendezvous:\n"
                     "    nostr:\n"
                     "      enabled: true\n"
                     "      policy: configured_only\n"
                     "      advertise: true\n"
                     "      share_local_candidates: true\n");
    bool ok = n > 0 && (size_t)n < cap;
    if (ok) used = (size_t)n;
    ok = ok && yaml_list(yaml, cap, &used, "advert_relays", relays, relay_count) &&
         yaml_list(yaml, cap, &used, "dm_relays", relays, relay_count) &&
         yaml_list(yaml, cap, &used, "stun_servers", stun, stun_count);
    if (ok) {
        n = snprintf(yaml + used, cap - used,
                     "transports:\n  udp: {bind_addr: '0.0.0.0:0', advertise_on_nostr: true}\n");
        ok = n > 0 && (size_t)n < cap - used;
    }
    if (!ok) {
        free(yaml);
        if (err && err_len) snprintf(err, err_len, "embedded FIPS node configuration too long");
        errno = EINVAL;
        return NULL;
    }
    return yaml;
}

MdFipsEmbed *md_fips_embed_open(const MdFipsEmbedOpen *open, char *err, size_t err_len) {
    if (err && err_len) err[0] = '\0';
    if (!md_fips_embed_supported())
        return md_fips_embed_start(NULL, err, err_len);
    if (!open || !open->role) {
        if (err && err_len) snprintf(err, err_len, "no role for the embedded FIPS node");
        errno = EINVAL;
        return NULL;
    }
    const char *role = open->role, *config_path = open->config_path;
#ifdef _WIN32
    /* libfipsnode has no relay rendezvous on Windows yet: the built-in
     * configuration would start a node that can meet nobody. */
    if (!config_path) {
        if (err && err_len)
            snprintf(err, err_len, "the embedded FIPS node cannot find peers through relays on Windows "
                     "yet; give it --fips-config FILE with the peers listed");
        errno = ENOTSUP;
        return NULL;
    }
#endif
    char *default_dir = open->state_dir ? NULL : md_fips_node_default_dir(role);
    const char *dir = open->state_dir ? open->state_dir : default_dir;
    char *yaml = NULL;
    uint8_t key[MD_FIPS_NODE_KEY_LEN];
    MdFipsNodeKeyInfo key_info = {0};
    MdFipsEmbed *node = NULL;
    int saved = EINVAL;
    if (!dir) {
        if (err && err_len) snprintf(err, err_len, "no state directory for the %s node", role);
    } else if (config_path && !(yaml = read_config(config_path))) {
        saved = errno;
        if (err && err_len)
            snprintf(err, err_len, "cannot read %s: %s", config_path, strerror(saved));
    } else if (!config_path &&
               !(yaml = md_fips_embed_default_yaml(open->relays, open->relay_count, open->stun_servers,
                                                   open->stun_count, err, err_len))) {
        saved = errno;
    } else if (md_fips_node_key_open(role, dir, key, &key_info, err, err_len) != 0) {
        saved = EACCES;
    } else {
        if (key_info.source == MD_FIPS_NODE_KEY_SECURE_STORE)
            MD_LOG_I("%s node key: OS secure store", role);
        else if (key_info.source == MD_FIPS_NODE_KEY_FILE)
            MD_LOG_I("%s node key: owner-only file in %s", role, dir);
        else
            MD_LOG_W("%s node key: owner-only file in %s (OS secure store %s; a key kept "
                     "there is a different node identity)", role, dir,
                     key_info.store_error == MD_CREDENTIAL_LOCKED ? "is locked" : "is not available");
        MdFipsEmbedConfig config = { .secret_key = key, .yaml = yaml, .state_dir = dir };
        node = md_fips_embed_start(&config, err, err_len);
        saved = errno;
    }
    OPENSSL_cleanse(key, sizeof(key));
    if (yaml) OPENSSL_cleanse(yaml, strlen(yaml)); /* may carry a node.identity.nsec */
    free(yaml);
    free(default_dir);
    if (!node) errno = saved;
    return node;
}

bool md_fips_embed_auto(const char *control_socket, uint32_t timeout_ms, char *why, size_t why_len) {
    MdFipsControlResponse status;
    md_fips_control_response_init(&status);
    MdFipsControlResult result = md_fips_control_request(control_socket, "show_status", NULL,
                                                         timeout_ms, &status);
    bool daemon = result == MD_FIPS_CONTROL_OK;
    bool embedded = !daemon && md_fips_embed_supported();
    if (why && why_len) {
        if (daemon)
            snprintf(why, why_len, "a FIPS daemon answers on %s", status.socket_path);
        else
            snprintf(why, why_len, "no FIPS daemon answers on %s (%s)%s", status.socket_path,
                     md_fips_control_result_string(result),
                     embedded ? "" : ", and this build has no embedded node");
    }
    md_fips_control_response_free(&status);
    return embedded;
}

bool md_fips_rendezvous_reachable(const MdFipsRendezvous *r) {
    return r && r->state == MD_FIPS_RENDEZVOUS_UP && r->advert_published;
}

const char *md_fips_rendezvous_describe(const MdFipsRendezvous *r, char *buf, size_t len) {
    if (!buf || !len) return "";
    MdFipsRendezvous none = {0};
    if (!r) r = &none;
    switch (r->state) {
    case MD_FIPS_RENDEZVOUS_UP:
        if (r->advert_published)
            snprintf(buf, len, "on %u of %u relay%s, address advert accepted", r->relays_live, r->relays,
                     r->relays == 1 ? "" : "s");
        else
            snprintf(buf, len, "on %u of %u relay%s, but no relay has accepted the node's address yet: "
                     "it may have none to give (check that the STUN server answers)",
                     r->relays_live, r->relays, r->relays == 1 ? "" : "s");
        break;
    case MD_FIPS_RENDEZVOUS_CONNECTING:
        snprintf(buf, len, "not on any relay yet (%u of %u usable, %u live): check that the relay%s can be reached",
                 r->relays_usable, r->relays, r->relays_live, r->relays == 1 ? "" : "s");
        break;
    case MD_FIPS_RENDEZVOUS_FAILED:
        /* libfipsnode probes the configured relays; do not substitute a signaling relay. */
        snprintf(buf, len, "unsupported embedded rendezvous configuration: none of the %u configured relay%s "
                 "can carry the node rendezvous. Use a shared relay listing NIP-1 and NIP-40 in NIP-11 "
                 "(no payment or proof of work) "
                 "via --relay, or update the rendezvous relays in --fips-config FILE; then restart",
                 r->relays, r->relays == 1 ? "" : "s");
        break;
    case MD_FIPS_RENDEZVOUS_NONE:
        snprintf(buf, len, "the node's configuration has no relay rendezvous; it reaches only the peers it lists");
        break;
    default:
        snprintf(buf, len, "the rendezvous state is not known");
        break;
    }
    return buf;
}

#ifndef MD_HAVE_FIPS_EMBED

bool md_fips_embed_supported(void) { return false; }

unsigned md_fips_embed_abi(void) { return 0; }

MdFipsRendezvousState md_fips_embed_wait_rendezvous(MdFipsEmbed *node, uint32_t timeout_ms,
                                                    MdFipsRendezvous *out) {
    (void)node; (void)timeout_ms;
    if (out) memset(out, 0, sizeof(*out));
    return MD_FIPS_RENDEZVOUS_UNKNOWN;
}

MdFipsEmbed *md_fips_embed_start(const MdFipsEmbedConfig *config,
                                 char *err, size_t err_len) {
    (void)config;
    if (err && err_len)
        snprintf(err, err_len, "this build has no embedded FIPS node");
    errno = ENOTSUP;
    return NULL;
}

void md_fips_embed_stop_with_listener(MdFipsEmbed *node, MdStreamServer *server) {
    (void)node;
    md_stream_server_destroy(server);
}

int md_fips_embed_admit(MdFipsEmbed *node, const char *npub) {
    (void)node;
    return npub ? ENOTSUP : 0;
}

int md_fips_embed_identity(MdFipsEmbed *node,
                           char npub[MD_FIPS_EMBED_NPUB_MAX],
                           char ipv6[MD_FIPS_EMBED_IPV6_MAX]) {
    (void)node; (void)npub; (void)ipv6;
    return -1;
}

MdFipsPeerReadinessState md_fips_embed_wait_peer_ready(MdFipsEmbed *node,
                                                       const char *peer_npub,
                                                       uint32_t timeout_ms,
                                                       MdFipsPeerReadiness *out) {
    (void)node; (void)peer_npub; (void)timeout_ms;
    if (out) {
        memset(out, 0, sizeof(*out));
        out->state = MD_FIPS_PEER_ERROR;
        out->control_result = MD_FIPS_CONTROL_UNSUPPORTED;
        snprintf(out->detail, sizeof(out->detail), "this build has no embedded FIPS node");
    }
    return MD_FIPS_PEER_ERROR;
}

MdStream *md_fips_embed_connect(MdFipsEmbed *node, const char *npub,
                                uint16_t port, uint32_t timeout_ms) {
    (void)node; (void)npub; (void)port; (void)timeout_ms;
    errno = ENOTSUP;
    return NULL;
}

MdStreamServer *md_fips_embed_listen(MdFipsEmbed *node, uint16_t port,
                                     const MdStreamTlsConfig *tls) {
    (void)node; (void)port; (void)tls;
    errno = ENOTSUP;
    return NULL;
}

#else /* MD_HAVE_FIPS_EMBED */

#include <fips/node.h>
#if FIPS_NODE_ABI_VERSION < 3
#error "libfipsnode with ABI 3 (fips_node_peer_add) or newer is required"
#endif
#include <pthread.h>

#include "log.h"
#include "md_socket.h"
#include "md_time.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <time.h>
#if FIPS_NODE_ABI_VERSION >= 6
#include <ifaddrs.h>
#include <net/if.h>
#endif
#endif

struct MdFipsEmbed {
    fips_node *node;
    fips_socket_t event_fd;
    bool report_only;
    /* The node has one event queue. Waiters take turns as its reader: two
     * at once could each consume the wake-up the other was waiting for. */
    pthread_mutex_t wait_mu;
    /* The runtime peer named by md_fips_embed_admit(), or "". */
    pthread_mutex_t admit_mu;
    char admitted[MD_FIPS_EMBED_NPUB_MAX];
};

bool md_fips_embed_supported(void) { return true; }

static void embed_log(void *ctx, fips_log_level level, const char *module,
                      const char *message) {
    (void)ctx;
    /* The node narrates its own lifecycle at info; for a metadesk session
     * that is debugging detail. Warnings and errors pass through. */
    MdLogLevel md = level == FIPS_LOG_ERROR ? MD_LOG_ERROR
                  : level == FIPS_LOG_WARN  ? MD_LOG_WARN : MD_LOG_DEBUG;
    md_log_emit(md, MD_LOG_TAG, "%s: %s", module ? module : "node", message ? message : "");
}

static void set_err(char *err, size_t err_len, const char *step, int code,
                    const char *detail) {
    if (!err || !err_len) return;
    snprintf(err, err_len, "%s: %s%s%s", step, strerror(code),
             detail && detail[0] ? ": " : "", detail ? detail : "");
}

static MdFipsEmbed *start_node(const MdFipsEmbedConfig *config, bool report_only,
                               char *err, size_t err_len) {
    if (err && err_len) err[0] = '\0';
    if (!config || !config->yaml) {
        set_err(err, err_len, "configure", EINVAL, "no node configuration");
        errno = EINVAL;
        return NULL;
    }
    if (fips_node_abi_version() < FIPS_NODE_ABI_VERSION) {
        set_err(err, err_len, "load", ENOTSUP, "libfipsnode is older than this build expects");
        errno = ENOTSUP;
        return NULL;
    }
    MdFipsEmbed *e = calloc(1, sizeof(*e));
    if (!e || pthread_mutex_init(&e->wait_mu, NULL) != 0) {
        free(e);
        e = NULL;
    } else if (pthread_mutex_init(&e->admit_mu, NULL) != 0) {
        pthread_mutex_destroy(&e->wait_mu);
        free(e);
        e = NULL;
    }
    if (!e) {
        set_err(err, err_len, "allocate", ENOMEM, NULL);
        errno = ENOMEM;
        return NULL;
    }
    e->event_fd = FIPS_INVALID_SOCKET;
    e->report_only = report_only;

    char detail[256] = "";
    const char *step = "configure";
    fips_node_config *cfg = NULL;
    int r = fips_node_config_new(&cfg);
#if FIPS_NODE_ABI_VERSION >= 6
    if (!r && report_only) r = fips_node_config_set_lan_report_only(cfg, true);
#endif
    if (!r) r = fips_node_config_set_yaml(cfg, config->yaml, 0);
    if (!r && config->secret_key) r = fips_node_config_set_secret_key(cfg, config->secret_key);
    if (!r && config->state_dir) r = fips_node_config_set_state_dir(cfg, config->state_dir);
    if (!r) r = fips_node_config_set_log(cfg, embed_log, NULL, md_log_level() >= MD_LOG_DEBUG ? FIPS_LOG_DEBUG : FIPS_LOG_INFO);
    if (!r && (r = fips_node_create(cfg, &e->node, detail, sizeof(detail)))) step = "create";
    fips_node_config_free(cfg);
    if (!r && (r = fips_node_event_fd(e->node, &e->event_fd))) step = "event descriptor";
    if (!r && (r = fips_node_start(e->node))) step = "start";
    if (r) {
        set_err(err, err_len, step, r, detail);
        fips_node_destroy(e->node);
        pthread_mutex_destroy(&e->wait_mu);
        pthread_mutex_destroy(&e->admit_mu);
        free(e);
        errno = r;
        return NULL;
    }
    fips_node_status st;
    if (!report_only && fips_node_status_get(e->node, &st) == 0) {
        if (st.state == FIPS_NODE_DEGRADED)
            MD_LOG_W("node running degraded: a configured transport is missing");
        MD_LOG_I("embedded FIPS node running as %.12s...", st.npub);
    }
    return e;
}

MdFipsEmbed *md_fips_embed_start(const MdFipsEmbedConfig *config,
                                 char *err, size_t err_len) {
    return start_node(config, false, err, err_len);
}

void md_fips_embed_stop_with_listener(MdFipsEmbed *e, MdStreamServer *server) {
    if (e) {
        /* Stop the accept pump and stack before closing the listener.
         * Closing on a live stack does a synchronous unlisten with no
         * timeout. Once stopped, listener close only releases its local
         * handles; the node still owns the stack storage. */
        MD_LOG_D("shutdown: stopping embedded FIPS runtime");
        fips_node_stop(e->node, FIPS_NODE_STOP_GRACEFUL);
    }
    if (server) {
        MD_LOG_D("shutdown: releasing stream listener");
        md_stream_server_destroy(server);
    }
    if (!e) return;
    fips_node_destroy(e->node);
    pthread_mutex_destroy(&e->wait_mu);
    pthread_mutex_destroy(&e->admit_mu);
    free(e);
}

static void pause_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
#endif
}

int md_fips_embed_admit(MdFipsEmbed *e, const char *npub) {
    if (!e) return npub ? EINVAL : 0;
    if (npub && (!npub[0] || strlen(npub) >= MD_FIPS_EMBED_NPUB_MAX)) return EINVAL;
    pthread_mutex_lock(&e->admit_mu);
    int r = 0;
    if (e->admitted[0] && (!npub || strcmp(npub, e->admitted))) {
        /* EAGAIN: the node's command queue is full, which its own thread
         * clears in moments. A release must not be lost to that, so ask
         * again for up to a second before giving up. */
        for (int attempt = 0; (r = fips_node_peer_remove(e->node, e->admitted)) == EAGAIN && attempt < 20; ++attempt)
            pause_ms(50);
        if (!r) {
            MD_LOG_I("released node %.12s...", e->admitted);
            e->admitted[0] = '\0';
        }
    }
    if (!r && npub && !e->admitted[0]) {
        r = fips_node_peer_add(e->node, npub, 0);
        if (!r) {
            snprintf(e->admitted, sizeof(e->admitted), "%s", npub);
            MD_LOG_I("admitted node %.12s...", npub);
        } else if (r == ENOTSUP) {
            r = 0; /* no rendezvous: the configuration's peers are all there is */
        }
    }
    pthread_mutex_unlock(&e->admit_mu);
    return r;
}

int md_fips_embed_identity(MdFipsEmbed *e,
                           char npub[MD_FIPS_EMBED_NPUB_MAX],
                           char ipv6[MD_FIPS_EMBED_IPV6_MAX]) {
    fips_node_status st;
    if (!e || fips_node_status_get(e->node, &st) != 0 || !st.npub[0]) return -1;
    if (npub) snprintf(npub, MD_FIPS_EMBED_NPUB_MAX, "%s", st.npub);
    if (ipv6 && !inet_ntop(AF_INET6, st.ipv6, ipv6, MD_FIPS_EMBED_IPV6_MAX)) return -1;
    return 0;
}

static MdFipsPeerReadinessState ready_result(MdFipsPeerReadiness *out,
                                             MdFipsPeerReadinessState state,
                                             const char *fmt, const char *arg) {
    if (out) {
        out->state = state;
        snprintf(out->detail, sizeof(out->detail), fmt, arg);
    }
    return state;
}

/* Takes a bounded batch of queued events, so a busy node cannot keep a
 * waiter from re-reading the state and its deadline; the descriptor stays
 * readable while more are queued. Events are hints: the status calls tell
 * the state. */
#define EMBED_EVENT_BATCH 64
static void drain_events(MdFipsEmbed *e) {
    fips_event ev;
    for (int i = 0; i < EMBED_EVENT_BATCH && fips_node_next_event(e->node, &ev) == 0; i++) {
        if (ev.kind == FIPS_EVENT_HANDSHAKE_FAILED)
            MD_LOG_W("link handshake failed with %.12s...", ev.npub[0] ? ev.npub : "unknown peer");
        else if (ev.kind == FIPS_EVENT_OVERFLOW)
            MD_LOG_D("%u node events dropped", (unsigned)ev.value);
    }
}

MdFipsPeerReadinessState md_fips_embed_wait_peer_ready(MdFipsEmbed *e,
                                                       const char *peer_npub,
                                                       uint32_t timeout_ms,
                                                       MdFipsPeerReadiness *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
        out->control_result = MD_FIPS_CONTROL_OK;
    }
    if (!e || !peer_npub)
        return ready_result(out, MD_FIPS_PEER_ERROR, "%s", "no embedded node or peer");

    uint64_t deadline = md_monotonic_ns() / 1000000u + timeout_ms;
    MdFipsPeerReadinessState result;
    /* A snapshot neither waits nor reads events, so it needs no turn. */
    bool waiting = timeout_ms > 0;
    if (waiting) pthread_mutex_lock(&e->wait_mu);
    for (;;) {
        /* Read the state before waiting: the event descriptor is
         * level-triggered, so a change that lands after this read still
         * wakes the poll below. */
        fips_peer_status ps;
        fips_node_status st;
        if (fips_node_peer_status(e->node, peer_npub, &ps) != 0) {
            result = ready_result(out, MD_FIPS_PEER_ERROR, "%s", "not a valid npub");
            break;
        }
        if (ps.route_usable) {
            result = ready_result(out, MD_FIPS_PEER_READY, "embedded node has a usable %s",
                                  ps.session_up ? "session" : "direct link");
            break;
        }
        if (fips_node_status_get(e->node, &st) != 0 ||
            (st.state != FIPS_NODE_RUNNING && st.state != FIPS_NODE_DEGRADED)) {
            result = ready_result(out, MD_FIPS_PEER_ERROR, "%s", "embedded node is not running");
            break;
        }
        uint64_t now = md_monotonic_ns() / 1000000u;
        if (now >= deadline) {
            bool known = ps.configured || ps.link_up || ps.session_up;
            result = known
                ? ready_result(out, MD_FIPS_PEER_CONVERGING, "peer %s but no usable route yet",
                               ps.link_up ? "linked" : "configured")
                : ready_result(out, MD_FIPS_PEER_NOT_FOUND, "%s",
                               "peer not configured in or discovered by the embedded node");
            break;
        }
        uint64_t left = deadline - now;
        MdPollFd pfd = { .fd = (MdSocket)e->event_fd, .events = POLLIN };
        int ready = md_socket_poll(&pfd, 1, left > INT32_MAX ? INT32_MAX : (int)left);
        if (ready < 0 && errno != EINTR) {
            result = ready_result(out, MD_FIPS_PEER_ERROR, "waiting on node events: %s",
                                  strerror(errno));
            break;
        }
        if (ready > 0 && !(pfd.revents & POLLIN)) {
            /* Error or hangup without data would otherwise spin here. */
            result = ready_result(out, MD_FIPS_PEER_ERROR, "%s", "node event channel closed");
            break;
        }
        if (ready > 0) drain_events(e);
    }
    if (waiting) pthread_mutex_unlock(&e->wait_mu);
    return result;
}

unsigned md_fips_embed_abi(void) { return FIPS_NODE_ABI_VERSION; }

/* One reading of the rendezvous; false when the node cannot be asked. */
static bool rendezvous_now(MdFipsEmbed *e, MdFipsRendezvous *r) {
    memset(r, 0, sizeof(*r));
#if FIPS_NODE_ABI_VERSION >= 5
    fips_node_status st;
    if (fips_node_status_get(e->node, &st) != 0) return false;
    /* A node that is not running has no rendezvous to speak of, whatever
     * its last snapshot said: UNKNOWN, not "connecting" or "up". */
    if (st.state != FIPS_NODE_RUNNING && st.state != FIPS_NODE_DEGRADED) return false;
    switch (st.rendezvous) {
    case FIPS_RENDEZVOUS_NONE: r->state = MD_FIPS_RENDEZVOUS_NONE; break;
    case FIPS_RENDEZVOUS_CONNECTING: r->state = MD_FIPS_RENDEZVOUS_CONNECTING; break;
    case FIPS_RENDEZVOUS_UP: r->state = MD_FIPS_RENDEZVOUS_UP; break;
    case FIPS_RENDEZVOUS_FAILED: r->state = MD_FIPS_RENDEZVOUS_FAILED; break;
    default: return true; /* a state this build does not know: UNKNOWN */
    }
    r->relays = st.relays;
    r->relays_usable = st.relays_usable;
    r->relays_live = st.relays_live;
    r->advert_published = st.advert_published != 0;
#else
    (void)e;
#endif
    return true;
}

MdFipsRendezvousState md_fips_embed_wait_rendezvous(MdFipsEmbed *e, uint32_t timeout_ms,
                                                    MdFipsRendezvous *out) {
    MdFipsRendezvous r = {0};
    if (!e) { if (out) *out = r; return MD_FIPS_RENDEZVOUS_UNKNOWN; }
    uint64_t deadline = md_monotonic_ns() / 1000000u + timeout_ms;
    bool waiting = timeout_ms > 0;
    if (waiting) pthread_mutex_lock(&e->wait_mu);
    for (;;) {
        /* State first, then wait: the descriptor is level-triggered. */
        /* Still to come: a relay going live, or the advert being accepted. */
        bool pending = rendezvous_now(e, &r) &&
            (r.state == MD_FIPS_RENDEZVOUS_CONNECTING ||
             (r.state == MD_FIPS_RENDEZVOUS_UP && !r.advert_published));
        if (!pending) break;
        uint64_t now = md_monotonic_ns() / 1000000u;
        if (now >= deadline) break;
        uint64_t left = deadline - now;
        MdPollFd pfd = { .fd = (MdSocket)e->event_fd, .events = POLLIN };
        int ready = md_socket_poll(&pfd, 1, left > INT32_MAX ? INT32_MAX : (int)left);
        if ((ready < 0 && errno != EINTR) || (ready > 0 && !(pfd.revents & POLLIN))) {
            /* The wait itself broke (or the event channel closed): that is
             * not "still connecting". */
            MD_LOG_W("waiting on the embedded node's events failed");
            memset(&r, 0, sizeof(r));
            break;
        }
        if (ready > 0) drain_events(e);
    }
    if (waiting) pthread_mutex_unlock(&e->wait_mu);
    if (out) *out = r;
    return r.state;
}

MdStream *md_fips_embed_connect(MdFipsEmbed *e, const char *npub,
                                uint16_t port, uint32_t timeout_ms) {
    if (!e || !npub || !port) { errno = EINVAL; return NULL; }
    fips_socket_t fd = FIPS_INVALID_SOCKET;
    int r = fips_stream_connect(e->node, npub, port, timeout_ms, &fd);
    if (r) {
        MD_LOG_E("embedded FIPS connect to %.12s... port %u failed: %s", npub, port, strerror(r));
        errno = r;
        return NULL;
    }
    errno = 0;
    MdStream *s = md_stream_adopt((MdSocket)fd);
    if (!s && !errno) errno = ENOMEM;
    return s;
}

static MdSocket embed_accept(void *ctx, uint32_t timeout_ms, char *peer, size_t peer_len) {
    fips_socket_t fd = FIPS_INVALID_SOCKET;
    char npub[FIPS_NPUB_MAX] = "";
    int r = fips_stream_accept(ctx, timeout_ms, &fd, npub, NULL);
    if (r) { errno = r; return -1; }
    if (peer && peer_len) snprintf(peer, peer_len, "%s", npub);
    return (MdSocket)fd;
}

static void embed_listener_close(void *ctx) { fips_listener_close(ctx); }

MdStreamServer *md_fips_embed_listen(MdFipsEmbed *e, uint16_t port,
                                     const MdStreamTlsConfig *tls) {
    if (!e) { errno = EINVAL; return NULL; }
    fips_listener *listener = NULL;
    int r = fips_stream_listen(e->node, port, &listener);
    if (r) {
        MD_LOG_E("embedded FIPS listen on port %u failed: %s", port, strerror(r));
        errno = r;
        return NULL;
    }
    MdStreamAcceptor acceptor = { .accept = embed_accept, .close = embed_listener_close,
                                  .ctx = listener };
    errno = 0;
    MdStreamServer *srv = md_stream_server_create_acceptor(&acceptor,
                                                           fips_listener_port(listener), tls);
    if (!srv) {
        /* Out of memory, or the TLS certificate could not be set up (logged). */
        int saved = errno ? errno : EIO;
        fips_listener_close(listener);
        errno = saved;
    }
    return srv;
}

#endif /* MD_HAVE_FIPS_EMBED */

void md_fips_embed_stop(MdFipsEmbed *node) {
    md_fips_embed_stop_with_listener(node, NULL);
}

#if defined(MD_HAVE_FIPS_EMBED) && FIPS_NODE_ABI_VERSION >= 6 && !defined(_WIN32)

bool md_fips_embed_lan_supported(void) { return fips_node_abi_version() >= 6; }

MdFipsEmbed *md_fips_embed_lan_browser(void) {
    const MdFipsEmbedConfig config = { .yaml = "node: {rendezvous: {lan: {enabled: true}}}\n" };
    return start_node(&config, true, NULL, 0);
}

int md_fips_embed_lan_fd(MdFipsEmbed *browser) {
    return browser && browser->report_only ? browser->event_fd : -1;
}

static int lan_snapshot(MdFipsEmbed *e, MdFipsLanSnapshot *out) {
    fips_lan_snapshot snap;
    int r = fips_node_lan_snapshot(e->node, &snap);
    if (r) return r;
    if (snap.version != FIPS_LAN_SNAPSHOT_VERSION || snap.node_count > MD_FIPS_LAN_NODES) return EIO;
    for (size_t i = 0; i < snap.node_count; ++i) {
        if (snap.nodes[i].endpoint_count > MD_FIPS_LAN_ENDPOINTS ||
            !memchr(snap.nodes[i].npub, 0, sizeof(snap.nodes[i].npub)) ||
            strlen(snap.nodes[i].npub) >= MD_FIPS_EMBED_NPUB_MAX) return EIO;
    }
    *out = (MdFipsLanSnapshot){.generation = snap.generation, .count = snap.node_count};
    for (size_t i = 0; i < out->count; ++i) {
        const fips_lan_node *row = &snap.nodes[i];
        strcpy(out->nodes[i].npub, row->npub);
        out->nodes[i].count = row->endpoint_count;
        for (size_t j = 0; j < row->endpoint_count; ++j) {
            const fips_lan_endpoint *ep = &row->endpoints[j];
            MdFipsLanEndpoint *dst = &out->nodes[i].endpoints[j];
            memcpy(dst->address, ep->address, sizeof(dst->address));
            dst->port = ep->port;
            dst->scope_id = ep->scope_id;
            dst->address_len = ep->address_len;
        }
    }
    return 0;
}

int md_fips_embed_lan_read(MdFipsEmbed *browser, MdFipsLanSnapshot *out) {
    if (!browser || !browser->report_only || !out) return EINVAL;
    drain_events(browser); /* includes LAN_CHANGED and OVERFLOW; copy after draining */
    return lan_snapshot(browser, out);
}

/* The publication checked the arrival interface, but the local network may
 * have changed since it was copied. Require a current on-link unicast address. */
static bool lan_on_link(const MdFipsLanEndpoint *ep, const struct ifaddrs *ifs) {
    if (!ep->port || (ep->address_len != 4 && ep->address_len != 16)) return false;
    int family = ep->address_len == 4 ? AF_INET : AF_INET6;
    struct in6_addr v6;
    memcpy(&v6, ep->address, sizeof(v6));
    bool link_local = family == AF_INET6 && IN6_IS_ADDR_LINKLOCAL(&v6);
    if (family == AF_INET) {
        if (!ep->address[0] || ep->address[0] == 127 || ep->address[0] >= 224 || ep->scope_id) return false;
    } else if (IN6_IS_ADDR_UNSPECIFIED(&v6) || IN6_IS_ADDR_LOOPBACK(&v6) ||
               IN6_IS_ADDR_MULTICAST(&v6) || IN6_IS_ADDR_V4MAPPED(&v6) ||
               (link_local && !ep->scope_id)) return false;

    for (const struct ifaddrs *it = ifs; it; it = it->ifa_next) {
        if (!(it->ifa_flags & IFF_UP) || !(it->ifa_flags & IFF_MULTICAST) ||
            (it->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) || !it->ifa_addr ||
            !it->ifa_netmask || it->ifa_addr->sa_family != family ||
            it->ifa_netmask->sa_family != family ||
            (ep->scope_id && if_nametoindex(it->ifa_name) != ep->scope_id)) continue;
        const uint8_t *addr, *mask;
        if (family == AF_INET) {
            addr = (const uint8_t *)&((const struct sockaddr_in *)it->ifa_addr)->sin_addr;
            mask = (const uint8_t *)&((const struct sockaddr_in *)it->ifa_netmask)->sin_addr;
        } else {
            const struct in6_addr *local = &((const struct sockaddr_in6 *)it->ifa_addr)->sin6_addr;
            if (link_local) {
                if (IN6_IS_ADDR_LINKLOCAL(local)) return true;
                continue;
            }
            addr = local->s6_addr;
            mask = ((const struct sockaddr_in6 *)it->ifa_netmask)->sin6_addr.s6_addr;
        }
        unsigned prefix = 0, difference = 0, host_any = 0, host_missing = 0, host_bits = 0;
        for (size_t j = 0; j < ep->address_len; ++j) {
            unsigned host = 0xffu ^ mask[j];
            prefix |= mask[j];
            difference |= (addr[j] ^ ep->address[j]) & mask[j];
            host_any |= ep->address[j] & host;
            host_missing |= (0xffu ^ ep->address[j]) & host;
            host_bits += (unsigned)__builtin_popcount(host);
        }
        if (prefix && !difference && (family != AF_INET || host_bits <= 1 ||
                                      (host_any && host_missing))) return true;
    }
    return false;
}

int md_fips_embed_lan_dial(MdFipsEmbed *e, const char *npub, const MdFipsLanSnapshot *hints) {
    if (!md_fips_embed_lan_supported()) return ENOTSUP;
    if (!e || !npub || !*npub || strlen(npub) >= MD_FIPS_EMBED_NPUB_MAX || e->report_only) return EINVAL;
    MdFipsLanSnapshot current;
    if (!hints) {
        int r = lan_snapshot(e, &current);
        if (r) return r;
        hints = &current;
    }
    if (hints->count > MD_FIPS_LAN_NODES) return EINVAL;
    for (size_t i = 0; i < hints->count; ++i) {
        if (strncmp(npub, hints->nodes[i].npub, sizeof(hints->nodes[i].npub)) != 0) continue;
        if (hints->nodes[i].count > MD_FIPS_LAN_ENDPOINTS) return EINVAL;
        struct ifaddrs *ifs = NULL;
        if (getifaddrs(&ifs) != 0) return errno;
        int r = ENOENT;
        for (size_t j = 0; j < hints->nodes[i].count; ++j) {
            const MdFipsLanEndpoint *ep = &hints->nodes[i].endpoints[j];
            if (!lan_on_link(ep, ifs)) continue;
            char ip[INET6_ADDRSTRLEN], target[80];
            if (!inet_ntop(ep->address_len == 4 ? AF_INET : AF_INET6, ep->address, ip, sizeof(ip))) continue;
            if (ep->address_len == 4) snprintf(target, sizeof(target), "%s:%u", ip, ep->port);
            else if (ep->scope_id) snprintf(target, sizeof(target), "[%s%%%u]:%u", ip, ep->scope_id, ep->port);
            else snprintf(target, sizeof(target), "[%s]:%u", ip, ep->port);
            r = fips_node_peer_connect(e->node, npub, "udp", target, 0, NULL);
            if (!r || r == ENETDOWN || r == ECANCELED || r == EPERM) break;
        }
        freeifaddrs(ifs);
        return r;
    }
    return ENOENT;
}

#else
bool md_fips_embed_lan_supported(void) { return false; }
MdFipsEmbed *md_fips_embed_lan_browser(void) { errno = ENOTSUP; return NULL; }
int md_fips_embed_lan_fd(MdFipsEmbed *browser) { (void)browser; return -1; }
int md_fips_embed_lan_read(MdFipsEmbed *browser, MdFipsLanSnapshot *out) {
    (void)browser; (void)out; return ENOTSUP;
}
int md_fips_embed_lan_dial(MdFipsEmbed *e, const char *npub, const MdFipsLanSnapshot *hints) {
    (void)e; (void)npub; (void)hints; return ENOTSUP;
}
#endif
