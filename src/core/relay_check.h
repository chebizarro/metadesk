#ifndef MD_RELAY_CHECK_H
#define MD_RELAY_CHECK_H

#include "relay_plan.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A user-requested check of one configured relay, shared by the Managers.
 * It opens the relay's WebSocket (with the dial policy of a configured relay)
 * and reads its NIP-11 document over the same host, port and TLS. It never
 * subscribes, publishes, answers AUTH or touches a signer. */
typedef enum {
    MD_RELAY_CHECK_REACHABLE,
    MD_RELAY_CHECK_INVALID,   /* not a usable ws:// or wss:// address */
    MD_RELAY_CHECK_DNS,       /* the host name did not resolve */
    MD_RELAY_CHECK_REFUSED,   /* nothing accepts connections at the port */
    MD_RELAY_CHECK_NETWORK,   /* no route to the host */
    MD_RELAY_CHECK_TLS,       /* the secure connection failed */
    MD_RELAY_CHECK_TIMEOUT,   /* no answer before the deadline */
    MD_RELAY_CHECK_NOT_RELAY, /* a server answered but refused the WebSocket */
    MD_RELAY_CHECK_FAILED,    /* the connection failed for another reason */
    MD_RELAY_CHECK_CANCELLED,
} MdRelayReach;

typedef struct {
    MdRelayReach reach;
    bool encrypted;  /* wss:// */
    bool info;       /* a NIP-11 document was read; the fields below need it */
    MdRelayAuth auth;
    bool payment_required, restricted_writes;
    bool expiration; /* NIP-40 listed, as host announcements require */
} MdRelayCheckResult;

#define MD_RELAY_CHECK_TIMEOUT_MS 10000u

typedef struct MdRelayCheck MdRelayCheck;
MdRelayCheck *md_relay_check_new(void);
/* Thread-safe; ends a running check promptly with MD_RELAY_CHECK_CANCELLED. */
void md_relay_check_cancel(MdRelayCheck *check);
/* Only after md_relay_check_run() has returned. */
void md_relay_check_free(MdRelayCheck *check);
/* Blocks (off the UI thread) until the WebSocket handshake and NIP-11
 * request have finished, the deadline passes, or the check is cancelled. */
void md_relay_check_run(MdRelayCheck *check, const char *url, uint32_t timeout_ms,
                        MdRelayCheckResult *out);

/* NIP-11 facts from a relay information document; false if unreadable. */
bool md_relay_check_read_info(const char *json, MdRelayCheckResult *out);
/* One line for a relay row, the same on every platform. Returns out. */
const char *md_relay_check_describe(const MdRelayCheckResult *result, char *out, size_t size);
/* The line shown before a check finishes. */
const char *md_relay_check_pending(const char *url, bool checking, char *out, size_t size);

#endif
