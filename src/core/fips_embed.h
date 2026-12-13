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

/* Create and start a node. Returns it running (possibly degraded: a
 * configured transport is missing; see the log), or NULL with errno set and a
 * description in err when err_len is not 0. EBUSY: this process already runs
 * a node. ENOTSUP: built without the embedded node. */
MdFipsEmbed *md_fips_embed_start(const MdFipsEmbedConfig *config,
                                 char *err, size_t err_len);

/* Start the node this user runs for `role` ("host" or "client"): its own
 * key from md_fips_node_key_load() in state_dir (NULL: the default
 * md_fips_node_default_dir(role), which also holds the node's peer ACL
 * files), configured by the fipsd YAML file at config_path. Required for
 * now: with no peers or rendezvous configured a node can reach nobody, and
 * the built-in discovery defaults are md-yqcl.3. Any node.identity in the
 * file is overridden by the stored key. Returns as md_fips_embed_start(). */
MdFipsEmbed *md_fips_embed_open(const char *role, const char *config_path,
                                const char *state_dir, char *err, size_t err_len);

/* Stop gracefully (data already written on open streams is delivered first)
 * and free the node. Before calling it, destroy the servers from
 * md_fips_embed_listen() and make sure no other thread is still inside a
 * call on this node (a readiness wait, a connect): nothing here cancels
 * them, so give those calls timeouts. Streams still open read end of stream
 * afterwards. NULL is a no-op. */
void md_fips_embed_stop(MdFipsEmbed *node);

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
