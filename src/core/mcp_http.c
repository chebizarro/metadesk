#include "win_private.h"
/*
 * metadesk — mcp_http.c
 * Minimal HTTP/1.1 + SSE transport for MCP server.
 *
 * Handles three endpoints:
 *   POST /mcp — receives JSON-RPC, returns JSON-RPC response
 *   GET  /mcp — establishes SSE stream for notifications
 *   GET  /healthz — transport liveness only (no SSE slot, no credential)
 *
 * Concurrent: each accepted connection is handled by a go()
 * goroutine so POST processing doesn't block the accept loop.
 * Thread-local storage routes responses to the correct request.
 * SSE client capacity is configurable.
 */
#include "mcp_http.h"
#include "session.h"
#define MD_LOG_TAG "mcp-http"
#include "log.h"
#include <fcntl.h>
#include "io_util.h"
#include "md_socket.h"
#include "md_compat.h"
#include <cjson/cJSON.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <go.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <ctype.h>
#include <openssl/sha.h>
#include <openssl/crypto.h>
#include <nostr-event.h>
#include <nostr/nip98/nip98.h>
#include <nostr/nip19/nip19.h>

#define DEFAULT_MAX_SSE_CLIENTS 4
/* 1 MB max request body — the protocol-level limit shared with stdio */
#define MAX_REQUEST_SIZE        MD_MCP_MAX_MESSAGE_SIZE
#define READ_BUF_SIZE     4096
/* Bound how long a connection handler can block on reads — without it
 * an idle client parks a handler goroutine forever and wedges destroy. */
/* Total request-read budget < 5 s SIGTERM target < 30 s container grace.
 * An absolute deadline, not a per-read timeout, also bounds slow trickles. */
#define CLIENT_READ_TIMEOUT_SEC 2
#define AUTH_REPLAY_CAPACITY 1024
#define AUTH_MAX_NPUBS 1024
#define AUTH_MAX_URLS 32

typedef struct {
    char id[65];
    int64_t expires_ms;
} AuthReplay;

/* ── Server struct ───────────────────────────────────────────── */

typedef struct {
    MdSocket fd;
    bool active; /* holds desktop lease; UNKNOWN live grants do not */
    bool ready; /* false while the handler owns the header write */
    size_t sent;
    bool failed;
    /* Admitted only by the live authorizer: recheck before each broadcast.
     * While that source cannot answer (MD_MCP_GRANT_UNKNOWN) the stream is
     * held: kept open and sent nothing (md-554). */
    bool live_auth;
    bool revoked;
    bool target;    /* receives the frame being delivered */
    uint64_t visible_tools; /* last known live tool set */
    char pubkey[65];
} SseClient;

/* Who a request authenticated as; pubkey is empty for bearer/open access.
 * caps is that principal's effective grant for this request only. */
typedef struct {
    bool live_auth;
    MdMcpProvenance provenance;
    char pubkey[65];
    uint32_t caps;
} AuthResult;

struct MdMcpHttp {
    MdMcpServer    *mcp_server;
    MdSocket             listen_fd;
    uint16_t        port;
    atomic_bool     shutdown;
    atomic_bool     fenced;

    /* SSE client file descriptors */
    SseClient      *sse_clients;
    int             sse_count;
    int             sse_max_clients;
    int             sse_write_timeout_ms;
    int             sse_sndbuf;
    pthread_mutex_t sse_mu;
    size_t desktop_posts; /* in-flight authorised dispatches, under sse_mu */
    uint64_t desktop_grants; /* grant-change generation, under sse_mu */
    MdDesktopAccess *desktop;

    char           *token;
    char          **public_urls;
    size_t          public_url_count;
    char          (*allowed_keys)[65];
    size_t          allowed_key_count;
    uint32_t      (*grant)(const char *pubkey_hex, void *userdata);
    void           *grant_ud;
    /* Registered grant change feed (md-ht7); NULL when not watching. */
    int           (*grant_watch)(void *userdata, void (*fn)(void *), void *fn_ud);
    AuthReplay      replay[AUTH_REPLAY_CAPACITY];
    pthread_mutex_t auth_mu;

    /* Tracks in-flight handler goroutines for graceful shutdown */
    GoWaitGroup     handler_wg;
};

/* The handler owns the socket through EOF. Removing a stream wakes that
 * handler without closing (and potentially recycling) a descriptor under it. */
/* In-flight POSTs and open authorised streams hold the lease; a finished
 * POST leaves it held for the idle grace, so a burst toggles it once. */
static void desktop_hold_locked(MdMcpHttp *h, MdDesktopHold event)
{
    if (!h->desktop) return;
    bool busy = h->desktop_posts != 0;
    for (int i = 0; !busy && i < h->sse_count; ++i)
        busy = h->sse_clients[i].active;
    md_desktop_access_hold(h->desktop, busy, event, md_now_ms());
}

static void desktop_sync_locked(MdMcpHttp *h)
{
    desktop_hold_locked(h, MD_DESKTOP_HOLD_SYNC);
}

/* The grace is a deadline on the accept loop's own wait, not a thread: end
 * a due grace and bound the next wait by what remains of a pending one. */
static int desktop_grace_wait(MdMcpHttp *h, int wait_ms)
{
    if (!h->desktop) return wait_ms;
    pthread_mutex_lock(&h->sse_mu);
    int64_t left = md_desktop_access_grace_left(h->desktop, md_now_ms());
    if (left == 0) desktop_sync_locked(h);
    pthread_mutex_unlock(&h->sse_mu);
    return left > 0 && left < wait_ms ? (int)left : wait_ms;
}

static void sse_remove_locked(MdMcpHttp *h, int i)
{
    SseClient *client = &h->sse_clients[i];
    if (client->ready && client->live_auth) {
        bool another = false;
        for (int j = 0; j < h->sse_count; ++j) {
            const SseClient *peer = &h->sse_clients[j];
            if (j != i && peer->ready && peer->live_auth &&
                !strcmp(peer->pubkey, client->pubkey)) { another = true; break; }
        }
        if (!another) {
            MdMcpCaller caller = {.context = md_mcp_server_context(h->mcp_server),
                .provenance = MD_MCP_LIVE_NIP98};
            memcpy(caller.pubkey, client->pubkey, sizeof(caller.pubkey));
            md_mcp_caller_revoke_resources(&caller);
            MD_LOG_I("live MCP notification principal disconnected");
        }
    }
    md_socket_shutdown(client->fd, SHUT_RDWR);
    *client = h->sse_clients[--h->sse_count];
}

MdDesktopAccessStatus md_mcp_http_desktop_status(MdMcpHttp *h)
{
    if (!h) return (MdDesktopAccessStatus){0};
    pthread_mutex_lock(&h->sse_mu);
    MdDesktopAccessStatus status = h->desktop ? h->desktop->status : (MdDesktopAccessStatus){0};
    pthread_mutex_unlock(&h->sse_mu);
    return status;
}

/* ── Per-request response capture ─────────────────────────────
 * A POST's response is captured through a per-request sink passed to
 * md_mcp_server_handle_message_with_sink(). A request may write more
 * than once (a response plus an immediate notification), so capture
 * all writes and return a JSON array when multiple are emitted. */
typedef struct {
    char  **items;
    size_t  count;
    size_t  cap;
    bool    failed;
} HttpResponseCapture;

