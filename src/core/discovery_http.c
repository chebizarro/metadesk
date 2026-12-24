#include "discovery_http.h"
#include "md_time.h"
#ifdef __APPLE__
#include "../../packaging/macos/macos_ca.h"
#endif
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif
#include <curl/curl.h>
#include "windows_ca.h"
#include <select.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static pthread_once_t curl_once = PTHREAD_ONCE_INIT;
static bool curl_ready, curl_async_dns;
static void init_curl(void) {
    curl_ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    const curl_version_info_data *version = curl_ready ? curl_version_info(CURLVERSION_NOW) : NULL;
    curl_async_dns = version && (version->features & CURL_VERSION_ASYNCHDNS);
}
bool md_discovery_http_init(void) {
    pthread_once(&curl_once, init_curl);
    return curl_ready;
}

static bool public_v4(const unsigned char *ip) {
    return ip[0] != 0 && ip[0] != 10 && ip[0] != 127 && ip[0] < 224 &&
        !(ip[0] == 100 && (ip[1] & 192) == 64) &&
        !(ip[0] == 169 && ip[1] == 254) && !(ip[0] == 172 && (ip[1] & 240) == 16) &&
        !(ip[0] == 192 && (ip[1] == 168 || (ip[1] == 0 && (ip[2] == 0 || ip[2] == 2)))) &&
        !(ip[0] == 198 && (ip[1] == 18 || ip[1] == 19 || (ip[1] == 51 && ip[2] == 100))) &&
        !(ip[0] == 203 && ip[1] == 0 && ip[2] == 113);
}

static bool public_address(const struct sockaddr *addr, size_t len) {
    if (!addr || len < sizeof(*addr)) return false;
    if (addr->sa_family == AF_INET && len >= sizeof(struct sockaddr_in))
        return public_v4((const unsigned char *)&((const struct sockaddr_in *)addr)->sin_addr);
    if (addr->sa_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)addr;
        const unsigned char *ip = v6->sin6_addr.s6_addr;
        static const unsigned char nat64[] = {0x00, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0};
        if (v6->sin6_scope_id) return false;
        if (IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr) || !memcmp(ip, nat64, sizeof(nat64)))
            return public_v4(ip + 12);
        /* Global unicast only; exclude 6to4, Teredo, and documentation. */
        return (ip[0] & 0xe0) == 0x20 &&
            !(ip[0] == 0x3f && ip[1] == 0xff && (ip[2] & 0xf0) == 0) &&
            !(ip[0] == 0x20 && (ip[1] == 2 || (ip[1] == 1 &&
                ((ip[2] == 0 && ip[3] == 0) || (ip[2] == 0x0d && ip[3] == 0xb8)))));
    }
    return false;
}

static bool public_numeric(const char *ip, void *data) {
    (void)data;
    struct sockaddr_in v4 = { .sin_family = AF_INET };
    struct sockaddr_in6 v6 = { .sin6_family = AF_INET6 };
    if (inet_pton(AF_INET, ip, &v4.sin_addr) == 1)
        return public_address((struct sockaddr *)&v4, sizeof(v4));
    return inet_pton(AF_INET6, ip, &v6.sin6_addr) == 1 &&
        public_address((struct sockaddr *)&v6, sizeof(v6));
}

/* NSS can block beyond cancellation. Only the bounded worker owns the
 * lookup, never the caller's cancel context, emitter or connection. */
typedef struct {
    atomic_uint refs;
    GoChannel *finished;
    struct addrinfo *answers;
    char host[254];
} DnsLookup;
static atomic_uint dns_checks;

static void dns_unref(DnsLookup *lookup) {
    if (atomic_fetch_sub(&lookup->refs, 1) != 1) return;
    if (lookup->answers) freeaddrinfo(lookup->answers);
    if (lookup->finished) go_channel_free(lookup->finished);
    free(lookup);
    atomic_fetch_sub(&dns_checks, 1);
}

