#include "relay_check.h"
#include "discovery_http.h"
#include "md_time.h"
#include <go.h>
#include <nostr-relay.h>
#include <nostr/nip11/nip11.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct MdRelayCheck { CancelContextResult cancel; };

MdRelayCheck *md_relay_check_new(void) {
    MdRelayCheck *check = calloc(1, sizeof(*check));
    if (!check) return NULL;
    check->cancel = go_context_with_cancel(NULL);
    if (!check->cancel.context) { free(check); return NULL; }
    return check;
}

void md_relay_check_cancel(MdRelayCheck *check) {
    if (check) check->cancel.cancel(check->cancel.context);
}

void md_relay_check_free(MdRelayCheck *check) {
    if (!check) return;
    check->cancel.cancel(check->cancel.context);
    go_context_unref(check->cancel.context);
    free(check);
}

static bool check_cancelled(void *data) {
    return go_context_is_canceled(((MdRelayCheck *)data)->cancel.context);
}

bool md_relay_check_read_info(const char *json, MdRelayCheckResult *out) {
    RelayInformationDocument *info = json ? nostr_nip11_parse_info(json) : NULL;
    out->info = info != NULL;
    out->auth = MD_RELAY_AUTH_UNKNOWN;
    out->payment_required = out->restricted_writes = out->expiration = false;
    if (!info) return false;
    const RelayLimitationDocument *limits = info->limitation;
    out->auth = limits && limits->auth_required ? MD_RELAY_AUTH_REQUIRED : MD_RELAY_AUTH_NOT_ADVERTISED;
    out->payment_required = limits && limits->payment_required;
    out->restricted_writes = limits && limits->restricted_writes;
    for (int i = 0; info->supported_nips && i < info->supported_nips_count; ++i)
        out->expiration |= info->supported_nips[i] == 40;
    nostr_nip11_free_info(info);
    return true;
}

static bool mentions(const char *text, const char *word) {
    char lower[192];
    size_t i = 0;
    for (; text[i] && i < sizeof(lower) - 1; ++i) lower[i] = (char)tolower((unsigned char)text[i]);
    lower[i] = '\0';
    return strstr(lower, word) != NULL;
}

/* The HTTP request went to the same host, port and TLS as the WebSocket, and
 * libcurl reports why it failed precisely. libwebsockets' own text differs by
 * version, so it only breaks ties when the HTTP side cannot. */
static MdRelayReach failure_reason(MdHttpOutcome http, const char *handshake) {
    switch (http) {
    case MD_HTTP_DNS: return MD_RELAY_CHECK_DNS;
    case MD_HTTP_REFUSED: return MD_RELAY_CHECK_REFUSED;
    case MD_HTTP_UNREACHABLE: return MD_RELAY_CHECK_NETWORK;
    case MD_HTTP_TLS: return MD_RELAY_CHECK_TLS;
    case MD_HTTP_TIMEOUT: return MD_RELAY_CHECK_TIMEOUT;
    default: break;
    }
    if (mentions(handshake, "ssl") || mentions(handshake, "tls") || mentions(handshake, "cert"))
        return MD_RELAY_CHECK_TLS;
    if (http == MD_HTTP_OK || http == MD_HTTP_ANSWERED) return MD_RELAY_CHECK_NOT_RELAY;
    if (mentions(handshake, "dns") || mentions(handshake, "getaddrinfo")) return MD_RELAY_CHECK_DNS;
    if (mentions(handshake, "refused")) return MD_RELAY_CHECK_REFUSED;
    return MD_RELAY_CHECK_FAILED;
}

