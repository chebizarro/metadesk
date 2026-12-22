#include "managed_launch.h"
#include "session.h"

#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <errno.h>
#include <jansson.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* A public address plus the largest allowed explicit relay set, including
 * room for JSON escapes. A truncated configuration is never parsed. */
#define WIRE_MAX (3u * (MD_MANAGED_ADDRESS_MAX + MD_RELAY_TARGET_MAX * (MD_RELAY_URL_MAX + 1) + \
                        MD_MANAGED_FIPS_STUN_MAX * (MD_MANAGED_FIPS_URL_MAX + 1) + MD_MANAGED_FIPS_PATH_MAX) + 1024u)

#ifdef __linux__
static bool send_packet(int fd, const void *data, size_t len) {
    ssize_t n;
    do n = send(fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT); while (n < 0 && errno == EINTR);
    return n >= 0 && (size_t)n == len;
}

static ssize_t receive_packet(int fd, void *data, size_t cap, int flags) {
    ssize_t n;
    do n = recv(fd, data, cap, MSG_TRUNC | flags); while (n < 0 && errno == EINTR);
    if (n > 0 && (size_t)n > cap) { errno = EMSGSIZE; return -1; }
    return n;
}

#else
#include "md_time.h"
#include <poll.h>

/* Darwin AF_UNIX has no SOCK_SEQPACKET. The initial configuration is a
 * network-order uint32 length plus exactly that many JSON bytes. Each later
 * message is a single byte (3 version bits, 5 message bits), so concurrent
 * client status producers cannot interleave parts of a message. */
static bool transfer_config(int fd, void *data, size_t len, bool writing, uint64_t deadline) {
    char *cursor = data;
    while (len) {
        ssize_t n = writing ? send(fd, cursor, len, MSG_DONTWAIT) : recv(fd, cursor, len, MSG_DONTWAIT);
        if (n > 0) { cursor += n; len -= (size_t)n; continue; }
        if (!n) { errno = EPROTO; return false; }
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return false;
        uint64_t now = md_now_ms();
        if (now >= deadline) { errno = ETIMEDOUT; return false; }
        struct pollfd p = {.fd = fd, .events = writing ? POLLOUT : POLLIN};
        int ready = poll(&p, 1, (int)(deadline - now));
        if (!ready) { errno = ETIMEDOUT; return false; }
        if (ready < 0 && errno != EINTR) return false;
    }
    return true;
}

static bool send_packet(int fd, void *data, size_t len) {
    uint32_t wire_size = htonl((uint32_t)len);
    uint64_t deadline = md_now_ms() + 5000;
    if (transfer_config(fd, &wire_size, sizeof(wire_size), true, deadline) &&
        transfer_config(fd, data, len, true, deadline)) return true;
    /* The peer must not interpret a later command as the remaining JSON. */
    shutdown(fd, SHUT_WR);
    return false;
}

static ssize_t receive_packet(int fd, void *data, size_t cap, int flags) {
    (void)flags; /* Only the initial configuration uses this framing. */
    uint32_t wire_size;
    uint64_t deadline = md_now_ms() + 5000;
    if (!transfer_config(fd, &wire_size, sizeof(wire_size), false, deadline)) return -1;
    uint32_t size = ntohl(wire_size);
    if (!size || size > cap) { errno = EMSGSIZE; return -1; }
    return transfer_config(fd, data, size, false, deadline) ? (ssize_t)size : -1;
}
#endif

static bool full_key(const char *s) {
    return s && strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}

/* stun:HOST:PORT as the embedded node's built-in configuration takes it: a
 * name, an IPv4 address or a bracketed IPv6 address, and a decimal port. */
bool md_managed_fips_stun_valid(const char *url) {
    if (!url || strncmp(url, "stun:", 5) || strlen(url) > MD_MANAGED_FIPS_URL_MAX) return false;
    const char *host = url + 5, *colon = strrchr(host, ':');
    if (!colon || colon == host) return false;
    size_t digits = strlen(colon + 1);
    if (!digits || digits > 5 || strspn(colon + 1, "0123456789") != digits) return false;
    long port = strtol(colon + 1, NULL, 10);
    if (port < 1 || port > 65535) return false;
    size_t len = (size_t)(colon - host);
    if (host[0] == '[') {
        if (len < 4 || host[len - 1] != ']') return false;
        return strspn(host + 1, "0123456789abcdefABCDEF:.") == len - 2;
    }
    return strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") == len;
}