static void *lookup_dns(void *data) {
    DnsLookup *lookup = data;
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };
    void *result = getaddrinfo(lookup->host, NULL, &hints, &lookup->answers) == 0 ? lookup : NULL;
    (void)go_channel_try_send(lookup->finished, result);
    dns_unref(lookup);
    return NULL;
}

static bool resolve_addresses(const char *host, uint64_t deadline_ns, GoContext *cancel,
    NostrDialEmitAddress emit, void *data) {
    if (!host || !*host || strlen(host) > 253 || !md_discovery_http_init() ||
        md_monotonic_ns() >= deadline_ns || (cancel && go_context_is_canceled(cancel))) return false;
    struct in_addr v4;
    struct in6_addr v6;
    if (inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1)
        return emit(host, data);
    if (atomic_fetch_add(&dns_checks, 1) >= 16) {
        atomic_fetch_sub(&dns_checks, 1);
        return false;
    }
    DnsLookup *lookup = calloc(1, sizeof(*lookup));
    if (!lookup) { atomic_fetch_sub(&dns_checks, 1); return false; }
    atomic_init(&lookup->refs, 1);
    lookup->finished = go_channel_create(1);
    if (!lookup->finished) { dns_unref(lookup); return false; }
    strcpy(lookup->host, host);
    pthread_t worker;
    atomic_fetch_add(&lookup->refs, 1);
    if (pthread_create(&worker, NULL, lookup_dns, lookup)) {
        dns_unref(lookup);
        dns_unref(lookup);
        return false;
    }
    pthread_detach(worker);
    void *result = NULL;
    GoChannel *done = cancel ? go_context_done(cancel) : NULL;
    GoSelectCase wait[] = {
        { .op = GO_SELECT_RECEIVE, .chan = lookup->finished, .recv_buf = &result },
        { .op = GO_SELECT_RECEIVE, .chan = done },
    };
    uint64_t now = md_monotonic_ns();
    if (now < deadline_ns && (!cancel || !go_context_is_canceled(cancel)))
        (void)go_select_timeout(wait, done ? 2 : 1, (deadline_ns - now + 999999) / 1000000);
    bool ok = result && lookup->answers;
    for (struct addrinfo *a = ok ? lookup->answers : NULL; a && ok; a = a->ai_next) {
        char ip[INET6_ADDRSTRLEN];
        const void *address = NULL;
        if (a->ai_addr && a->ai_family == AF_INET && a->ai_addrlen >= sizeof(struct sockaddr_in))
            address = &((struct sockaddr_in *)a->ai_addr)->sin_addr;
        else if (a->ai_addr && a->ai_family == AF_INET6 && a->ai_addrlen >= sizeof(struct sockaddr_in6)) {
            const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)a->ai_addr;
            if (!sin6->sin6_scope_id) address = &sin6->sin6_addr;
        }
        ok = (!cancel || !go_context_is_canceled(cancel)) && md_monotonic_ns() < deadline_ns &&
            address && inet_ntop(a->ai_family, address, ip, sizeof(ip)) && emit(ip, data);
    }
    dns_unref(lookup);
    return ok && (!cancel || !go_context_is_canceled(cancel)) && md_monotonic_ns() < deadline_ns;
}

bool md_discovery_public_host(const char *host, uint64_t deadline_ns) {
    return resolve_addresses(host, deadline_ns, NULL, public_numeric, NULL);
}

static bool resolve_dial(const char *host, unsigned port, GoContext *cancel,
    NostrDialEmitAddress emit, void *data, void *user_data) {
    (void)port; (void)user_data;
    return resolve_addresses(host, md_monotonic_ns() + UINT64_C(1000000000), cancel, emit, data);
}

const NostrDialPolicy md_discovery_dial_policy = {
    .resolve = resolve_dial, .allow_address = public_numeric,
};