static int capture_append(HttpResponseCapture *cap, const char *json, size_t len)
{
    if (!cap)
        return 0;

    if (cap->count == cap->cap) {
        size_t new_cap = cap->cap ? cap->cap * 2 : 4;
        char **new_items = realloc(cap->items, new_cap * sizeof(*new_items));
        if (!new_items) {
            cap->failed = true;
            return -1;
        }
        cap->items = new_items;
        cap->cap = new_cap;
    }

    cap->items[cap->count] = strndup(json, len);
    if (!cap->items[cap->count]) {
        cap->failed = true;
        return -1;
    }
    cap->count++;
    return 0;
}

static char *capture_take_body(HttpResponseCapture *cap)
{
    if (!cap || cap->count == 0)
        return NULL;

    if (cap->count == 1) {
        char *body = cap->items[0];
        cap->items[0] = NULL;
        return body;
    }

    /* Multiple messages: return a JSON array (cJSON, not pointer
     * arithmetic — one off-by-one here is a heap overflow). */
    cJSON *arr = cJSON_CreateArray();
    if (!arr)
        return NULL;

    for (size_t i = 0; i < cap->count; i++) {
        cJSON *item = cJSON_Parse(cap->items[i]);
        if (!item) {
            cJSON_Delete(arr);
            cap->failed = true;
            return NULL;
        }
        cJSON_AddItemToArray(arr, item);
    }

    char *body = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return body;
}

static void capture_free(HttpResponseCapture *cap)
{
    if (!cap) return;
    for (size_t i = 0; i < cap->count; i++)
        free(cap->items[i]);
    free(cap->items);
    memset(cap, 0, sizeof(*cap));
}

/* Per-request response sink used by the POST handler. */
static int http_capture_write(const char *json, size_t len, void *userdata)
{
    return capture_append((HttpResponseCapture *)userdata, json, len);
}

/* Server write_fn — the out-of-band notification channel only.
 * Request responses never pass through here (they use the per-request
 * capture sink), so everything on this channel is a server-initiated
 * notification for SSE subscribers. */
int md_mcp_http_write(const char *json, size_t len, void *userdata)
{
    MdMcpHttp *h = (MdMcpHttp *)userdata;
    if (!h || !json) return -1;

    if (md_mcp_http_send_sse(h, "message", json, len) < 0)
        return -1;
    return 0;
}

/* ── HTTP response helpers ───────────────────────────────────── */

static void send_http_response(MdMcpHttp *h, MdSocket fd, int status, const char *status_text,
                               const char *content_type,
                               const char *body, size_t body_len, const MdMcpReply *guard)
{
    char header[512];
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, status_text, content_type, body_len);

    int64_t deadline = md_now_ms() + h->sse_write_timeout_ms;
    if (hlen <= 0 || (size_t)hlen >= sizeof(header) ||
        md_fd_write_deadline(fd, header, (size_t)hlen, deadline, true, NULL) < 0)
        return;
    /* A blocked header must not extend authorization or outrun the host's
     * publication fence. After headers we can only close, not change status. */
    if (body && body_len > 0 && (!guard || md_mcp_reply_can_deliver(guard)) &&
        (status != 200 || (!atomic_load(&h->fenced) && !atomic_load(&h->shutdown))) &&
        md_fd_write_deadline(fd, body, body_len, deadline, true, NULL) == 0)
        md_mcp_reply_delivered(guard);
    /* The handler always closes the fd, including on timeout/partial reply. */
}

/* Plain-text error/short response — length computed, never hand-counted. */
static void send_http_text(MdMcpHttp *h, MdSocket fd, int status, const char *status_text,
                           const char *msg)
{
    send_http_response(h, fd, status, status_text, "text/plain",
                       msg, strlen(msg), NULL);
}

static int send_sse_headers(MdSocket fd, int64_t deadline)
{
    const char *headers =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";
    return md_fd_write_deadline(fd, headers, strlen(headers), deadline, true, NULL);
}

/* ── Parse minimal HTTP request ──────────────────────────────── */

typedef struct {
    char method[8];          /* GET or POST */
    char path[64];
    char *body;              /* heap-allocated body for POST */
    size_t body_len;
    size_t content_length;
    char content_type[128];  /* Content-Type header */
    char host[320];
    char authorization[4096]; /* signed NIP-98 events are typically ~1 KB */
    bool origin;
    bool bad_host;
    bool bad_auth;
} HttpRequest;

/* Parse a strict HTTP authority. DNS names are case-insensitive; IP literals
 * are rendered canonically. No userinfo, percent escapes, or ambiguous ports. */
static bool parse_authority(const char *text, char host[256], unsigned *port)
{
    size_t len = strlen(text);
    if (!len || len >= 320) return false;
    const char *end = text + len, *p = NULL;
    if (*text == '[') {
        const char *bracket = strchr(text, ']');
        if (!bracket || bracket - text >= 128) return false;
        char ip[128];
        memcpy(ip, text + 1, (size_t)(bracket - text - 1));
        ip[bracket - text - 1] = 0;
        struct in6_addr addr;
        if (inet_pton(AF_INET6, ip, &addr) != 1 ||
            !inet_ntop(AF_INET6, &addr, host, 256)) return false;
        p = bracket + 1;
    } else {
        p = strchr(text, ':');
        if (!p) p = end;
        size_t n = (size_t)(p - text);
        if (!n || n >= 256) return false;
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)text[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '.')) return false;
            host[i] = (char)tolower(c);
        }
        host[n] = 0;
    }
    *port = 0;
    if (p == end) return true;
    if (*p++ != ':' || p == end) return false;
    unsigned value = 0;
    for (; p < end; p++) {
        if (*p < '0' || *p > '9') return false;
        value = value * 10 + (unsigned)(*p - '0');
        if (value > 65535) return false;
    }
    if (!value) return false;
    *port = value;
    return true;
}

static bool loopback_host(const char *host)
{
    if (strcmp(host, "localhost") == 0) return true;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1)
        return (ntohl(v4.s_addr) >> 24) == 127;
    struct in6_addr v6;
    if (inet_pton(AF_INET6, host, &v6) != 1) return false;
    return IN6_IS_ADDR_LOOPBACK(&v6) ||
        (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127);
}

static bool url_authority(const char *url, char host[256], unsigned *port)
{
    unsigned default_port;
    const char *start;
    if (strncmp(url, "http://", 7) == 0) {
        start = url + 7;
        default_port = 80;
    } else if (strncmp(url, "https://", 8) == 0) {
        start = url + 8;
        default_port = 443;
    } else return false;
    const char *path = strchr(start, '/');
    if (!path || strcmp(path, "/mcp") != 0 || path - start >= 320) return false;
    char authority[320];
    memcpy(authority, start, (size_t)(path - start));
    authority[path - start] = 0;
    if (!parse_authority(authority, host, port)) return false;
    if (!*port) *port = default_port;
    return true;
}

static bool host_allowed(MdMcpHttp *h, const HttpRequest *req)
{
    char host[256];
    unsigned port;
    if (req->bad_host || !parse_authority(req->host, host, &port)) return false;
    if (loopback_host(host)) return true;
    for (size_t i = 0; i < h->public_url_count; i++) {
        char public_host[256];
        unsigned public_port;
        if (url_authority(h->public_urls[i], public_host, &public_port) &&
            strcmp(host, public_host) == 0 &&
            (port ? port : (strncmp(h->public_urls[i], "https://", 8) == 0 ? 443u : 80u))
                == public_port) return true;
    }
    return false;
}

