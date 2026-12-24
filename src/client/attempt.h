/* Client-only reconnect policy. All timestamps share a monotonic ms clock. */
#ifndef MD_CLIENT_ATTEMPT_H
#define MD_CLIENT_ATTEMPT_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

enum {
    MD_CLIENT_ANSWER_MAX_MS = 180000,
    MD_CLIENT_ROUTE_MS = 10000,
    MD_CLIENT_DIAL_MS = 1000,
    MD_CLIENT_RETRY_FIRST_MS = 500,
    MD_CLIENT_RETRY_MAX_MS = 10000,
};

typedef enum {
    MD_CLIENT_END_NONE,
    MD_CLIENT_END_REFUSED,
    MD_CLIENT_END_REVOKED,
    MD_CLIENT_END_FIPS_UNAVAILABLE,
} MdClientEndReason;

/* Session owner state, independent of the current UI/launch protocol. */
typedef struct {
    atomic_bool retrying;
    _Atomic MdClientEndReason end_reason;
} MdClientRecovery;

static inline uint32_t md_client_answer_budget(uint32_t timeout_ms) {
    return timeout_ms > MD_CLIENT_ANSWER_MAX_MS / 2 ? MD_CLIENT_ANSWER_MAX_MS : 2 * timeout_ms;
}

static inline uint32_t md_client_budget_left(uint64_t deadline, uint64_t now, uint32_t cap) {
    if (now >= deadline) return 0;
    uint64_t remaining = deadline - now;
    return remaining < cap ? (uint32_t)remaining : cap;
}

static inline uint64_t md_client_route_deadline(uint64_t answer_deadline, uint64_t receipt) {
    return receipt < answer_deadline ? receipt + MD_CLIENT_ROUTE_MS : 0;
}

static inline uint32_t md_client_retry_delay(uint32_t *upper, uint32_t (*uniform)(uint32_t)) {
    uint32_t half = *upper / 2;
    uint32_t delay = half + uniform(*upper - half + 1);
    *upper = *upper > MD_CLIENT_RETRY_MAX_MS / 2 ? MD_CLIENT_RETRY_MAX_MS : *upper * 2;
    return delay;
}

#endif
