/*
 * metadesk — fips_embed.h
 * An in-process FIPS node (nostrc libfipsnode): the FIPS path with no fipsd
 * daemon, no TUN device and no privilege.
 *
 * Streams are TCP over the node's fd00::/8 address, byte-identical to what a
 * TUN-mode fipsd carries, so the peer may run either mode and the metadesk
 * stream protocol and pinned TLS are unchanged. This module sits beside
 * fips_control.c (the external daemon's control socket); a session uses one
 * or the other.
 *
 * One node per process (a libfipsnode constraint). Built only with the
 * `fips_embedded` option; without it md_fips_embed_supported() is false and
 * md_fips_embed_start() fails with ENOTSUP.
 */
#ifndef MD_FIPS_EMBED_H
#define MD_FIPS_EMBED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fips_control.h"
#include "stream.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MD_FIPS_EMBED_NPUB_MAX 64
#define MD_FIPS_EMBED_IPV6_MAX 46

typedef struct MdFipsEmbed MdFipsEmbed;

typedef struct {
    /* The node's identity: a 32-byte secp256k1 secret key, copied and wiped by
     * the library. NULL: a fresh identity for this run. */
    const uint8_t *secret_key;
    /* Node configuration in fipsd's YAML: transports, peers, node.rendezvous.
     * The tun, dns, node.control and node.native_api sections are ignored by
     * the library. Required. */
    const char *yaml;
    /* The only directory the node reads files from (peer ACL files
     * peers.allow, peers.deny, hosts). NULL: none. */
    const char *state_dir;
} MdFipsEmbedConfig;

/* Whether this build carries the embedded node. */
bool md_fips_embed_supported(void);

/* The choice --fips-mode auto makes: true to run the embedded node, false to
 * use the external daemon. The daemon wins when one answers show_status on
 * its control socket (control_socket NULL: the default path) within
 * timeout_ms: a user who runs fipsd, with its TUN, has chosen it. Otherwise
 * the embedded node is used if this build has one. `why` receives one line
 * saying which and why. The embedded node has its own key (md-yqcl.7), so
 * neither choice puts an identity on the mesh twice. */
bool md_fips_embed_auto(const char *control_socket, uint32_t timeout_ms, char *why, size_t why_len);

/* Create and start a node. Returns it running (possibly degraded: a
 * configured transport is missing; see the log), or NULL with errno set and a
 * description in err when err_len is not 0. EBUSY: this process already runs
 * a node. ENOTSUP: built without the embedded node. */
MdFipsEmbed *md_fips_embed_start(const MdFipsEmbedConfig *config,
                                 char *err, size_t err_len);

/* How md_fips_embed_open() finds the node's key and configuration. */
typedef struct {
    /* "host" or "client": names the node's key and its default state
     * directory. Required. */
    const char *role;
    /* A fipsd YAML file that replaces the built-in configuration (static
     * peers, other transports, LAN discovery). NULL: the built-in one, from
     * md_fips_embed_default_yaml() and the lists below. Any node.identity in
     * the file is overridden by the stored key. */
    const char *config_path;
    /* Holds the node key and the peer ACL files. NULL: the default
     * md_fips_node_default_dir(role). */
    const char *state_dir;
    /* For the built-in configuration only: the relays metadesk already uses
     * for this account's signaling, and the STUN servers the user chose. */
    const char *const *relays;
    size_t relay_count;
    const char *const *stun_servers;
    size_t stun_count;
} MdFipsEmbedOpen;

#define MD_FIPS_EMBED_RELAYS_MAX 16
#define MD_FIPS_EMBED_STUN_MAX 8

/* The built-in configuration: one UDP transport on any free port, found by
 * its counterpart through the Nostr rendezvous on `relays`, with policy
 * configured_only and no peers. Such a node links with nobody until
 * md_fips_embed_admit() names a counterpart. `stun` is how the node learns
 * the address it advertises; without one it has nothing to advertise, so at
 * least one is required, and none is built in. Returns the YAML (free()), or
 * NULL with errno EINVAL and the reason in err: no relay, no STUN server, too
 * many, or a URL that is not ws://, wss:// or stun: followed by plain URL
 * characters. */