static void auth_free(MdMcpHttp *h)
{
    if (h->token) { OPENSSL_cleanse(h->token, strlen(h->token)); free(h->token); }
    for (size_t i = 0; i < h->public_url_count; i++) free(h->public_urls[i]);
    free(h->public_urls);
    free(h->allowed_keys);
}

static bool add_npub(MdMcpHttp *h, const char *npub)
{
    unsigned char pk[32];
    if (!npub || nostr_nip19_decode_npub(npub, pk) != 0 ||
        h->allowed_key_count == AUTH_MAX_NPUBS) return false;
    char (*keys)[65] = realloc(h->allowed_keys,
                              (h->allowed_key_count + 1) * sizeof(*keys));
    if (!keys) return false;
    h->allowed_keys = keys;
    char *hex = keys[h->allowed_key_count++];
    for (size_t i = 0; i < sizeof(pk); i++) snprintf(hex + 2*i, 3, "%02x", pk[i]);
    return true;
}

static bool nip98_enabled(const MdMcpHttp *h)
{
    return h->allowed_key_count || h->grant;
}

static bool auth_init(MdMcpHttp *h, const MdMcpHttpConfig *cfg)
{
    if (cfg->public_url_count > AUTH_MAX_URLS ||
        (cfg->public_url_count && !cfg->public_urls) ||
        cfg->allow_npub_count > AUTH_MAX_NPUBS ||
        (cfg->allow_npub_count && !cfg->allow_npubs)) return false;
    if (cfg->token_file) {
        char token[4096] = {0};
        ssize_t n = -1;
#ifdef _WIN32
        unsigned char *bytes = NULL; size_t size = 0;
        if (!md_win_read_path(cfg->token_file, &bytes, &size, 4079)) {
            MD_LOG_E("MCP bearer file must be a current-user-owned regular file in a private directory, with no DACL grants to other SIDs, reparse points or hardlinks");
            return false;
        }
        memcpy(token, bytes, size); n = (ssize_t)size;
        OPENSSL_cleanse(bytes, size); free(bytes);
#else
        int fd = open(cfg->token_file, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
            st.st_nlink == 1 && (st.st_mode & 07777) == 0600 && st.st_size > 0 && st.st_size < 4080)
            n = read(fd, token, sizeof(token) - 1);
        close(fd);
        if (n <= 0 || n != st.st_size) {
            OPENSSL_cleanse(token, sizeof(token)); return false;
        }
#endif
        if (token[n-1] == '\n') n--;
        if (n && token[n-1] == '\r') n--;
        token[n] = 0;
        if (!n) { OPENSSL_cleanse(token, sizeof(token)); return false; }
        for (ssize_t i = 0; i < n; i++)
            if (!token[i] || (!isalnum((unsigned char)token[i]) && !strchr("-._~+/=", token[i]))) {
                OPENSSL_cleanse(token, sizeof(token));
                return false;
            }
        h->token = strdup(token);
        OPENSSL_cleanse(token, sizeof(token));
        if (!h->token) return false;
    }
    h->public_urls = calloc(cfg->public_url_count + 1, sizeof(char *));
    if (!h->public_urls) return false;
    for (size_t i = 0; i < cfg->public_url_count; i++) {
        char host[256];
        unsigned port;
        if (!cfg->public_urls[i] || !url_authority(cfg->public_urls[i], host, &port)) return false;
        char *url = strdup(cfg->public_urls[i]);
        if (!url) return false;
        h->public_urls[h->public_url_count++] = url;
    }
    for (size_t i = 0; i < cfg->allow_npub_count; i++)
        if (!add_npub(h, cfg->allow_npubs[i])) return false;
    if (cfg->allow_file) {
        FILE *file = fopen(cfg->allow_file, "r");
        if (!file) return false;
        char line[256];
        bool valid = true;
        while (fgets(line, sizeof(line), file)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            char *end = p + strlen(p);
            while (end > p && isspace((unsigned char)end[-1])) *--end = 0;
            if (*p && *p != '#' && !add_npub(h, p)) { valid = false; break; }
        }
        if (ferror(file)) valid = false;
        fclose(file);
        /* An explicitly configured but empty allowlist is an error, not
         * a silent fallback to unauthenticated loopback service. */
        if (!valid || !h->allowed_key_count) return false;
    }
    h->grant = cfg->nip98_grant;
    h->grant_ud = cfg->nip98_grant_userdata;
    if (!h->token && !nip98_enabled(h)) {
        if (cfg->bind_addr && !loopback_host(cfg->bind_addr)) {
            MD_LOG_E("non-loopback MCP HTTP bind requires credentials");
            return false;
        }
        MD_LOG_W("MCP HTTP has no credential: loopback clients are unauthenticated");
    }
    return true;
}

static bool signed_url_allowed(MdMcpHttp *h, const char *url)
{
    if (!url) return false;
    for (size_t i = 0; i < h->public_url_count; i++)
        if (strcmp(url, h->public_urls[i]) == 0) return true;
    const char *forms[] = {"127.0.0.1", "localhost", "[::1]"};
    char expected[96];
    for (size_t i = 0; i < sizeof(forms)/sizeof(forms[0]); i++) {
        snprintf(expected, sizeof(expected), "http://%s:%u/mcp", forms[i], h->port);
        if (strcmp(url, expected) == 0) return true;
        if (h->port == 80) {
            snprintf(expected, sizeof(expected), "http://%s/mcp", forms[i]);
            if (strcmp(url, expected) == 0) return true;
        }
    }
    return false;
}

/* The live source's current answer for pk: a grant including agent, 0
 * (denied), or MD_MCP_GRANT_UNKNOWN (it cannot answer now). */
static uint32_t live_grant(MdMcpHttp *h, const char *pk)
{
    uint32_t caps = h->grant ? h->grant(pk, h->grant_ud) : 0;
    if (caps & MD_MCP_GRANT_UNKNOWN) return MD_MCP_GRANT_UNKNOWN;
    return (caps & MD_CAP_AGENT) ? caps : 0;
}