static curl_socket_t open_public_socket(void *data, curlsocktype purpose, struct curl_sockaddr *addr) {
    if (purpose != CURLSOCKTYPE_IPCXN || !public_address(&addr->addr, addr->addrlen)) {
        *(bool *)data = true;
        return CURL_SOCKET_BAD;
    }
    return socket(addr->family, addr->socktype, addr->protocol);
}

typedef struct { char *json; size_t len; } Body;
static size_t append_body(char *data, size_t size, size_t count, void *user) {
    Body *body = user;
    const size_t limit = 256 * 1024;
    if (size && count > (limit - body->len) / size) return 0;
    size_t bytes = size * count;
    if (memchr(data, '\0', bytes)) return 0;
    char *p = realloc(body->json, body->len + bytes + 1);
    if (!p) return 0;
    body->json = p;
    memcpy(p + body->len, data, bytes);
    body->len += bytes;
    p[body->len] = '\0';
    return bytes;
}

typedef struct { bool (*cancelled)(void *); void *data; } TransferCancel;
static int transfer_progress(void *ptr, curl_off_t dl, curl_off_t downloaded,
                             curl_off_t ul, curl_off_t uploaded) {
    (void)dl; (void)downloaded; (void)ul; (void)uploaded;
    TransferCancel *cancel = ptr;
    return cancel->cancelled(cancel->data);
}

#ifdef _WIN32
#define MD_REFUSED WSAECONNREFUSED
#define MD_TIMEDOUT WSAETIMEDOUT
#else
#define MD_REFUSED ECONNREFUSED
#define MD_TIMEDOUT ETIMEDOUT
#endif
static MdHttpOutcome http_outcome(CURL *curl, CURLcode result, long status, bool blocked) {
    long os_error = 0;
    switch (result) {
    case CURLE_OK: return status == 200 ? MD_HTTP_OK : MD_HTTP_ANSWERED;
    case CURLE_COULDNT_RESOLVE_HOST: return MD_HTTP_DNS;
    case CURLE_COULDNT_CONNECT:
        if (blocked) return MD_HTTP_BLOCKED;
        (void)curl_easy_getinfo(curl, CURLINFO_OS_ERRNO, &os_error);
        return os_error == MD_REFUSED ? MD_HTTP_REFUSED :
            os_error == MD_TIMEDOUT ? MD_HTTP_TIMEOUT : MD_HTTP_UNREACHABLE;
    case CURLE_OPERATION_TIMEDOUT: return MD_HTTP_TIMEOUT;
    case CURLE_ABORTED_BY_CALLBACK: return MD_HTTP_CANCELLED;
    case CURLE_SSL_CONNECT_ERROR: case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CERTPROBLEM: case CURLE_SSL_CIPHER: case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_ISSUER_ERROR: case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
    case CURLE_SSL_INVALIDCERTSTATUS: case CURLE_SSL_CRL_BADFILE:
        return MD_HTTP_TLS;
    /* Something answered, but not with a usable HTTP document. */
    case CURLE_WEIRD_SERVER_REPLY: case CURLE_WRITE_ERROR: return MD_HTTP_ANSWERED;
    default: return blocked ? MD_HTTP_BLOCKED : MD_HTTP_FAILED;
    }
}

char *md_discovery_http_get_cancellable(const char *url, const char *accept, bool public_only,
    long timeout_ms, bool *unsafe, bool (*cancelled)(void *), void *data) {
    MdHttpOutcome outcome;
    char *body = md_discovery_http_fetch(url, accept, public_only, timeout_ms, cancelled, data, &outcome);
    if (unsafe) *unsafe = outcome == MD_HTTP_BLOCKED;
    return body;
}