char *md_fips_embed_default_yaml(const char *const *relays, size_t relay_count,
                                 const char *const *stun, size_t stun_count,
                                 char *err, size_t err_len);

/* Start the node this user runs for open->role, with its own key from
 * md_fips_node_key_open(). Returns as md_fips_embed_start(). */
MdFipsEmbed *md_fips_embed_open(const MdFipsEmbedOpen *open, char *err, size_t err_len);

/* Name the one node this node meets over the rendezvous: the counterpart of
 * the session being set up. It replaces the node named before; NULL names
 * nobody. The node then follows that peer's advert and answers its traversal
 * offers, and stops answering the previous peer's (a link already up is not
 * cut; it is not redialled once lost). In effect on return. 0, or an errno
 * value: EINVAL (not an npub, or this node's own), EAGAIN (the node stayed
 * busy for a second), ENETDOWN (the node is stopping, or its rendezvous has
 * failed: see md_fips_embed_wait_rendezvous()), ENOSPC, ENOMEM. A failure never admits
 * anyone: either the previous node is still the one named (its release
 * failed, and the next call tries that again first) or nobody is.
 * A node without the Nostr rendezvous (a --fips-config that does not enable
 * it, or Windows, where libfipsnode has none yet) reaches only the peers its
 * configuration lists: there this returns 0 and changes nothing. */
int md_fips_embed_admit(MdFipsEmbed *node, const char *npub);

/* Stop gracefully (data already written on open streams is delivered first)
 * and free the node. Before calling it, destroy the servers from
 * md_fips_embed_listen() and make sure no other thread is still inside a
 * call on this node (a readiness wait, a connect): nothing here cancels
 * them, so give those calls timeouts. Streams still open read end of stream
 * afterwards. NULL is a no-op. */
void md_fips_embed_stop(MdFipsEmbed *node);

/* Host shutdown: consume the node and its last server, after all application
 * stream/accept owners have stopped. Stop the runtime before releasing that
 * listener to avoid a synchronous unlisten against the running stack.
 * With a NULL node this just destroys the (ordinary TCP) server. */
void md_fips_embed_stop_with_listener(MdFipsEmbed *node, MdStreamServer *server);

/* The running node's identity. Either output may be NULL. 0, or -1. */
int md_fips_embed_identity(MdFipsEmbed *node,
                           char npub[MD_FIPS_EMBED_NPUB_MAX],
                           char ipv6[MD_FIPS_EMBED_IPV6_MAX]);

/* Wait until a stream to peer_npub can flow, for at most timeout_ms (0: one
 * snapshot, no waiting). Woken by the node's events; never polls on a timer.
 * Results mirror md_fips_control_wait_peer_ready(): READY, CONVERGING (the
 * node knows the peer but has no usable route yet), NOT_FOUND (the node knows
 * nothing about it) or ERROR (the node stopped, or a bad npub). Waiting
 * callers are served one at a time: a second one first waits for the first
 * to return, then for what is left of its own timeout. Snapshots (timeout 0)
 * never wait. */
MdFipsPeerReadinessState md_fips_embed_wait_peer_ready(MdFipsEmbed *node,
                                                       const char *peer_npub,
                                                       uint32_t timeout_ms,
                                                       MdFipsPeerReadiness *out);

/* How the node's Nostr rendezvous is doing (md-yqcl.14): whether the node
 * built from the built-in configuration can be found at all. */
typedef enum {
    MD_FIPS_RENDEZVOUS_UNKNOWN = 0, /* no node, or a libfipsnode that does not say (before ABI 5) */
    MD_FIPS_RENDEZVOUS_NONE,        /* the node's configuration has no Nostr rendezvous */
    MD_FIPS_RENDEZVOUS_CONNECTING,  /* no relay is live yet or now; one may become so */
    MD_FIPS_RENDEZVOUS_UP,          /* live on a relay */
    MD_FIPS_RENDEZVOUS_FAILED,      /* not for this run: no configured relay can serve it */
} MdFipsRendezvousState;

typedef struct {
    MdFipsRendezvousState state;
    unsigned relays;        /* configured */
    unsigned relays_usable; /* ... whose NIP-11 document allows the rendezvous */
    unsigned relays_live;   /* ... connected and subscribed */
    bool advert_published;  /* a relay accepted the node's address advert */
} MdFipsRendezvous;