static bool authenticate(MdMcpHttp *h, const HttpRequest *req, AuthResult *who)
{
    *who = (AuthResult){0};
    if (req->bad_auth) return false;
    /* Operator-configured credentials (no credential on loopback, the bearer
     * token, the static npub set) carry no grant vocabulary: full caps,
     * still subject to host policy (--no-input, input readiness). */
    who->caps = MD_MCP_CALLER_ALL_CAPS;
    if (!h->token && !nip98_enabled(h)) return true;
    if (h->token && strncasecmp(req->authorization, "Bearer ", 7) == 0) {
        who->provenance = MD_MCP_BEARER;
        const char *token = req->authorization + 7;
        return strlen(token) == strlen(h->token) &&
            CRYPTO_memcmp(token, h->token, strlen(h->token)) == 0;
    }
    who->caps = 0;
    if (!nip98_enabled(h)) return false;
    NostrEvent *event = NULL;
    if (nostr_nip98_parse_auth_header(req->authorization, &event) != NOSTR_NIP98_OK)
        return false;
    const char *url = nostr_nip98_get_url(event);
    bool ok = signed_url_allowed(h, url);
    char payload_hex[65];
    NostrNip98ValidateOptions opts = {0};
    if (strcmp(req->method, "POST") == 0) {
        unsigned char hash[SHA256_DIGEST_LENGTH];
        SHA256((const unsigned char *)(req->body ? req->body : ""), req->body_len, hash);
        for (size_t i = 0; i < sizeof(hash); i++) snprintf(payload_hex + 2*i, 3, "%02x", hash[i]);
        opts.expected_payload_hash = payload_hex;
    }
    if (ok) ok = nostr_nip98_validate_auth_event(event, url, req->method, &opts) == NOSTR_NIP98_OK;
    const char *pk = nostr_event_get_pubkey(event);
    /* Union of sources: the static set first (offline, never changes), then
     * the live authorizer, which fails closed (0 or UNKNOWN) until its
     * history is ready. */
    bool allowed = false;
    for (size_t i = 0; ok && pk && i < h->allowed_key_count; i++)
        if (strcmp(pk, h->allowed_keys[i]) == 0) { allowed = true; break; }
    if (allowed) {
        who->caps = MD_MCP_CALLER_ALL_CAPS;
        who->provenance = MD_MCP_STATIC_NPUB;
    }
    if (ok && pk && !allowed) {
        uint32_t caps = live_grant(h, pk);
        if (caps && caps != MD_MCP_GRANT_UNKNOWN) {
            who->caps = caps;
            allowed = true;
            who->live_auth = true;
            who->provenance = MD_MCP_LIVE_NIP98;
        }
    }
    ok = ok && allowed;
    if (ok) snprintf(who->pubkey, sizeof(who->pubkey), "%s", pk);
    if (ok) {
        char *id = nostr_event_get_id(event);
        if (!id) { nostr_event_free(event); return false; }
        int64_t now = md_now_ms();
        int slot = -1;
        pthread_mutex_lock(&h->auth_mu);
        for (int i = 0; i < AUTH_REPLAY_CAPACITY; i++) {
            if (h->replay[i].expires_ms > now) {
                if (strcmp(h->replay[i].id, id) == 0) { ok = false; break; }
            } else slot = i;
        }
        /* Never evict a live id: exhaustion must fail closed. */
        if (ok && slot >= 0) {
            snprintf(h->replay[slot].id, sizeof(h->replay[slot].id), "%s", id);
            h->replay[slot].expires_ms = now + 2 * NOSTR_NIP98_DEFAULT_TIME_WINDOW * 1000 + 1;
        } else ok = false;
        pthread_mutex_unlock(&h->auth_mu);
        free(id);
    }
    nostr_event_free(event);
    return ok;
}

static bool is_json_content_type(const char *content_type)
{
    if (!content_type || !*content_type)
        return false;

    while (*content_type == ' ' || *content_type == '\t')
        content_type++;

    const char *json_type = "application/json";
    size_t json_type_len = strlen(json_type);
    if (strncasecmp(content_type, json_type, json_type_len) != 0)
        return false;

    content_type += json_type_len;
    while (*content_type == ' ' || *content_type == '\t')
        content_type++;

    return *content_type == '\0' || *content_type == ';';
}

static int parse_content_length(const char *header_start, const char *headers_end,
                                size_t *content_length)
{
    *content_length = 0;

    const char *cl = NULL;
    for (const char *p = header_start; p < headers_end; ) {
        const char *end = strstr(p, "\r\n");
        if (!end || end > headers_end) return -1;
        if (strncasecmp(p, "Transfer-Encoding:", 18) == 0) return -1;
        if (strncasecmp(p, "Content-Length:", 15) == 0) {
            if (cl) return -1;
            cl = p;
        }
        p = end + 2;
    }
    if (!cl) return 0;

    cl += 15;
    while (cl < headers_end && (*cl == ' ' || *cl == '\t'))
        cl++;
    if (cl >= headers_end || *cl < '0' || *cl > '9')
        return -1;

    errno = 0;
    char *endptr = NULL;
    long val = strtol(cl, &endptr, 10);
    if (errno == ERANGE || val < 0 || !endptr)
        return -1;

    const char *p = endptr;
    while (p < headers_end && (*p == ' ' || *p == '\t'))
        p++;
    if (p < headers_end && *p != '\r' && *p != '\n')
        return -1;

    *content_length = (size_t)val;
    return 0;
}

static int parse_http_request(const char *buf, size_t buf_len, HttpRequest *req)
{
    memset(req, 0, sizeof(*req));

    /* Parse request line */
    const char *end = strstr(buf, "\r\n");
    if (!end) return -1;

    char version[16];
    int consumed = 0;
    if (sscanf(buf, "%7s %63s %15s%n", req->method, req->path, version, &consumed) != 3 ||
        buf + consumed != end || strcmp(version, "HTTP/1.1") != 0)
        return -1;

    /* Parse headers */
    const char *header_start = end + 2;
    const char *headers_end = strstr(buf, "\r\n\r\n");
    if (!headers_end) return -1;
    const char *body_start = headers_end + 4;

    /* Find Content-Length */
    if (parse_content_length(header_start, headers_end,
                             &req->content_length) < 0)
        return -1;

    /* Header names must match whole lines, not substrings (e.g. X-Host).
     * Reject folding and ambiguous duplicates instead of guessing. */
    bool host_seen = false, auth_seen = false, type_seen = false;
    for (const char *p = header_start; p < headers_end; ) {
        const char *line_end = strstr(p, "\r\n");
        const char *colon = memchr(p, ':', (size_t)(line_end - p));
        if (!colon || colon == p) return -1;
        for (const char *q = p; q < colon; q++)
            if (!isalnum((unsigned char)*q) && !strchr("!#$%&'*+-.^_`|~", *q)) return -1;
        const char *value = colon + 1, *value_end = line_end;
        while (value < value_end && (*value == ' ' || *value == '\t')) value++;
        while (value_end > value && (value_end[-1] == ' ' || value_end[-1] == '\t')) value_end--;
        for (const char *q = value; q < value_end; q++)
            if ((unsigned char)*q < 32 || (unsigned char)*q == 127) return -1;
        size_t key_len = (size_t)(colon - p), len = (size_t)(value_end - value);
        char *dest = NULL;
        size_t cap = 0;
        if (key_len == 6 && strncasecmp(p, "Origin", 6) == 0) req->origin = true;
        if (key_len == 4 && strncasecmp(p, "Host", 4) == 0) {
            req->bad_host |= host_seen || len >= sizeof(req->host);
            host_seen = true;
            dest = req->host; cap = sizeof(req->host);
        } else if (key_len == 13 && strncasecmp(p, "Authorization", 13) == 0) {
            req->bad_auth |= auth_seen || len >= sizeof(req->authorization);
            auth_seen = true;
            dest = req->authorization; cap = sizeof(req->authorization);
        } else if (key_len == 12 && strncasecmp(p, "Content-Type", 12) == 0) {
            if (type_seen || len >= sizeof(req->content_type)) return -1;
            type_seen = true;
            dest = req->content_type; cap = sizeof(req->content_type);
        }
        if (dest && len < cap) { memcpy(dest, value, len); dest[len] = 0; }
        p = line_end + 2;
    }

    /* Extract body */
    size_t available = buf_len - (size_t)(body_start - buf);
    if (available < req->content_length) return -1;
    if (req->content_length > 0) {
        req->body = malloc(req->content_length + 1);
        if (!req->body) return -1;
        memcpy(req->body, body_start, req->content_length);
        req->body[req->content_length] = 0;
        req->body_len = req->content_length;
    }

    return 0;
}