bool md_managed_launch_fips_valid(const MdManagedLaunch *c) {
    if (!c || !memchr(c->fips_mode, 0, sizeof(c->fips_mode)) ||
        !memchr(c->fips_config, 0, sizeof(c->fips_config)) ||
        c->fips_stun_count > MD_MANAGED_FIPS_STUN_MAX) return false;
    for (size_t i = 0; i < c->fips_stun_count; ++i)
        if (!memchr(c->fips_stun[i], 0, sizeof(c->fips_stun[i])) ||
            !md_managed_fips_stun_valid(c->fips_stun[i])) return false;
    bool config = *c->fips_config, stun = c->fips_stun_count > 0;
    if (config && (c->fips_config[0] != '/' || stun)) return false;
    if (!strcmp(c->fips_mode, "embedded")) return config || stun;
    if (!strcmp(c->fips_mode, "auto")) return true;
    return (!*c->fips_mode || !strcmp(c->fips_mode, "daemon")) && !config && !stun;
}

const char *md_managed_launch_apply_fips(MdManagedLaunch *c, const char *mode,
                                        const char *const *stun, const char *config) {
    memset(c->fips_mode, 0, sizeof(c->fips_mode));
    memset(c->fips_stun, 0, sizeof(c->fips_stun));
    memset(c->fips_config, 0, sizeof(c->fips_config));
    c->fips_stun_count = 0;
    if (*c->route) return NULL;

    if (!mode || (strcmp(mode, "daemon") && strcmp(mode, "embedded") && strcmp(mode, "auto")))
        return "the mode is not daemon, embedded or auto";
    if (!strcmp(mode, "daemon")) {
        strcpy(c->fips_mode, mode);
        return NULL;
    }

    size_t count = 0;
    for (; stun && stun[count]; ++count)
        if (count == MD_MANAGED_FIPS_STUN_MAX) return "there are too many STUN servers";
    if (!config) config = "";
    if (strlen(config) > MD_MANAGED_FIPS_PATH_MAX) return "the configuration file path is too long";
    if (*config && count) return "a configuration file and STUN servers cannot both be set";
    if (*config && config[0] != '/') return "the configuration file must be an absolute path";
    if (!*config && !count && !strcmp(mode, "embedded"))
        return "the embedded node needs a STUN server or a configuration file";
    for (size_t i = 0; i < count; ++i) {
        if (strlen(stun[i]) > MD_MANAGED_FIPS_URL_MAX) return "a STUN server address is too long";
        if (!md_managed_fips_stun_valid(stun[i])) return "a STUN server is not written as stun:HOST:PORT";
    }
    strcpy(c->fips_mode, mode);
    strcpy(c->fips_config, config);
    for (size_t i = 0; i < count; ++i) strcpy(c->fips_stun[i], stun[i]);
    c->fips_stun_count = count;
    return NULL;
}

bool md_managed_launch_signer_failed(MdLaunchMessage msg) {
    return msg >= MD_LAUNCH_SIGNER_RELAY_START && msg <= MD_LAUNCH_SIGNER_RELAY_REJECTED;
}

const char *md_managed_launch_status_text(MdLaunchMessage msg) {
    switch (msg) {
        case MD_LAUNCH_RETRYING: return "Retrying";
        case MD_LAUNCH_ENDED: return "Video session ended";
        case MD_LAUNCH_REVOKED: return "The host removed access";
        case MD_LAUNCH_REFUSED: return "The host declined the connection";
        case MD_LAUNCH_FIPS_UNAVAILABLE: return "The FIPS route is unavailable";
        case MD_LAUNCH_SIGNER_RELAY_START: return "Could not reach the signer relays. Check the network and TLS trust.";
        case MD_LAUNCH_SIGNER_UNVERIFIED: return "Could not verify the signer. Bring it online on the saved relays, reauthorize this client, or pair again.";
        case MD_LAUNCH_SIGNER_KEY_CHANGED: return "The signer identity differs from the pinned account. Check the selected account.";
        case MD_LAUNCH_SIGNER_UNANSWERED: return "A relay accepted the request, but the signer did not answer. It may be offline or listening on other relays.";
        case MD_LAUNCH_SIGNER_REFUSED: return "The signer refused the request. Check its permissions or pair again.";
        case MD_LAUNCH_SIGNER_NO_OK: return "No relay confirmed the signer request, and the signer did not answer.";
        case MD_LAUNCH_SIGNER_RELAY_REJECTED: return "The signer relay rejected the request. Check relay policy or authentication.";
        case MD_LAUNCH_VERSION_MISMATCH: return "The Manager and video client versions do not match. Install them together.";
        default: return NULL;
    }
}