char *md_discovery_http_fetch(const char *url, const char *accept, bool public_only,
    long timeout_ms, bool (*cancelled)(void *), void *data, MdHttpOutcome *outcome) {
    MdHttpOutcome ignored;
    if (!outcome) outcome = &ignored;
    *outcome = MD_HTTP_FAILED;
    if (cancelled && cancelled(data)) { *outcome = MD_HTTP_CANCELLED; return NULL; }
    TransferCancel cancel = {cancelled, data};
    /* NOSIGNAL cannot bound a synchronous resolver. Do not start a transfer
     * unless the runtime libcurl can enforce the DNS portion of its timeout. */
    CURL *curl = md_discovery_http_init() && curl_async_dns ? curl_easy_init() : NULL;
    struct curl_slist *headers = NULL;
    Body body = {0};
    bool blocked = false, ok = false;
    long status = 0;
    if (!curl) return NULL;
#ifdef _WIN32
    if (!md_windows_ca_curl(curl)) goto done;
#endif
    if (accept && !(headers = curl_slist_append(NULL, accept))) goto done;
#define SET(option, value) do { if (curl_easy_setopt(curl, option, value) != CURLE_OK) goto done; } while (0)
    SET(CURLOPT_URL, url);
    SET(CURLOPT_HTTPHEADER, headers);
#if LIBCURL_VERSION_NUM >= 0x075500
    SET(CURLOPT_PROTOCOLS_STR, public_only || strncmp(url, "http://", 7) ? "https" : "http");
#else
    SET(CURLOPT_PROTOCOLS, public_only || strncmp(url, "http://", 7) ? CURLPROTO_HTTPS : CURLPROTO_HTTP);
#endif
    SET(CURLOPT_FOLLOWLOCATION, 0L);
    SET(CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
    SET(CURLOPT_SSL_VERIFYPEER, 1L);
    SET(CURLOPT_SSL_VERIFYHOST, 2L);
#ifdef __APPLE__
    char app_ca[PATH_MAX];
    int app_trust = strncmp(url, "http://", 7) ? md_macos_ca_file(app_ca) : 0;
    if (app_trust < 0) goto done;
    if (app_trust) SET(CURLOPT_CAINFO, app_ca);
#endif
    SET(CURLOPT_PROXY, ""); /* Proxy-side DNS would bypass our socket policy. */
    SET(CURLOPT_NOSIGNAL, 1L);
    SET(CURLOPT_TIMEOUT_MS, timeout_ms);
    SET(CURLOPT_CONNECTTIMEOUT_MS, timeout_ms < 3000L ? timeout_ms : 3000L);
    SET(CURLOPT_WRITEFUNCTION, append_body);
    SET(CURLOPT_WRITEDATA, &body);
    if (cancelled) {
        SET(CURLOPT_NOPROGRESS, 0L);
        SET(CURLOPT_XFERINFOFUNCTION, transfer_progress);
        SET(CURLOPT_XFERINFODATA, &cancel);
    }
    if (public_only) {
        /* Runs on the address curl will actually connect to, not a preflight DNS answer. */
        SET(CURLOPT_OPENSOCKETFUNCTION, open_public_socket);
        SET(CURLOPT_OPENSOCKETDATA, &blocked);
    }
    CURLcode result = curl_easy_perform(curl);
#ifdef __APPLE__
    if (app_trust && result == CURLE_SSL_CACERT_BADFILE)
        fprintf(stderr, "TLS: invalid CA bundle %s; reinstall the Metadesk app\n", app_ca);
    else if (app_trust && result == CURLE_PEER_FAILED_VERIFICATION)
        fprintf(stderr, "TLS: HTTPS discovery peer certificate verification failed\n");
#endif
    if (result == CURLE_OK && curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK)
        status = 0;
    ok = result == CURLE_OK && status == 200;
    *outcome = http_outcome(curl, result, status, blocked);
#undef SET
 done:
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
    if (!ok && blocked) *outcome = MD_HTTP_BLOCKED;
    if (ok && (!cancelled || !cancelled(data))) return body.json;
    if (ok) *outcome = MD_HTTP_CANCELLED;
    free(body.json);
    return NULL;
}

char *md_discovery_http_get(const char *url, const char *accept, bool public_only,
                            long timeout_ms, bool *unsafe) {
    return md_discovery_http_get_cancellable(url, accept, public_only, timeout_ms, unsafe, NULL, NULL);
}