/* ── Handle a client connection ──────────────────────────────── */

static void sse_regrant_locked(MdMcpHttp *h, MdSocket only_fd);
static void sse_evict_held_locked(MdMcpHttp *h);

static uint64_t live_visible_tools(MdMcpHttp *h, const char *pubkey, uint32_t caps)
{
    MdMcpCaller caller = { .context = md_mcp_server_context(h->mcp_server),
        .provenance = MD_MCP_LIVE_NIP98, .caps = caps };
    memcpy(caller.pubkey, pubkey, sizeof(caller.pubkey));
    md_mcp_caller_refresh(&caller);
    return md_mcp_server_visible_tools(h->mcp_server, &caller);
}

static void handle_client(MdMcpHttp *h, MdSocket client_fd)
{
    /* Bound read waits so idle connections cannot park a handler */
#ifdef _WIN32
    /* Winsock lacks per-call MSG_DONTWAIT. This handler owns the socket;
     * configure it before reads or deadline-bounded response writes. */
    if (md_socket_nonblocking(client_fd, true) != 0) {
        md_socket_close(client_fd);
        return;
    }
#endif
    if (md_socket_timeout(client_fd, SO_RCVTIMEO, CLIENT_READ_TIMEOUT_SEC * 1000) < 0 ||
        md_socket_timeout(client_fd, SO_SNDTIMEO, h->sse_write_timeout_ms) < 0) {
        md_socket_close(client_fd);
        return;
    }

    /* Heap-allocate the request buffer to handle larger payloads */
    size_t buf_cap = READ_BUF_SIZE * 4;
    char *buf = malloc(buf_cap);
    if (!buf) {
        md_socket_close(client_fd);
        return;
    }
    size_t total = 0;
    buf[0] = 0;
    int64_t read_deadline = md_now_ms() + CLIENT_READ_TIMEOUT_SEC * 1000;

    /* Read the full request — headers + body */
    while (total < buf_cap - 1) {
        int64_t remaining = read_deadline - md_now_ms();
        if (remaining <= 0 || atomic_load(&h->shutdown)) break;
        MdPollFd pfd = { .fd = client_fd, .events = POLLIN };
        int ready = md_socket_poll(&pfd, 1, (int)remaining);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        ssize_t n = md_socket_recv(client_fd, buf + total, buf_cap - 1 - total,
#ifdef _WIN32
            0
#else
            MSG_DONTWAIT
#endif
        );
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';

        /* Check if we have complete headers */
        char *body_start = strstr(buf, "\r\n\r\n");
        if (body_start) {
            /* Check Content-Length and enforce limit */
            size_t content_len = 0;
            if (parse_content_length(buf, body_start, &content_len) < 0) {
                send_http_text(h, client_fd, 400, "Bad Request",
                               "Invalid Content-Length\n");
                free(buf);
                md_socket_close(client_fd);
                return;
            }

            /* Reject oversized requests */
            if (content_len > MAX_REQUEST_SIZE) {
                send_http_text(h, client_fd, 413, "Content Too Large",
                               "Request body too large\n");
                free(buf);
                md_socket_close(client_fd);
                return;
            }

            /* Grow buffer if needed for the body */
            size_t headers_end = (size_t)(body_start + 4 - buf);
            size_t needed = headers_end + content_len + 1;
            if (needed > buf_cap) {
                buf_cap = needed;
                char *new_buf = realloc(buf, buf_cap);
                if (!new_buf) {
                    free(buf);
                    md_socket_close(client_fd);
                    return;
                }
                buf = new_buf;
            }

            if (total >= headers_end + content_len)
                break;  /* Have full request */
        }
    }

    HttpRequest req;
    if (parse_http_request(buf, total, &req) != 0) {
        send_http_text(h, client_fd, 400, "Bad Request", "Bad request\n");
        free(buf);
        md_socket_close(client_fd);
        return;
    }
    free(buf);

    if (req.origin || !host_allowed(h, &req)) {
        send_http_text(h, client_fd, 403, "Forbidden", "Forbidden\n");
        free(req.body);
        md_socket_close(client_fd);
        return;
    }
    if (strcmp(req.path, "/healthz") == 0 && strcmp(req.method, "GET") == 0) {
        bool stopping = atomic_load(&h->fenced) || atomic_load(&h->shutdown);
        send_http_text(h, client_fd, stopping ? 503 : 200,
                       stopping ? "Service Unavailable" : "OK", stopping ? "stopping\n" : "ok\n");
        free(req.body);
        md_socket_close(client_fd);
        return;
    }
    AuthResult who = {0};
    if (strcmp(req.path, "/mcp") == 0 &&
        (strcmp(req.method, "POST") == 0 || strcmp(req.method, "GET") == 0) &&
        !authenticate(h, &req, &who)) {
        send_http_text(h, client_fd, 401, "Unauthorized", "Unauthorized\n");
        free(req.body);
        md_socket_close(client_fd);
        return;
    }

    /* All POSTs must carry JSON-RPC as application/json. */
    if (strcmp(req.method, "POST") == 0 &&
        !is_json_content_type(req.content_type)) {
        send_http_text(h, client_fd, 415, "Unsupported Media Type",
                       "Unsupported media type\n");
        free(req.body);
        md_socket_close(client_fd);
        return;
    }

    /* Route by method + path */
    if (strcmp(req.path, "/mcp") == 0 && strcmp(req.method, "POST") == 0) {
        /* JSON-RPC request */
        if (!req.body || req.body_len == 0) {
            send_http_text(h, client_fd, 400, "Bad Request", "Empty body\n");
        } else {
            /* Dispatch to MCP server with a per-request capture sink —
             * this request's response(s) come back through it. */
            HttpResponseCapture capture = {0};
            pthread_mutex_lock(&h->sse_mu);
            uint64_t grants = h->desktop_grants;
            bool admitted = !atomic_load(&h->fenced) && !atomic_load(&h->shutdown) &&
                (who.caps & MD_CAP_AGENT);
            if (admitted) {
                h->desktop_posts++;
                desktop_sync_locked(h);
            }
            pthread_mutex_unlock(&h->sse_mu);
            if (!admitted) {
                send_http_text(h, client_fd, 503, "Service Unavailable", "MCP stopping\n");
                free(req.body);
                md_socket_close(client_fd);
                return;
            }
            MdMcpCaller caller = { .provenance = who.provenance, .caps = who.caps };
            memcpy(caller.pubkey, who.pubkey, sizeof(caller.pubkey));
            MdMcpReply reply = {0};
            md_mcp_server_handle_caller(h->mcp_server, req.body, req.body_len,
                                        http_capture_write, &capture, caller, &reply);
            if (reply.prefix) md_mcp_reply_complete(&reply);
            pthread_mutex_lock(&h->sse_mu);
            h->desktop_posts--;
            /* Shutdown ended the grace, and a grant change during dispatch
             * may have revoked this caller: neither completion restarts it.
             * Only shutdown also drops grace a newer request earned. */
            desktop_hold_locked(h, atomic_load(&h->fenced) || atomic_load(&h->shutdown) ?
                                MD_DESKTOP_HOLD_END_GRACE : grants != h->desktop_grants ?
                                MD_DESKTOP_HOLD_SYNC : MD_DESKTOP_HOLD_ACTIVITY);
            pthread_mutex_unlock(&h->sse_mu);

            char *resp = capture_take_body(&capture);
            bool capture_failed = capture.failed;
            capture_free(&capture);
            bool guarded = false;
            if (reply.prefix) {
                free(resp);
                resp = md_mcp_reply_render(&reply, &guarded);
                capture_failed = !resp;
            }

            if (atomic_load(&h->fenced)) {
                free(resp);
                send_http_text(h, client_fd, 503, "Service Unavailable", "MCP stopping\n");
            } else if (capture_failed) {
                send_http_text(h, client_fd, 500, "Internal Server Error",
                               "Response capture failed\n");
            } else if (resp) {
                send_http_response(h, client_fd, 200, "OK",
                                   "application/json", resp, strlen(resp), guarded ? &reply : NULL);
                free(resp);
            } else {
                send_http_text(h, client_fd, 202, "Accepted", "");
            }
            md_mcp_reply_clear(&reply);
        }
        free(req.body);
        md_socket_close(client_fd);

    } else if (strcmp(req.path, "/mcp") == 0 && strcmp(req.method, "GET") == 0) {
        pthread_mutex_lock(&h->sse_mu);
        if (atomic_load(&h->fenced)) {
            pthread_mutex_unlock(&h->sse_mu);
            send_http_text(h, client_fd, 503, "Service Unavailable", "MCP stopping\n");
            free(req.body);
            md_socket_close(client_fd);
            return;
        }
        /* Held streams must not starve operator credentials of a slot. */
        if (h->sse_count >= h->sse_max_clients && !who.live_auth &&
            !atomic_load(&h->shutdown))
            sse_evict_held_locked(h);
        if (h->sse_count >= h->sse_max_clients || atomic_load(&h->shutdown)) {
            pthread_mutex_unlock(&h->sse_mu);
            send_http_text(h, client_fd, 503, "Service Unavailable", "SSE capacity exhausted\n");
            free(req.body);
            md_socket_close(client_fd);
            return;
        }
        /* Reserve capacity, but broadcasts skip this fd until headers finish.
         * The handler owns it while unready; shutdown must not close/reuse it. */
        SseClient reserved = { .fd = client_fd, .live_auth = who.live_auth,
                               .active = true };
        if (who.live_auth)
            reserved.visible_tools = live_visible_tools(h, who.pubkey, who.caps);
        memcpy(reserved.pubkey, who.pubkey, sizeof(reserved.pubkey));
        h->sse_clients[h->sse_count++] = reserved;
        desktop_sync_locked(h);
        pthread_mutex_unlock(&h->sse_mu);

        bool ready = md_socket_nonblocking(client_fd, true) == 0 &&
            send_sse_headers(client_fd, md_now_ms() + h->sse_write_timeout_ms) == 0;
        /* 0 = never touched; verified by inspection, kernel autotuning makes a behavioural check non-deterministic. */
        if (ready && h->sse_sndbuf > 0)
            ready = md_socket_setopt(client_fd, SOL_SOCKET, SO_SNDBUF,
                               &h->sse_sndbuf, sizeof(h->sse_sndbuf)) == 0;
        pthread_mutex_lock(&h->sse_mu);
        for (int i = 0; i < h->sse_count; i++) {
            if (h->sse_clients[i].fd != client_fd) continue;
            if (ready && !atomic_load(&h->fenced) && !atomic_load(&h->shutdown)) {
                h->sse_clients[i].ready = true;
                /* The change feed skips unready streams: catch a grant change
                 * between authentication and now (may close this stream). */
                if (h->sse_clients[i].live_auth)
                    sse_regrant_locked(h, client_fd);
            } else {
                sse_remove_locked(h, i);
                ready = false;
            }
            break;
        }
        desktop_sync_locked(h);
        pthread_mutex_unlock(&h->sse_mu);
        free(req.body);
        if (ready) {
            /* GET /mcp is server-to-client only. EOF, errors, or extra input
             * end this stream even when the server never broadcasts again. */
            MdPollFd eof = { .fd = client_fd, .events = POLLIN };
            int rc;
            do { rc = md_socket_poll(&eof, 1, -1); } while (rc < 0 && errno == EINTR);
            pthread_mutex_lock(&h->sse_mu);
            for (int i = 0; i < h->sse_count; i++)
                if (h->sse_clients[i].fd == client_fd) { sse_remove_locked(h, i); break; }
            desktop_sync_locked(h);
            pthread_mutex_unlock(&h->sse_mu);
        }
        md_socket_close(client_fd);

    } else {
        send_http_text(h, client_fd, 404, "Not Found", "Not found\n");
        free(req.body);
        md_socket_close(client_fd);
    }
}

