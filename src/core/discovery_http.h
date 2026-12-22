#ifndef MD_DISCOVERY_HTTP_H
#define MD_DISCOVERY_HTTP_H

#include <stdbool.h>
#include <stdint.h>
#include <nostr-connection.h>

/* Returned document is malloc-owned. An explicit operator URL may opt out of
 * the public-address policy. Redirects are never followed. */
char *md_discovery_http_get(const char *url, const char *accept, bool public_only,
                            long timeout_ms, bool *unsafe);
char *md_discovery_http_get_cancellable(const char *url, const char *accept, bool public_only,
    long timeout_ms, bool *unsafe, bool (*cancelled)(void *), void *data);
/* How a fetch ended, for diagnostics. Only the transport classes say anything
 * about reachability; MD_HTTP_ANSWERED means a server replied with a non-200
 * (or unusable) response. */
typedef enum { MD_HTTP_OK, MD_HTTP_ANSWERED, MD_HTTP_DNS, MD_HTTP_REFUSED,
               MD_HTTP_UNREACHABLE, MD_HTTP_TLS, MD_HTTP_TIMEOUT, MD_HTTP_CANCELLED,
               MD_HTTP_BLOCKED, MD_HTTP_FAILED } MdHttpOutcome;
char *md_discovery_http_fetch(const char *url, const char *accept, bool public_only,
    long timeout_ms, bool (*cancelled)(void *), void *data, MdHttpOutcome *outcome);
bool md_discovery_public_host(const char *host, uint64_t deadline_ns);
bool md_discovery_http_init(void);
extern const NostrDialPolicy md_discovery_dial_policy;

#endif