static bool launch_valid(const MdManagedLaunch *c) {
    unsigned char ip[16];
    const uint8_t allowed = MD_CAP_VIDEO | MD_CAP_INPUT | MD_CAP_AGENT;
    if (!c || !memchr(c->address, 0, sizeof(c->address)) ||
        !memchr(c->pin, 0, sizeof(c->pin)) || !memchr(c->signer, 0, sizeof(c->signer)) ||
        !memchr(c->route, 0, sizeof(c->route)) || !full_key(c->pin) || !full_key(c->signer) || !c->port ||
        !c->relay_count || c->relay_count > MD_RELAY_TARGET_MAX ||
        !(c->capabilities & MD_CAP_VIDEO) || (c->capabilities & ~allowed) ||
        !md_managed_launch_fips_valid(c) ||
        (*c->route && !strcmp(c->fips_mode, "embedded")) || /* a direct route is not a mesh session */
        (*c->route && inet_pton(AF_INET, c->route, ip) != 1 &&
                      inet_pton(AF_INET6, c->route, ip) != 1)) return false;
    /* Parent resolves NIP-05 before review. Do not perform a second lookup,
     * or allow other NIP-19 types or raw route strings as the identity. */
    if (strchr(c->address, '@') || (!full_key(c->address) &&
        strncmp(c->address, "npub1", 5) && strncmp(c->address, "nprofile1", 9))) return false;
    MdIdentity id = {0};
    MdResolveResult r = md_identity_resolve(c->address, c->pin, &id);
    md_identity_clear(&id);
    return r == MD_RESOLVE_OK;
}

bool md_managed_launch_write(int fd, const MdManagedLaunch *c) {
    if (!launch_valid(c)) return false;
    json_t *relays = json_array();
    if (!relays) return false;
    bool ok = true;
    for (size_t i = 0; i < c->relay_count && ok; ++i)
        ok = *c->relays[i] && memchr(c->relays[i], 0, sizeof(c->relays[i])) &&
             json_array_append_new(relays, json_string(c->relays[i])) == 0;
    json_t *stun = json_array();
    ok = ok && stun;
    for (size_t i = 0; i < c->fips_stun_count && ok; ++i)
        ok = json_array_append_new(stun, json_string(c->fips_stun[i])) == 0;
    json_t *j = ok ? json_pack("{s:i,s:s,s:s,s:s,s:s,s:i,s:i,s:O,s:{s:s,s:O,s:s}}",
        "v", MD_MANAGED_LAUNCH_VERSION, "address", c->address, "pin", c->pin,
        "signer", c->signer, "route", c->route, "port", c->port, "caps", c->capabilities, "relays", relays,
        "fips", "mode", c->fips_mode, "stun", stun, "config", c->fips_config) : NULL;
    json_decref(relays);
    json_decref(stun);
    char *wire = j ? json_dumps(j, JSON_COMPACT) : NULL;
    json_decref(j);
    ok = wire && strlen(wire) <= WIRE_MAX && send_packet(fd, wire, strlen(wire));
    free(wire);
    return ok;
}

static bool copy_string(json_t *j, char *out, size_t cap) {
    const char *s = json_string_value(j);
    size_t n = json_string_length(j);
    if (!s || n >= cap) return false;
    memcpy(out, s, n + 1);
    return true;
}