/* ── Handler goroutine ───────────────────────────────────────── */

typedef struct {
    MdMcpHttp   *http;
    MdSocket          client_fd;
    GoWaitGroup *wg;
} HandlerArg;

static void *handle_client_thread(void *arg) {
    HandlerArg *ha = arg;
    handle_client(ha->http, ha->client_fd);
    go_wait_group_done(ha->wg);
    free(ha);
    return NULL;
}

/* ── SSE send ────────────────────────────────────────────────── */

/* Encode once so each client can advance independently within one budget. */
static char *make_sse_frame(const char *event, const char *data, size_t len,
                             size_t *frame_len)
{
    char header[128];
    int hlen = event ? snprintf(header, sizeof(header), "event: %s\n", event) : 0;
    if (hlen < 0 || (size_t)hlen >= sizeof(header) || len > (SIZE_MAX - 136) / 8)
        return NULL;
    size_t lines = 1;
    for (size_t i = 0; i + 1 < len; i++)
        if (data[i] == '\n') lines++;
    char *frame = malloc((size_t)hlen + len + lines * 7 + 1);
    if (!frame) return NULL;
    char *out = frame;
    memcpy(out, header, (size_t)hlen);
    out += hlen;
    size_t pos = 0;
    do {
        const char *line = data + pos;
        const char *nl = memchr(line, '\n', len - pos);
        size_t n = nl ? (size_t)(nl - line) : len - pos;
        if (n > 0 && line[n - 1] == '\r') n--;
        memcpy(out, "data: ", 6); out += 6;
        memcpy(out, line, n); out += n;
        *out++ = '\n';
        if (!nl) break;
        pos = (size_t)(nl - data) + 1;
    } while (pos < len);
    *out++ = '\n';
    *frame_len = (size_t)(out - frame);
    return frame;
}

/* Deliver one frame to every ready client marked target, all within one
 * write budget, then close those marked revoked and those whose write failed
 * or timed out. Caller holds sse_mu and sets target/revoked on every client
 * (revoked only on ready ones); both are cleared on the clients kept. A
 * target that cannot be served (NULL frame: the caller's allocation failed,
 * or no poll set) is closed like a failed write, so no client silently
 * misses a frame; returns -1 then. */
