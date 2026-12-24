#ifndef MD_HOST_PRESENCE_H
#define MD_HOST_PRESENCE_H

#include "nostr.h"

/* Metadesk public host announcement; registration NIP in draft (md-84ok.24). */
enum { MD_HOST_ANNOUNCEMENT_KIND = 37474 };
#define MD_HOST_ANNOUNCEMENT_D "metadesk-host-presence"
#define MD_HOST_ANNOUNCEMENT_REFRESH 60
#define MD_HOST_ANNOUNCEMENT_TTL 180
#define MD_HOST_ANNOUNCEMENT_SKEW 30

NostrEvent *md_host_announcement_event(const char *author, int64_t now);
bool md_host_announcement_valid(const NostrEvent *ev, int64_t now);

#define MD_HOST_ANNOUNCEMENT_LIMIT 64

typedef struct {
    char author[65], id[65];
    int64_t created_at;
} MdPublicHost;

typedef struct {
    MdPublicHost hosts[MD_HOST_ANNOUNCEMENT_LIMIT];
    size_t count, complete, requested;
} MdPublicHosts;

/* Explicit, read-only history browse. No signer, no relay hints, no dialing
 * discovered hosts. Optional author is a full hex key, never a prefix. */
void md_host_announcement_browse(const MdRelayPlan *configured, const char *author,
    MdPublicHosts *out);

typedef struct MdHostAnnouncement MdHostAnnouncement;
typedef struct {
    bool enabled;
    uint64_t revision;
    const char *status;
} MdHostAnnouncementState;

MdHostAnnouncement *md_host_announcement_start(MdNostr *, MdAccountBinding *,
    bool configured_relays, void (*changed)(void *), void *data);
/* Interrupt scheduling and active work without invalidating IPC snapshots. */
void md_host_announcement_shutdown(MdHostAnnouncement *);
void md_host_announcement_stop(MdHostAnnouncement *);
MdHostAnnouncementState md_host_announcement_state(MdHostAnnouncement *);
/* NULL on success; otherwise an IPC error code. */
const char *md_host_announcement_set(MdHostAnnouncement *, uint64_t revision, bool enabled);

/* Private, ephemeral presence envelopes. Transport and policy are separate. */
enum {
    MD_PRIVATE_PRESENCE_KIND = 21059,
    MD_PRESENCE_QUERY_TTL = 10,
    MD_PRESENCE_REPLY_TTL = 300,
    MD_PRESENCE_RUMOR_MAX = 1024,
};

typedef struct {
    char nonce[33];
    char fips_node[64]; /* optional canonical npub, sealed reply only */
    bool reply;
} MdPresenceMessage;

bool md_presence_nonce(char out[33]);
char *md_presence_encode(const MdPresenceMessage *);
bool md_presence_decode(const char *, int64_t issued, int64_t now, MdPresenceMessage *);
bool md_presence_randomize_time(int64_t *out);

NostrEvent *md_presence_wrap(NostrEvent *seal, const char *recipient);
#endif