/* True when counterparts can find this node now: it is live on a relay and
 * a relay has accepted its address advert. That is discoverability, not
 * proof that a given peer can connect. */
bool md_fips_rendezvous_reachable(const MdFipsRendezvous *r);

/* Wait, for at most timeout_ms (0: one snapshot), until the rendezvous is
 * reachable or has failed; NONE and UNKNOWN return at once, and UNKNOWN is
 * also the answer for a node that is not running or whose events cannot be
 * waited on. Woken by the node's events. Waiting callers take turns with
 * those of md_fips_embed_wait_peer_ready(): the timeout starts counting
 * before the turn is had, but a turn held by another caller is not cut
 * short, so keep waits short where another thread may be waiting.
 * Returns the state, with the counts in *out when it is not NULL. */
MdFipsRendezvousState md_fips_embed_wait_rendezvous(MdFipsEmbed *node, uint32_t timeout_ms,
                                                    MdFipsRendezvous *out);

/* One sentence for the user about *r, with what to do about it when it is
 * not working. Returns buf. */
const char *md_fips_rendezvous_describe(const MdFipsRendezvous *r, char *buf, size_t len);

/* The libfipsnode ABI this build was compiled against; 0 without the
 * embedded node. */
unsigned md_fips_embed_abi(void);

/* Whether the loaded library and platform support the LAN API. This does
 * not probe multicast permissions or network availability. */
bool md_fips_embed_lan_supported(void);

/* A browse-only node; no identity, mesh, responder or automatic dialing. */
MdFipsEmbed *md_fips_embed_lan_browser(void);

#define MD_FIPS_LAN_NODES 64
#define MD_FIPS_LAN_ENDPOINTS 4
#define MD_FIPS_LAN_UNAVAILABLE "LAN discovery unavailable"
typedef struct {
    uint8_t address[16];
    uint32_t scope_id;
    uint16_t port;
    uint8_t address_len;
} MdFipsLanEndpoint;
typedef struct {
    uint64_t generation;
    size_t count;
    struct {
        char npub[MD_FIPS_EMBED_NPUB_MAX];
        size_t count;
        MdFipsLanEndpoint endpoints[MD_FIPS_LAN_ENDPOINTS];
    } nodes[MD_FIPS_LAN_NODES];
} MdFipsLanSnapshot;

/* Watch, but never read or close, the borrowed descriptor on one UI owner.
 * Call read on startup and on wake: it drains the queue then copies the
 * latest view (including after LAN_CHANGED and OVERFLOW). On error, discard
 * the old view. These two functions are for report-only handles. */
int md_fips_embed_lan_fd(MdFipsEmbed *browser);
int md_fips_embed_lan_read(MdFipsEmbed *browser, MdFipsLanSnapshot *out);

/* Initiate an exact-peer UDP dial, without changing admission. A NULL view
 * reads the mesh node's current LAN snapshot; an explicit copy is a hint,
 * not authority. Caller must already have authenticated the exact npub.
 * Returns an errno value (e.g. ENOENT if there is no usable LAN hint).
 * Route readiness and streams still use the standard embedded-node API. */
int md_fips_embed_lan_dial(MdFipsEmbed *node, const char *npub, const MdFipsLanSnapshot *hints);

/* Open a stream to `port` on the node `npub` (plaintext; upgrade with
 * md_stream_start_tls()). timeout_ms 0: TCP's own SYN retries bound it.
 * NULL with errno set on failure. */
MdStream *md_fips_embed_connect(MdFipsEmbed *node, const char *npub,
                                uint16_t port, uint32_t timeout_ms);

/* Listen on `port` of the node's address. The returned server is used and
 * destroyed like any other (md_stream_server_accept / _destroy): one thread
 * accepts at a time, with a timeout, and the server is destroyed only once
 * no accept is in progress and before md_fips_embed_stop(). NULL with errno
 * set on failure. */
MdStreamServer *md_fips_embed_listen(MdFipsEmbed *node, uint16_t port,
                                     const MdStreamTlsConfig *tls);

#ifdef __cplusplus
}
#endif

#endif /* MD_FIPS_EMBED_H */