static int sse_deliver_locked(MdMcpHttp *h, const char *frame, size_t frame_len)
{
    MdPollFd *fds = frame ? calloc((size_t)h->sse_max_clients, sizeof(*fds)) : NULL;
    int64_t deadline = md_now_ms() + h->sse_write_timeout_ms;
    int pending = 0, revoked = 0, unserved = 0;
    for (int i = 0; i < h->sse_count; i++) {
        SseClient *c = &h->sse_clients[i];
        c->sent = 0;
        if (c->ready && c->target && !c->revoked && !fds) unserved++;
        c->failed = c->revoked || (c->ready && c->target && !fds);
        if (c->revoked) revoked++;
        bool deliver = c->ready && c->target && !c->failed;
        if (fds) fds[i] = (MdPollFd){ .fd = deliver ? c->fd : -1, .events = POLLOUT };
        if (deliver) pending++;
    }
    if (revoked) MD_LOG_W("dropping %d SSE client(s) no longer authorized by the live allowlist", revoked);
    while (pending > 0) {
        int64_t remaining = deadline - md_now_ms();
        if (remaining <= 0) break;
        int rc = md_socket_poll(fds, (size_t)h->sse_count, (int)remaining);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) break;
        for (int i = 0; i < h->sse_count; i++) {
            if ((MdSocket)fds[i].fd == -1 || !fds[i].revents) continue;
            SseClient *c = &h->sse_clients[i];
            ssize_t n = md_socket_write(c->fd, frame + c->sent, frame_len - c->sent);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            if (n <= 0) c->failed = true;
            else c->sent += (size_t)n;
            if (c->failed || c->sent == frame_len) {
                fds[i].fd = -1;
                pending--;
            }
        }
    }
    for (int i = 0; i < h->sse_count; ) {
        SseClient *c = &h->sse_clients[i];
        if (c->ready && (c->failed || (c->target && c->sent != frame_len))) {
            if (!c->revoked) MD_LOG_W("dropping SSE client after failed or timed-out write");
            sse_remove_locked(h, i);
        } else {
            c->target = c->revoked = false;
            i++;
        }
    }
    free(fds);
    desktop_sync_locked(h);
    return unserved ? -1 : 0;
}

int md_mcp_http_send_sse(MdMcpHttp *http, const char *event,
                         const char *data, size_t data_len)
{
    if (!http || !data || atomic_load(&http->fenced)) return -1;

    size_t frame_len;
    char *frame = make_sse_frame(event, data, data_len, &frame_len);
    if (!frame) return -1;
    pthread_mutex_lock(&http->sse_mu);
    for (int i = 0; i < http->sse_count; i++) {
        SseClient *c = &http->sse_clients[i];
        /* A live-list grant can be revoked while the stream is open: the
         * next notification is withheld and the stream closed. While the
         * source cannot answer, the stream is held: skipped, kept open. */
        uint32_t caps = c->ready && c->live_auth ? live_grant(http, c->pubkey)
                                                 : MD_MCP_CALLER_ALL_CAPS;
        c->target = c->ready && caps != MD_MCP_GRANT_UNKNOWN;
        c->revoked = caps == 0;
        if (c->ready) c->active = caps != MD_MCP_GRANT_UNKNOWN && caps != 0;
    }
    int rc = sse_deliver_locked(http, frame, frame_len);
    pthread_mutex_unlock(&http->sse_mu);
    free(frame);
    return rc;
}

/* md-ht7: re-read the live grant of each ready live-admitted stream (only
 * only_fd's when >= 0). A grant without agent closes the stream; otherwise
 * a visible tool set that differs from the one recorded at the previous
 * check gets one notifications/tools/list_changed. The grant is recorded
 * here under sse_mu, so each tool-set change notifies exactly once however
 * often this runs, and other streams are untouched. md-554: an UNKNOWN
 * answer leaves the stream held and its record alone, so the first known
 * answer is compared with the last known one (one list_changed at most). */
static void sse_regrant_locked(MdMcpHttp *h, MdSocket only_fd)
{
    int changed = 0, revoked = 0;
    for (int i = 0; i < h->sse_count; i++) {
        SseClient *c = &h->sse_clients[i];
        c->target = c->revoked = false;
        if (!c->ready || !c->live_auth || (only_fd >= 0 && c->fd != only_fd)) continue;
        uint32_t caps = live_grant(h, c->pubkey);
        c->active = caps != MD_MCP_GRANT_UNKNOWN && caps != 0;
        if (caps == MD_MCP_GRANT_UNKNOWN) continue;
        if (!caps) {
            c->revoked = true;
            revoked++;
            continue;
        }
        uint64_t visible = live_visible_tools(h, c->pubkey, caps);
        c->target = c->visible_tools != visible;
        c->visible_tools = visible;
        if (c->target) changed++;
    }
    if (!changed && !revoked) {
        desktop_sync_locked(h);
        return;
    }
    /* NULL once the server is quiesced (teardown) or not yet initialized:
     * nothing to say, but revocations still close. A frame that cannot be
     * built closes its targets instead (their record already moved on). */
    const char *note = changed ? md_mcp_server_tools_list_changed(h->mcp_server) : NULL;
    if (!note)
        for (int i = 0; i < h->sse_count; i++) h->sse_clients[i].target = false;
    size_t frame_len = 0;
    char *frame = note ? make_sse_frame("message", note, strlen(note), &frame_len) : NULL;
    if (note || revoked) sse_deliver_locked(h, frame, frame_len);
    else desktop_sync_locked(h);
    free(frame);
}

/* At SSE capacity, close one ready stream that is held because its live
 * source cannot answer, so a stream not admitted by that source can take its
 * slot. Bounds how long a hold can cost anyone else without a timer: the
 * newcomer's request is the event. */
static void sse_evict_held_locked(MdMcpHttp *h)
{
    for (int i = 0; i < h->sse_count; i++) {
        SseClient *c = &h->sse_clients[i];
        if (!c->ready || !c->live_auth || live_grant(h, c->pubkey) != MD_MCP_GRANT_UNKNOWN)
            continue;
        MD_LOG_W("SSE capacity: closing a stream held while the live allowlist is unknown");
        sse_remove_locked(h, i);
        return;
    }
}

void md_mcp_http_refresh_tools(MdMcpHttp *h)
{
    if (!h) return;
    pthread_mutex_lock(&h->sse_mu);
    if (!atomic_load(&h->fenced) && !atomic_load(&h->shutdown)) sse_regrant_locked(h, -1);
    /* A grace outlives its requests, not their grants: any change ends it. */
    h->desktop_grants++;
    desktop_hold_locked(h, MD_DESKTOP_HOLD_END_GRACE);
    pthread_mutex_unlock(&h->sse_mu);
}

/* The grant source's on_change: runs on its thread, never under its lock. */
static void sse_grants_changed(void *userdata)
{
    md_mcp_http_refresh_tools(userdata);
}

int md_mcp_http_sse_client_count(MdMcpHttp *http)
{
    if (!http) return 0;
    pthread_mutex_lock(&http->sse_mu);
    int count = 0;
    for (int i = 0; i < http->sse_count; i++)
        if (http->sse_clients[i].ready) count++;
    pthread_mutex_unlock(&http->sse_mu);
    return count;
}

int md_mcp_http_sse_client_sndbuf(MdMcpHttp *http, int index)
{
    if (!http || index < 0) return -1;
    int sndbuf = -1;
    pthread_mutex_lock(&http->sse_mu);
    for (int i = 0; i < http->sse_count; i++) {
        if (!http->sse_clients[i].ready || index-- != 0) continue;
        socklen_t len = sizeof(sndbuf);
        if (md_socket_getopt(http->sse_clients[i].fd, SOL_SOCKET, SO_SNDBUF,
                       &sndbuf, &len) < 0)
            sndbuf = -1;
        break;
    }
    pthread_mutex_unlock(&http->sse_mu);
    return sndbuf;
}