void md_relay_check_run(MdRelayCheck *check, const char *url, uint32_t timeout_ms,
                        MdRelayCheckResult *out) {
    memset(out, 0, sizeof(*out));
    out->reach = MD_RELAY_CHECK_INVALID;
    MdRelayPlan plan = {0};
    char http[MD_RELAY_URL_MAX + 8];
    if (!check || !url || !md_relay_plan_add(&plan, url, MD_RELAY_CONFIGURED) ||
        !md_relay_information_url(plan.target[0].url, http, sizeof(http))) {
        md_relay_plan_clear(&plan);
        return;
    }
    out->encrypted = !strncmp(plan.target[0].url, "wss://", 6);
    GoContext *cancel = check->cancel.context;
    uint64_t deadline = md_monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL;
    /* A configured relay keeps its configured dial policy. One attempt only:
     * the result describes this dial, not a reconnect loop. */
    NostrRelay *relay = md_relay_target_new(&plan.target[0]);
    bool dialing = false;
    if (relay) {
        nostr_relay_set_auto_reconnect(relay, false);
        dialing = nostr_relay_connect_with_context(relay, cancel, NULL);
    }
    /* The handshake proceeds on the relay's service thread while NIP-11 is read. */
    uint64_t now = md_monotonic_ns();
    long http_ms = now < deadline ? (long)((deadline - now) / 1000000ULL) : 0;
    MdHttpOutcome outcome = MD_HTTP_TIMEOUT;
    char *json = http_ms > 0 ? md_discovery_http_fetch(http, "Accept: application/nostr+json",
        false, http_ms, check_cancelled, check, &outcome) : NULL;
    md_relay_check_read_info(json, out);
    free(json);
    bool established = false;
    if (dialing && !go_context_is_canceled(cancel)) {
        now = md_monotonic_ns();
        uint32_t wait_ms = now < deadline ? (uint32_t)((deadline - now + 999999ULL) / 1000000ULL) : 0;
        established = nostr_relay_wait_established_with_context(relay, wait_ms ? wait_ms : 1, cancel, NULL);
    }
    char handshake[192] = "";
    if (relay && !established) nostr_relay_copy_handshake_error(relay, handshake, sizeof(handshake));
    if (go_context_is_canceled(cancel)) out->reach = MD_RELAY_CHECK_CANCELLED;
    else if (established) out->reach = MD_RELAY_CHECK_REACHABLE;
    else if (md_monotonic_ns() >= deadline && !handshake[0]) out->reach = MD_RELAY_CHECK_TIMEOUT;
    else out->reach = failure_reason(outcome, handshake);
    nostr_relay_free(relay);
    md_relay_plan_clear(&plan);
}

static void append(char *out, size_t size, const char *text) {
    size_t used = strlen(out);
    if (used < size) snprintf(out + used, size - used, "%s%s", used ? " · " : "", text);
}

const char *md_relay_check_describe(const MdRelayCheckResult *r, char *out, size_t size) {
    if (!out || !size) return out;
    *out = '\0';
    const char *reason = NULL;
    switch (r->reach) {
    case MD_RELAY_CHECK_REACHABLE: break;
    case MD_RELAY_CHECK_INVALID: snprintf(out, size, "Not a valid relay address"); return out;
    case MD_RELAY_CHECK_CANCELLED: snprintf(out, size, "Not checked"); return out;
    case MD_RELAY_CHECK_DNS: reason = "the server name wasn’t found"; break;
    case MD_RELAY_CHECK_REFUSED: reason = "the connection was refused"; break;
    case MD_RELAY_CHECK_NETWORK: reason = "the network can’t reach the server"; break;
    case MD_RELAY_CHECK_TLS: reason = "the secure connection failed"; break;
    case MD_RELAY_CHECK_TIMEOUT: reason = "no answer in time"; break;
    case MD_RELAY_CHECK_NOT_RELAY: reason = "the server didn’t accept a relay connection"; break;
    case MD_RELAY_CHECK_FAILED: reason = "the connection failed"; break;
    }
    if (reason) {
        snprintf(out, size, "Can’t reach relay: %s", reason);
        return out;
    }
    append(out, size, "Reachable");
    if (!r->info) append(out, size, "No relay information, so hosts can’t announce here");
    else {
        append(out, size, r->auth == MD_RELAY_AUTH_REQUIRED ? "Sign-in required" : "No sign-in required");
        if (r->payment_required) append(out, size, "Payment required");
        if (r->restricted_writes) append(out, size, "Posting restricted");
        if (!r->expiration) append(out, size, "Hosts can’t announce here (no NIP-40)");
    }
    if (!r->encrypted) append(out, size, "Unencrypted");
    return out;
}

const char *md_relay_check_pending(const char *url, bool checking, char *out, size_t size) {
    if (!out || !size) return out;
    snprintf(out, size, "%s", checking ? "Checking…" : "Not checked");
    if (url && !strncmp(url, "ws://", 5)) append(out, size, "Unencrypted");
    return out;
}
