/*
 * metadesk — stream.h
 * TCP stream transport with MdPacketHeader framing.
 *
 * Provides server (listen/accept) and client (connect) TCP sockets
 * with packet-level send/receive using the wire format from packet.h.
 *
 * Design:
 *   - Blocking I/O with per-packet timeouts (simplest for Phase 1)
 *   - The server accepts a single client (1:1 session model)
 *   - All data is framed with 16-byte MdPacketHeader + payload
 *   - Latency tracking via packet timestamps
 *
 * Port 7700 per spec §4.3. In Phase 1, TCP over localhost or LAN.
 * In Phase 2, TCP over FIPS TUN (fd00::/8 addresses).
 */
#ifndef MD_STREAM_H
#define MD_STREAM_H

#include "packet.h"
#include "md_socket_types.h"
#include "session.h"
#include "fips_addr.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Forward-declare OpenSSL types to avoid pulling in the full header. */
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;

#ifdef __cplusplus
extern "C" {
#endif

/* Default port per spec §4.3 */
#define MD_STREAM_PORT 7700

/* Maximum payload size (sanity limit: 16 MB) */
#define MD_STREAM_MAX_PAYLOAD (16 * 1024 * 1024)

/* Opaque stream context (wraps a connected TCP socket) */
typedef struct MdStream MdStream;

/* Opaque server context (listening socket) */
typedef struct MdStreamServer MdStreamServer;

/* Latency statistics */
typedef struct {
    uint32_t last_rtt_ms;      /* last measured round-trip time     */
    uint32_t avg_rtt_ms;       /* exponential moving average RTT    */
    uint64_t bytes_sent;       /* total bytes sent                  */
    uint64_t bytes_recv;       /* total bytes received              */
    uint32_t packets_sent;
    uint32_t packets_recv;
} MdStreamStats;

/* ── Server API ──────────────────────────────────────────────── */

/* TLS configuration for stream server/client.
 * Pass NULL for low-level plaintext use. Negotiated host/client sessions use
 * pinned TLS on both direct TCP and FIPS; never pass NULL for those sessions.
 * The server generates a self-signed cert at startup if
 * cert_path/key_path are NULL. */
typedef struct {
    bool         enabled;      /* true to enable TLS on this stream       */
    const char  *cert_path;    /* PEM certificate path (server, optional) */
    const char  *key_path;     /* PEM private key path (server, optional) */
    const char  *cert_sha256;  /* client: exact lowercase SHA-256 DER cert pin, checked before I/O */
    bool         verify_peer;  /* client: verify server certificate       */
} MdStreamTlsConfig;

/* Create a TCP server listening on the given port (IPv6 + IPv4 dual-stack).
 * bind_addr: NULL for any address, or a specific address string.
 * tls: TLS configuration, or NULL for plaintext.
 * Returns NULL on failure. */
MdStreamServer *md_stream_server_create_tls(const char *bind_addr, uint16_t port,
                                            const MdStreamTlsConfig *tls);

/* Convenience: create a plaintext TCP server (no TLS). */
MdStreamServer *md_stream_server_create(const char *bind_addr, uint16_t port);

/* A source of already-connected stream sockets that is not a TCP listener
 * (an embedded FIPS node's listener, for example). */
#define MD_STREAM_PEER_MAX 96
typedef struct {
    /* Wait up to timeout_ms (0: until one arrives) for the next connection.
     * Returns its connected socket, which the server then owns, or -1 on
     * timeout or failure. May write a NUL-terminated peer label into
     * peer[peer_len]; md_stream_peer() reports it. */
    MdSocket (*accept)(void *ctx, uint32_t timeout_ms, char *peer, size_t peer_len);
    /* Releases ctx when the server is destroyed; may be NULL. */
    void (*close)(void *ctx);
    void *ctx;
} MdStreamAcceptor;

/* Create a server whose connections come from `acceptor` (copied) instead of
 * a TCP listener. `port` is only what md_stream_server_port() reports. TLS is
 * as for md_stream_server_create_tls(). On failure returns NULL and does not
 * call acceptor->close. As with a TCP server, md_stream_server_destroy() must
 * not run while an accept is in progress. */
MdStreamServer *md_stream_server_create_acceptor(const MdStreamAcceptor *acceptor,
                                                 uint16_t port,
                                                 const MdStreamTlsConfig *tls);

/* Decides from a connection's origin alone (the label md_stream_peer() will
 * report) whether it may go on. Runs on the accepting thread, before any TLS
 * handshake, so a caller that is not wanted cannot occupy the accept loop
 * with one. */
typedef bool (*MdStreamPeerFilter)(void *ctx, const char *peer);

/* Install `filter` (NULL: none) for later accepts. Call it only while no
 * accept is in progress. A refused connection is closed and the accept
 * returns NULL with errno EACCES. */
void md_stream_server_set_peer_filter(MdStreamServer *srv, MdStreamPeerFilter filter, void *ctx);

/* Accept a single client connection (blocking).
 * timeout_ms: 0 = block forever, >0 = timeout in milliseconds.
 * Returns a connected MdStream, or NULL on timeout/error. */
MdStream *md_stream_server_accept(MdStreamServer *srv, uint32_t timeout_ms);

/* Drain at most one extra connection without starting a handshake.
 * timeout_ms must be positive (zero is an unbounded accept). */
void md_stream_server_reject_one(MdStreamServer *srv, uint32_t timeout_ms);

/* Where an accepted stream came from: the remote address for a TCP server,
 * the acceptor's label otherwise (the peer node's npub for an embedded FIPS
 * listener, where the mesh session has authenticated it). "" for an
 * outbound stream or an unlabelled peer. Valid for the stream's lifetime. */
const char *md_stream_peer(const MdStream *s);

/* Copy the server certificate SHA-256 digest (64 lowercase hex + NUL).
 * Returns -1 for plaintext servers. Safe while the server is alive. */
int md_stream_server_tls_fingerprint(const MdStreamServer *srv, char out[65]);

/* Actual listening port, including an ephemeral port requested with 0. */
uint16_t md_stream_server_port(const MdStreamServer *srv);

/* Destroy server socket. Does NOT close accepted streams. */
void md_stream_server_destroy(MdStreamServer *srv);

/* ── Client API ──────────────────────────────────────────────── */

/* Connect to a host. host can be an IP address or hostname.
 * timeout_ms: 0 = OS default, >0 = connect timeout.
 * Returns a connected MdStream, or NULL on failure. */
MdStream *md_stream_connect(const char *host, uint16_t port, uint32_t timeout_ms);

/* Wrap an already-connected stream socket that is not a TCP socket (one end
 * of a local stream pair), in either blocking mode. The stream owns fd from
 * here on; on failure fd is closed and NULL returned with errno set. Upgrade
 * with md_stream_start_tls(). */
MdStream *md_stream_adopt(MdSocket fd);

/* Connect to a host with TLS.
 * tls: TLS configuration (must have enabled=true).
 * cert_sha256, when set, must match before any application I/O.
 * Returns a connected + TLS-wrapped MdStream, or NULL on failure. */
MdStream *md_stream_connect_tls(const char *host, uint16_t port,
                                uint32_t timeout_ms,
                                const MdStreamTlsConfig *tls);

/* Upgrade an idle connected stream before any packet I/O. TLS must be enabled.
 * Intended for negotiated certificate pins; CA/hostname verification requires
 * md_stream_connect_tls(), which also knows the dialed hostname.
 * On failure closes the transport, caller still destroys the stream. */
int md_stream_start_tls(MdStream *s, uint32_t timeout_ms, const MdStreamTlsConfig *tls);

/* ── Stream I/O ──────────────────────────────────────────────── */

/* Send a framed packet (header + payload) over the stream.
 * Blocks until all bytes are written or an error occurs.
 * Returns 0 on success, -1 on error. */
int md_stream_send(MdStream *s, uint8_t type, uint32_t seq,
                   const uint8_t *payload, uint32_t payload_len);

/* One monotonic deadline for the entire packet, including partial progress.
 * Invalid arguments do not write; any I/O failure or expiry closes the stream. */
int md_stream_send_until(MdStream *s, uint8_t type, uint32_t seq,
                         const uint8_t *payload, uint32_t payload_len,
                         uint64_t deadline_ms);

/* Application writer: close after 2 s plus four measured RTTs (up to 6 s
 * total) without write progress. Same failure/close contract as send_until. */
#define MD_STREAM_WRITE_STALL_MS 2000u
int md_stream_send_progress(MdStream *s, uint8_t type, uint32_t seq,
                            const uint8_t *payload, uint32_t payload_len);

/* Install before starting the send owner. Called by that owner once per
 * packet under sustained write pressure, without holding the TLS mutex. */
typedef void (*MdStreamWritePressure)(void *);
void md_stream_set_write_pressure(MdStream *s, MdStreamWritePressure cb, void *data);

/* Send an already encoded video-clock feature immediately before its frame.
 * TLS may carry both application packets in one record. */
int md_stream_send_stamped_video(MdStream *s, uint32_t stamp_seq,
    const uint8_t *stamp, uint32_t stamp_len, uint32_t seq,
    const uint8_t *data, uint32_t size);

/* Writer: send bytes [offset, offset+count) from a negotiated video frame.
 * Passing size=offset=count=0 aborts a frame already in progress. */
int md_stream_send_video_chunk(MdStream *s, uint32_t seq, const uint8_t *data,
                              uint32_t size, uint32_t offset, uint32_t count);

/* Viewer: enable receive-side reassembly only after validating the bind ACK. */
void md_stream_enable_video_chunks(MdStream *s);

/* Limit queued kernel data before starting the application writer. */
int md_stream_limit_send_backlog(MdStream *s);

/* Writer-only: bound local TCP backlog when sending negotiated fragments. */
/* bulk restores the baseline send buffer; chunk_bytes is zero when sending
 * a bulk packet rather than video. Called only by the writer. */
/* Payload room for a scavenger write; called only by the stream writer. */
size_t md_stream_file_room(void *stream);
void md_stream_budget_video_backlog(MdStream *s, uint32_t bitrate, uint32_t rtt_ms,
                                   uint32_t chunk_bytes, bool bulk);

/* Receive a framed packet from the stream.
 * Blocks until a complete packet is available, timeout, or error.
 * On success: fills hdr, allocates *payload_out (caller must free).
 * timeout_ms: 0 = block forever, >0 = timeout.
 * Returns 0 on success, -1 on error, 1 on timeout. */
int md_stream_recv(MdStream *s, MdPacketHeader *hdr,
                   uint8_t **payload_out, uint32_t timeout_ms);

/* Viewer receive lane. Use consistently from the first streaming receive.
 * If *video_ref is non-NULL, payload aliases that ref and must not be freed
 * separately. Otherwise the normal malloc ownership contract applies. */
int md_stream_recv_video_ref(MdStream *s, MdPacketHeader *hdr, uint8_t **payload_out,
                             struct AVBufferRef **video_ref, uint32_t timeout_ms);

/* Host candidate gate. First packet must be a bounded SESSION_INFO bind.
 * Consumes the session reservation once, sends a secret-free authoritative
 * acceptance ACK, then attaches the grant to this stream. On failure closes
 * the transport (caller still destroys the object). Single host-thread use. */
int md_stream_accept_binding(MdStream *s, MdSession *session);
/* Commit must verify and consume the proof, returning zero only if the exact
 * ACK mask is authorized. It runs after the bounded receive, before any ACK,
 * and must check the absolute monotonic bind deadline at the commit point. */
typedef int (*MdStreamBindCommit)(MdSession *, const uint8_t *, size_t, uint64_t deadline_ms, void *);
int md_stream_accept_binding_commit(MdStream *s, MdSession *session,
                                    MdStreamBindCommit commit, void *data);
bool md_stream_has_capability(const MdStream *s, uint32_t capabilities);
/* Close the connection and wake readiness waits without destroying the stream; the caller must join
 * its I/O owners before destroying it. Also rejects an unbound candidate. */
/* Start once, after bind, before publishing the stream to I/O workers.
 * Complete recognized packets and bound TLS payload progress renew the
 * silence deadline, with an absolute cap per partial frame. Destroy joins
 * the watchdog; close may still be called by any I/O owner. */
int md_stream_start_liveness(MdStream *s);
bool md_stream_silence_expired(const MdStream *s);
void md_stream_close(MdStream *s);
/* Close with a reason. The first reason recorded on a stream wins: the
 * transport records its own (peer EOF, write stall, invalid header,
 * silence), and a bare md_stream_close() records "closed locally". Both
 * peers log md_stream_close_reason() when a session ends, so a drop is
 * never silent. NULL until the stream is closed. */
void md_stream_close_because(MdStream *s, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
const char *md_stream_close_reason(const MdStream *s);

/* Send a ping packet. Records send timestamp for RTT measurement. */
int md_stream_send_ping(MdStream *s);

/* Check if a received packet is a pong and update RTT stats.
 * Call after md_stream_recv() with a PONG packet. */
void md_stream_handle_pong(MdStream *s, const MdPacketHeader *hdr);

/* Get current stream statistics. */
uint32_t md_stream_avg_rtt_ms(const MdStream *s);
/* Smoothed RTT above the session minimum; false before the first sample. */
bool md_stream_rtt_queue_ms(const MdStream *s, uint32_t *delay_ms);
void md_stream_get_stats(const MdStream *s, MdStreamStats *stats);

/* Get the file descriptor (for poll/select integration). */
MdSocket md_stream_get_fd(const MdStream *s);

/* Check if the stream is still connected. */
bool md_stream_is_connected(const MdStream *s);

/* Check if the stream has TLS enabled. */
bool md_stream_is_tls(const MdStream *s);

/* Close and destroy a stream. */
void md_stream_destroy(MdStream *s);

/* ── FIPS-aware connect ───────────────────────────────────────── */

/* Connect to a host via FIPS mesh.
 * npub: Nostr public key (bech32, e.g. "npub1abc...")
 *
 * Resolution order:
 *   1. DNS lookup "npub1xxx.fips" (primes FIPS identity cache)
 *   2. Fall back to direct fd00::/8 address computation
 *   3. TCP connect to the resolved IPv6 via fips0 TUN
 *
 * Returns a connected MdStream, or NULL on failure. */
MdStream *md_stream_connect_fips(const char *npub, uint16_t port,
                                 uint32_t timeout_ms);

/* ── Timestamp utility ───────────────────────────────────────── */

/* Get current time in milliseconds (monotonic clock). */
uint32_t md_stream_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* MD_STREAM_H */
