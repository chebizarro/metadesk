#ifndef MD_MANAGEMENT_IPC_H
#define MD_MANAGEMENT_IPC_H

/* Bounded v1 snapshot/reply, including up to 256 local deny entries. */
#define MD_MANAGEMENT_REPLY_MAX (40 * 1024)
/* Account-free endpoint for a standalone MCP host (not a Nostr identity). */
#define MD_MANAGEMENT_MCP_KEY "0000000000000000000000000000000000000000000000000000000000000000"
#include "host_access.h"
#include "nostr.h"
#include <cjson/cJSON.h>
typedef struct MdManagementIpc MdManagementIpc;
/* NULL path selects the identity-scoped runtime endpoint. Explicit paths must
 * have a canonical private owner-only parent on Unix, or use a local pipe
 * name (\\.\pipe\NAME) on Windows. Live endpoints are never replaced. */
MdManagementIpc *md_management_start(MdHostAccess *access, MdNostr *nostr,
    const char *host_key, const char *path, uint32_t supported, void (*wake)(void *), void *data);
/* On Unix both start variants may recover a refused, owner-only stale socket while
 * holding a checked owner-only lifetime flock. Live endpoints are never replaced.
 * The empty .lock file persists so concurrent starters share one lock inode. */
MdManagementIpc *md_management_start_managed(MdHostAccess *access, MdNostr *nostr,
    const char *host_key, const char *path, uint32_t supported, void (*wake)(void *), void *data);
MdManagementIpc *md_management_start_host(MdHostAccess *access, MdNostr *nostr,
    const char *host_key, const char *path, uint32_t supported, void (*wake)(void *), void *data,
    bool managed, MdAccountBinding *owner, bool configured_relays);
/* Stop nostr before joining: a pending remember may be waiting for relay OK. */
void md_management_stop(MdManagementIpc *s);
int md_management_path(const char *host_key, char *out, size_t size);
#ifdef _WIN32
/* Stop admitting commands and cancel pipe I/O before stopping the bridge. */
void md_management_quiesce(MdManagementIpc *s);
#else
/* Uses real kernel credentials; expected_uid normally geteuid(). Public for
 * credential-rejection testing without changing a test process's privileges. */
bool md_management_peer_is_user(int fd, uint64_t expected_uid);
/* Verified nonblocking descriptor for a subscription; caller owns it. */
int md_management_connect(const char *path);
#endif
/* Blocking snapshot reader; caller serializes next/close. The idle wait is
 * unbounded; after a snapshot starts, the rest of its frame is bounded.
 * NULL from next is terminal. Caller owns the snapshots. */
typedef struct MdManagementSubscription MdManagementSubscription;
MdManagementSubscription *md_management_subscribe(const char *path);
cJSON *md_management_subscription_next(MdManagementSubscription *sub);
void md_management_subscription_close(MdManagementSubscription *sub);
/* One request/reply with credential verification in both directions. */
cJSON *md_management_call(const char *path, const cJSON *request);
int md_management_features_cli(const char *path, int argc, char **argv);
/* Canonical comma-separated caps text ("none" when empty). Returns false for
 * unknown or gap bits and for a buffer that is too small; never writes past size. */
bool md_management_caps_text(uint32_t caps, char *out, size_t size);
int md_host_management_cli(const char *area, int argc, char **argv);
#endif