static void close_sse_clients(MdMcpHttp *http)
{
    if (!http) return;

    pthread_mutex_lock(&http->sse_mu);
    for (int i = 0; i < http->sse_count; ) {
        if (http->sse_clients[i].ready) {
            sse_remove_locked(http, i);
        } else {
            i++; /* header writer owns this fd and observes shutdown */
        }
    }
    desktop_hold_locked(http, MD_DESKTOP_HOLD_END_GRACE);
    pthread_mutex_unlock(&http->sse_mu);
}

/* ── Lifecycle ───────────────────────────────────────────────── */

/* Free a transport whose locks exist but nothing else references it. */
static void http_free(MdMcpHttp *h)
{
    if (h->listen_fd >= 0)
        md_socket_close(h->listen_fd);
    go_wait_group_destroy(&h->handler_wg);
    pthread_mutex_destroy(&h->sse_mu);
    pthread_mutex_destroy(&h->auth_mu);
    auth_free(h);
    free(h->sse_clients);
    free(h);
}

MdMcpHttp *md_mcp_http_create(const MdMcpHttpConfig *config)
{
    if (!config || !config->server) return NULL;

    MdMcpHttp *h = calloc(1, sizeof(*h));
    if (!h) return NULL;

    h->desktop = config->desktop;
    h->mcp_server = config->server;
    h->port = config->ephemeral_port ? 0
        : (config->port > 0 ? config->port : MD_MCP_HTTP_DEFAULT_PORT);
    atomic_init(&h->shutdown, false);
    atomic_init(&h->fenced, false);
    if (!auth_init(h, config)) {
        MD_LOG_E("invalid MCP HTTP authentication configuration");
        auth_free(h);
        free(h);
        return NULL;
    }
    h->sse_max_clients = config->max_clients > 0
        ? config->max_clients : DEFAULT_MAX_SSE_CLIENTS;
    h->sse_write_timeout_ms = config->sse_write_timeout_ms > 0
        ? config->sse_write_timeout_ms : MD_MCP_SSE_WRITE_TIMEOUT_MS;
    h->sse_sndbuf = config->sse_sndbuf;
    h->sse_clients = calloc((size_t)h->sse_max_clients,
                            sizeof(*h->sse_clients));
    if (!h->sse_clients) {
        auth_free(h);
        free(h);
        return NULL;
    }
    pthread_mutex_init(&h->sse_mu, NULL);
    pthread_mutex_init(&h->auth_mu, NULL);
    go_wait_group_init(&h->handler_wg);

    /* Create listening socket */
    h->listen_fd = md_socket_open(AF_INET6, SOCK_STREAM, 0);
    if (h->listen_fd < 0) {
        http_free(h);
        return NULL;
    }

    if (md_socket_listener_reuse(h->listen_fd) != 0) {
        http_free(h);
        return NULL;
    }

    /* Dual-stack: allow IPv4 connections on IPv6 socket */
    int off = 0;
    md_socket_setopt(h->listen_fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));

    struct sockaddr_in6 addr = {0};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(h->port);

    if (config->bind_addr) {
        if (inet_pton(AF_INET6, config->bind_addr, &addr.sin6_addr) != 1) {
            struct in_addr v4_addr;
            if (inet_pton(AF_INET, config->bind_addr, &v4_addr) == 1) {
                memset(&addr.sin6_addr, 0, sizeof(addr.sin6_addr));
                addr.sin6_addr.s6_addr[10] = 0xff;
                addr.sin6_addr.s6_addr[11] = 0xff;
                memcpy(&addr.sin6_addr.s6_addr[12], &v4_addr, sizeof(v4_addr));
            } else {
                http_free(h);
                return NULL;
            }
        }
    } else {
        addr.sin6_addr = in6addr_loopback;  /* localhost only by default */
    }

    if (md_socket_bind(h->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        http_free(h);
        return NULL;
    }

    socklen_t addr_len = sizeof(addr);
    if ((config->ephemeral_port &&
         md_socket_getname(h->listen_fd, (struct sockaddr *)&addr, &addr_len) < 0) ||
        md_socket_listen(h->listen_fd, 8) < 0) {
        http_free(h);
        return NULL;
    }

    if (config->ephemeral_port)
        h->port = ntohs(addr.sin6_port);

    /* Last: on_change may run on the source's thread from here on. */
    if (h->grant && config->nip98_grant_watch) {
        h->grant_watch = config->nip98_grant_watch;
        if (h->grant_watch(h->grant_ud, sse_grants_changed, h) != 0) {
            MD_LOG_E("could not watch the live NIP-98 grant source");
            http_free(h);
            return NULL;
        }
        md_mcp_server_set_tools_list_changed(h->mcp_server, true);
    }
    return h;
}

uint16_t md_mcp_http_port(const MdMcpHttp *http)
{
    return http ? http->port : 0;
}

int md_mcp_http_run(MdMcpHttp *http)
{
    if (!http) return -1;

    while (!atomic_load(&http->shutdown)) {
        MdPollFd pfd = { .fd = http->listen_fd, .events = POLLIN };
        int ret = md_socket_poll(&pfd, 1, desktop_grace_wait(http, 1000));
        if (ret < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (ret == 0) continue;  /* timeout — check shutdown flag */

        if (pfd.revents & POLLIN) {
            MdSocket client = md_socket_accept(http->listen_fd, NULL, NULL);
            if (client >= 0) {
#ifdef SO_NOSIGPIPE
                int no_sigpipe = 1;
                if (md_socket_setopt(client, SOL_SOCKET, SO_NOSIGPIPE,
                               &no_sigpipe, sizeof(no_sigpipe)) < 0) {
                    md_socket_close(client);
                    continue;
                }
#endif
                /* Spawn a goroutine per connection so POST processing
                 * doesn't block the accept loop. */
                HandlerArg *ha = malloc(sizeof(HandlerArg));
                if (ha) {
                    ha->http      = http;
                    ha->client_fd = client;
                    ha->wg        = &http->handler_wg;
                    go_wait_group_add(&http->handler_wg, 1);
                    go(handle_client_thread, ha);
                } else {
                    md_socket_close(client);
                }
            }
        }
    }

    return 0;
}

void md_mcp_http_fence(MdMcpHttp *http)
{
    if (http) atomic_store(&http->fenced, true);
}

void md_mcp_http_shutdown(MdMcpHttp *http)
{
    if (!http) return;
    atomic_store(&http->shutdown, true);
    close_sse_clients(http);
}

void md_mcp_http_destroy(MdMcpHttp *http)
{
    if (!http) return;

    /* First: returns only once no on_change is running or can start, so
     * nothing below races the grant notifier. */
    if (http->grant_watch) {
        http->grant_watch(http->grant_ud, NULL, NULL);
        md_mcp_server_set_tools_list_changed(http->mcp_server, false);
    }

    /* Wake SSE readers before draining handlers, including after a run error. */
    md_mcp_http_shutdown(http);
    go_wait_group_wait(&http->handler_wg);
    http_free(http);
}