bool md_managed_launch_read(int fd, MdManagedLaunch *out) {
    if (!out) { errno = EINVAL; return false; }
    memset(out, 0, sizeof(*out));
    char *wire = malloc(WIRE_MAX);
    if (!wire) return false;
    ssize_t n = receive_packet(fd, wire, WIRE_MAX, 0);
    json_t *j = n > 0 ? json_loadb(wire, (size_t)n, JSON_REJECT_DUPLICATES, NULL) : NULL;
    free(wire);
    json_t *version = json_object_get(j, "v");
    if (json_is_integer(version) && json_integer_value(version) != MD_MANAGED_LAUNCH_VERSION) {
        json_decref(j);
        errno = EPROTONOSUPPORT;
        return false;
    }
    json_t *relays = json_object_get(j, "relays");
    json_int_t port = json_integer_value(json_object_get(j, "port"));
    out->relay_count = json_array_size(relays);
    json_int_t caps = json_integer_value(json_object_get(j, "caps"));
    json_t *fips = json_object_get(j, "fips"), *stun = json_object_get(fips, "stun");
    out->fips_stun_count = json_array_size(stun);
    bool ok = json_object_size(j) == 9 && caps > 0 && caps <= UINT8_MAX &&
        json_object_size(fips) == 3 && json_is_array(stun) &&
        out->fips_stun_count <= MD_MANAGED_FIPS_STUN_MAX &&
        copy_string(json_object_get(fips, "mode"), out->fips_mode, sizeof(out->fips_mode)) &&
        copy_string(json_object_get(fips, "config"), out->fips_config, sizeof(out->fips_config)) &&
        json_is_integer(version) &&
        port > 0 && port <= UINT16_MAX && out->relay_count <= MD_RELAY_TARGET_MAX &&
        copy_string(json_object_get(j, "address"), out->address, sizeof(out->address)) &&
        copy_string(json_object_get(j, "pin"), out->pin, sizeof(out->pin)) &&
        copy_string(json_object_get(j, "signer"), out->signer, sizeof(out->signer)) &&
        copy_string(json_object_get(j, "route"), out->route, sizeof(out->route));
    if (ok) { out->port = (uint16_t)port; out->capabilities = (uint8_t)caps; }
    for (size_t i = 0; i < out->relay_count && ok; ++i)
        ok = copy_string(json_array_get(relays, i), out->relays[i], sizeof(out->relays[i])) && *out->relays[i];
    for (size_t i = 0; i < out->fips_stun_count && ok; ++i)
        ok = copy_string(json_array_get(stun, i), out->fips_stun[i], sizeof(out->fips_stun[i]));
    json_decref(j);
    if (ok && launch_valid(out)) return true;
    memset(out, 0, sizeof(*out));
    errno = EPROTO;
    return false;
}

bool md_managed_launch_message_write(int fd, MdLaunchMessage msg) {
    if (msg < MD_LAUNCH_RESOLVE || msg > MD_LAUNCH_SIGNER_RELAY_REJECTED) return false;
#ifdef __linux__
    unsigned char wire[] = {MD_MANAGED_LAUNCH_VERSION, (unsigned char)msg};
    return send_packet(fd, wire, sizeof(wire));
#else
    _Static_assert(MD_MANAGED_LAUNCH_VERSION <= 7 && MD_LAUNCH_SIGNER_RELAY_REJECTED <= 31,
                   "managed launch message no longer fits in one byte");
    unsigned char wire = (MD_MANAGED_LAUNCH_VERSION << 5) | (unsigned char)msg;
    ssize_t n;
    do n = send(fd, &wire, sizeof(wire), MSG_DONTWAIT); while (n < 0 && errno == EINTR);
    return n == sizeof(wire);
#endif
}

int md_managed_launch_message_read(int fd, MdLaunchMessage *out, bool nonblocking) {
    if (!out) { errno = EINVAL; return -1; }
#ifdef __linux__
    unsigned char wire[2];
    ssize_t n = receive_packet(fd, wire, sizeof(wire), nonblocking ? MSG_DONTWAIT : 0);
    if (n <= 0) return (int)n;
    unsigned version = wire[0], message = n == sizeof(wire) ? wire[1] : 0;
#else
    unsigned char wire;
    ssize_t n;
    do n = recv(fd, &wire, sizeof(wire), nonblocking ? MSG_DONTWAIT : 0); while (n < 0 && errno == EINTR);
    if (n <= 0) return (int)n;
    unsigned version = wire >> 5, message = wire & 31;
#endif
    if (version != MD_MANAGED_LAUNCH_VERSION) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    if (message < MD_LAUNCH_RESOLVE || message > MD_LAUNCH_SIGNER_RELAY_REJECTED) {
        errno = EPROTO;
        return -1;
    }
    *out = (MdLaunchMessage)message;
    return 1;
}
#endif
