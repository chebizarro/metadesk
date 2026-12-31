/*
 * metadesk — stream.c
 * TCP stream transport with MdPacketHeader framing.
 *
 * Uses nonblocking sockets with synchronous framed I/O. Each packet is sent as:
 *   [16-byte MdPacketHeader] [payload_len bytes of payload]
 *
 * Receive reads the header first, validates it, then reads the
 * payload in a loop until all bytes arrive (handles partial reads).
 *
 * Latency measurement: md_stream_send_ping() records its send time
 * locally (ping_send_ms) and only one ping is tracked in flight; on
 * pong receipt RTT = now - ping_send_ms, fed into an EMA. The pong's
 * own header timestamp is not used (no cross-peer echo protocol).
 *
 * Threading: one sender and one receiver may use a stream concurrently (the
 * host sends video from its capture thread while the main thread receives).
 * The fields both directions touch — connected and the traffic counters — are
 * atomics (md-9sa6); everything else belongs to one side or to the caller's
 * lock.
 *
 * TLS (md-z6nw): OpenSSL forbids two threads in one SSL object, and both
 * directions drive the same one. After the handshake a TLS stream's socket is
 * non-blocking, and ssl_mu covers each SSL_read/SSL_write together with its
 * SSL_get_error, nothing more: on SSL_ERROR_WANT_READ/WANT_WRITE the lock is
 * dropped before md_socket_poll(), so a receiver waiting for data never holds off a
 * sender, and a sender waiting for socket space never holds off a receiver.
 * Plain streams never take ssl_mu.
 */
#include "stream.h"
#include "stream_rtt_window.h"
#include <libavcodec/defs.h>
#include <libavutil/buffer.h>
#include "perf.h"
#include "feature_wire.h"
#include "md_time.h"
#include "md_socket.h"

#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#ifndef _WIN32
#include <sys/uio.h>
#ifdef __linux__
#include <sys/ioctl.h>
#include <linux/sockios.h>
#endif
#endif


#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

/* TLS via OpenSSL */
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509.h>
#include <openssl/pem.h>
#include <openssl/evp.h>
#include "log.h"
#define MD_LOG_TAG "stream"

/* ── Structures ──────────────────────────────────────────────── */

/* Relaxed atomics: each is a standalone flag or counter that publishes no
 * other data, so only the data race needs removing, not ordering added. */
#define RLX_LOAD(field) atomic_load_explicit(&(field), memory_order_relaxed)
#define RLX_STORE(field, v) atomic_store_explicit(&(field), (v), memory_order_relaxed)
#define RLX_ADD(field, v) atomic_fetch_add_explicit(&(field), (v), memory_order_relaxed)

typedef struct {
    pthread_mutex_t mu;
    pthread_t thread;
    pthread_cond_t wake;
    uint64_t deadline_ns;
    bool stop;
    atomic_bool expired;
} MdStreamLiveness;

struct MdStream {
    MdStreamLiveness *liveness;
    MdSocket          fd;
#ifdef _WIN32
    MdSocket wake_read, wake_write; /* terminal-close notification for WSAPoll */
#endif
    atomic_bool  connected;      /* cleared by whichever direction fails */
    bool         session_bound;
    uint32_t     granted_caps;
    uint32_t     send_seq;       /* monotonic sequence for sent packets    */
    MdStreamWritePressure write_pressure;
    void        *write_pressure_data;
    int          video_backlog, video_lowat, send_buffer_ceiling;

    /* One receive owner, as before; timeout returns preserve packet progress. */
    uint8_t      recv_header_buf[MD_PACKET_HEADER_SIZE];
    size_t       recv_header_bytes;
    MdPacketHeader recv_header;
    bool         recv_header_ready;
    uint8_t     *recv_payload;
    size_t       recv_payload_bytes;
    uint64_t     recv_frame_deadline_ns;
    bool         recv_video_chunks;
    MdVideoAssembly assembly;
    AVBufferPool *video_pool;
    size_t video_pool_capacity;
    AVBufferRef *recv_video_ref;
    uint8_t *chunk_scratch;
    uint64_t     assembly_deadline_ns;

    /* TLS (NULL when plaintext). ssl_mu serialises every call into ssl and
     * is never held across a wait (md-z6nw). */
    SSL         *ssl;
    pthread_mutex_t ssl_mu;

    /* Where an accepted stream came from; "" for outbound streams. */
    char         peer[MD_STREAM_PEER_MAX];

    /* Latency tracking */
    _Atomic uint32_t ping_send_ms; /* written by sender, read by receiver */
    _Atomic uint32_t last_rtt_ms;
    _Atomic uint32_t min_rtt_ms;
    MdRttWindow rtt_window; /* receiver-owned */
    _Atomic uint32_t avg_rtt_ms;     /* exponential moving average (alpha=1/8) */

    /* Counters: each written by one direction, read by md_stream_get_stats */
    _Atomic uint64_t bytes_sent;
    _Atomic uint64_t bytes_recv;
    _Atomic uint32_t packets_sent;
    _Atomic uint32_t packets_recv;

    /* First close reason: 0 none, 1 being written, 2 published. */
    atomic_int   reason_state;
    char         reason[192];
};

struct MdStreamServer {
    MdSocket          fd;        /* -1 when connections come from an acceptor */
    uint16_t     port;
    SSL_CTX     *ssl_ctx;        /* NULL when plaintext */
    MdStreamAcceptor acceptor;   /* .accept NULL for a TCP listener */
    MdStreamPeerFilter filter;   /* NULL: every origin may handshake */
    void        *filter_ctx;
};

/* ── Timestamp utility ───────────────────────────────────────── */

uint32_t md_stream_now_ms(void) {
    return (uint32_t)md_now_ms();
}

/* ── Internal helpers ────────────────────────────────────────── */

/* Record why the stream ends; only the first reason is kept. */
static void stream_note_v(MdStream *s, const char *fmt, va_list ap) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&s->reason_state, &expected, 1)) return;
    vsnprintf(s->reason, sizeof(s->reason), fmt, ap);
    atomic_store_explicit(&s->reason_state, 2, memory_order_release);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void stream_note(MdStream *s, const char *fmt, ...) {
    /* A failure seen after another owner closed is that close's echo. */
    if (!RLX_LOAD(s->connected)) return;
    va_list ap;
    va_start(ap, fmt);
    stream_note_v(s, fmt, ap);
    va_end(ap);
}

static void stream_note_errno(MdStream *s, const char *what, int err) {
    if (err == ECANCELED) return; /* another owner closed the stream */
    if (err == EPIPE || err == ECONNRESET || err == ECONNABORTED)
        stream_note(s, "peer closed the connection (%s: %s)", what, strerror(err));
    else stream_note(s, "%s failed: %s", what, err ? strerror(err) : "unknown error");
}

#ifdef _WIN32
/* Local shutdown does not wake a pending WSAPoll on Windows. A private TCP
 * pair supplies persistent readiness until the receive owner has unwound. */
static int stream_wake_init(MdStream *s) {
    MdSocket listener = -1, writer = -1, reader = -1;
    struct sockaddr_in address = {.sin_family = AF_INET};
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(address);
    listener = md_socket_open(AF_INET, SOCK_STREAM, 0);
    if (listener < 0 || md_socket_listener_reuse(listener) < 0 ||
        md_socket_bind(listener, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        md_socket_listen(listener, 1) < 0 ||
        md_socket_getname(listener, (struct sockaddr *)&address, &len) < 0)
        goto fail;
    writer = md_socket_open(AF_INET, SOCK_STREAM, 0);
    if (writer < 0 || md_socket_connect(writer, (struct sockaddr *)&address, len) < 0)
        goto fail;
    struct sockaddr_in peer, local;
    len = sizeof(peer);
    reader = md_socket_accept(listener, (struct sockaddr *)&peer, &len);
    len = sizeof(local);
    if (reader < 0 || md_socket_getname(writer, (struct sockaddr *)&local, &len) < 0)
        goto fail;
    if (peer.sin_addr.s_addr != local.sin_addr.s_addr || peer.sin_port != local.sin_port) {
        errno = EACCES;
        goto fail;
    }
    if (md_socket_nonblocking(writer, true) < 0) goto fail;
    md_socket_close(listener);
    s->wake_read = reader;
    s->wake_write = writer;
    return 0;
fail: {
    int saved = errno;
    if (listener >= 0) md_socket_close(listener);
    if (reader >= 0) md_socket_close(reader);
    if (writer >= 0) md_socket_close(writer);
    errno = saved;
    return -1;
}}
#endif

static int stream_poll(MdStream *s, short events, int timeout_ms, short *revents) {
    if (!RLX_LOAD(s->connected)) { errno = ECANCELED; return -1; }
    MdPollFd fds[] = {
        {.fd = s->fd, .events = events},
#ifdef _WIN32
        {.fd = s->wake_read, .events = POLLIN},
#endif
    };
    int rc = md_socket_poll(fds, sizeof(fds) / sizeof(fds[0]), timeout_ms);
#ifdef _WIN32
    if (fds[1].revents) { errno = ECANCELED; return -1; }
#endif
    if (!RLX_LOAD(s->connected)) { errno = ECANCELED; return -1; }
    *revents = fds[0].revents;
    return rc;
}

/* Wait, without ssl_mu, until the socket can satisfy an SSL_ERROR_WANT_*.
 * Returns 0 when ready, 1 on timeout, -1 on error or another SSL error. */
static int ssl_retry_wait(MdStream *s, int ssl_err, int timeout_ms) {
    short events;

    if (ssl_err == SSL_ERROR_WANT_READ) {
        events = POLLIN;
    } else if (ssl_err == SSL_ERROR_WANT_WRITE) {
        events = POLLOUT;
    } else {
        /* This thread's queue still holds the failed call's error. */
        unsigned long e = ERR_peek_error();
        if (ssl_err == SSL_ERROR_SYSCALL) errno = errno ? errno : EPIPE;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        else if (ERR_GET_REASON(e) == SSL_R_UNEXPECTED_EOF_WHILE_READING) errno = EPIPE;
#endif
        else {
            const char *why = e ? ERR_reason_error_string(e) : NULL;
            stream_note(s, "TLS error: %s", why ? why : "unknown");
            errno = EPROTO;
        }
        return -1;
    }

    for (;;) {
        short revents = 0;
        int pr = stream_poll(s, events, timeout_ms, &revents);
        if (pr == 0) return 1;   /* timeout */
        if (pr < 0) {
            /* Not a restart with the full budget: the caller retries the
             * SSL call and recomputes what is left of its deadline. */
            if (errno == EINTR) return 0;
            return -1;
        }
        /* Readable-at-hangup still holds the peer's last records (and its
         * close_notify); the next SSL call reports the end. */
        if (!(revents & POLLNVAL) && (revents & events))
            return 0;
        errno = EPIPE;
        return -1;
    }
}

static uint32_t write_stall_ms(const MdStream *s) {
    uint32_t rtt = RLX_LOAD(s->avg_rtt_ms);
    /* Allow four extra round trips, capped at six seconds total. */
    return MD_STREAM_WRITE_STALL_MS + 4u * (rtt < 1000u ? rtt : 1000u);
}

typedef struct {
    MdStream *stream;
    uint64_t *deadline_ms;
} WriteProgress;

/* Count bytes accepted by the transport, not just completed SSL writes.
 * One SSL_write can emit ciphertext and still return WANT_WRITE. */
static long note_tls_write(BIO *bio, int op, const char *arg, size_t len,
                           int argi, long argl, int ret, size_t *processed) {
    (void)arg; (void)len; (void)argi; (void)argl;
    if (op == (BIO_CB_WRITE | BIO_CB_RETURN) && ret > 0 && processed && *processed) {
        int saved = errno;
        WriteProgress *progress = (WriteProgress *)BIO_get_callback_arg(bio);
        uint64_t *deadline_ms = progress->deadline_ms;
        uint64_t now = (uint64_t)md_now_ms();
        /* Timely BIO writes can continue to extend the deadline within one
         * SSL_write. Once expired, later progress cannot revive it. */
        if (now < *deadline_ms) *deadline_ms = now + write_stall_ms(progress->stream);
        errno = saved;
    }
    return ret;
}

/* One SSL_read or SSL_write on a TLS stream, holding ssl_mu only for the
 * call and its SSL_get_error. The write BIO is the socket BIO (custom or
 * built-in); observe it only for the application write being timed. */
static int ssl_io(MdStream *s, bool write, void *buf, size_t len, int *ssl_err,
                  uint64_t *progress_deadline_ms) {
    const int n = len > INT_MAX ? INT_MAX : (int)len;
    pthread_mutex_lock(&s->ssl_mu);
    BIO *bio = progress_deadline_ms ? SSL_get_wbio(s->ssl) : NULL;
    WriteProgress progress = {s, progress_deadline_ms};
    if (bio) {
        BIO_set_callback_arg(bio, (char *)&progress);
        BIO_set_callback_ex(bio, note_tls_write);
    }
    ERR_clear_error(); /* SSL_get_error reads this thread's error queue */
    const int r = write ? SSL_write(s->ssl, buf, n) : SSL_read(s->ssl, buf, n);
    if (r <= 0) *ssl_err = SSL_get_error(s->ssl, r);
    if (bio) {
        BIO_set_callback_ex(bio, NULL);
        BIO_set_callback_arg(bio, NULL);
    }
    pthread_mutex_unlock(&s->ssl_mu);
    return r;
}

static int record_receive_progress(MdStream *s, uint64_t frame_deadline_ns, bool renew);

/* Read exactly n bytes, handling partial reads.
 * Uses SSL_read when TLS is active (see ssl_io), md_socket_recv otherwise.
 * timeout_ms is a deadline for the whole read, not a per-syscall
 * budget — a peer dribbling bytes cannot extend it.
 * Returns 0 on success, -1 on error/EOF, 1 on timeout. */
static int read_exact_progress(MdStream *s, uint8_t *buf, size_t n,
                               size_t *received, uint32_t timeout_ms,
                               uint64_t frame_deadline_ns) {
    size_t total = *received;
    MdSocket fd = s->fd;
    const uint64_t deadline = timeout_ms > 0
        ? (uint64_t)md_now_ms() + timeout_ms : 0;

    while (total < n) {
        int wait_ms = -1;
        if (deadline) {
            uint64_t now = (uint64_t)md_now_ms();
            if (now >= deadline)
                return 1;
            wait_ms = deadline - now > INT_MAX ? INT_MAX : (int)(deadline - now);
        }

        /* TLS: try first (OpenSSL may hold buffered records), then wait for
         * whatever the record layer asked for, with ssl_mu released. */
        if (s->ssl) {
            int err = SSL_ERROR_NONE;
            int r = ssl_io(s, false, buf + total, n - total, &err, NULL);
            if (r > 0) {
                total += (size_t)r;
                *received = total;
                if (frame_deadline_ns && record_receive_progress(s, frame_deadline_ns, true))
                    return -1;
                continue;
            }
            if (err == SSL_ERROR_ZERO_RETURN) {
                stream_note(s, "peer closed the connection (TLS close_notify)");
                return -1;  /* clean TLS close */
            }
            int wr = ssl_retry_wait(s, err, wait_ms);
            if (wr < 0) stream_note_errno(s, "receive", errno);
            if (wr != 0) return wr;
            continue;
        }

        {
            short revents = 0;
            int pr = stream_poll(s, POLLIN, wait_ms, &revents);
            if (pr == 0) return 1;   /* timeout */
            if (pr < 0) {
                if (errno == EINTR) continue;
                stream_note_errno(s, "receive", errno);
                return -1;
            }
            /* A peer that wrote and then closed reports POLLIN with POLLHUP
             * (always so on a local stream pair): read what is queued and let
             * recv() report the end of stream after it. */
            if ((revents & (POLLERR | POLLNVAL)) ||
                ((revents & POLLHUP) && !(revents & POLLIN))) {
                stream_note(s, "peer closed the connection (socket %s)",
                            revents & POLLHUP ? "hangup" : "error");
                return -1;
            }
        }

        ssize_t r = md_socket_recv(fd, buf + total, n - total, 0);
        if (r <= 0) {
            if (r < 0 && (errno == EINTR || errno == EWOULDBLOCK || errno == EAGAIN)) continue;
            if (r == 0) stream_note(s, "peer closed the connection (end of stream)");
            else stream_note_errno(s, "receive", errno);
            return -1;
        }
        total += (size_t)r;
        *received = total;
    }
    return 0;
}

/* Binding reads have a single bounded attempt and close on failure. */
static int read_exact(MdStream *s, uint8_t *buf, size_t n, uint32_t timeout_ms) {
    size_t received = 0;
    return read_exact_progress(s, buf, n, &received, timeout_ms, 0);
}

/* A TLS 1.3 write (every context here pins 1.3) never waits on a read once
 * the handshake is done. If one ever does, the receiver may consume the
 * bytes it waits for, so it re-tries the write after this slice rather
 * than wait on POLLIN for good. */
#define SSL_WRITE_WANT_READ_SLICE_MS 50

/* A zero deadline is the explicitly unbounded low-level path. */
static int write_wait_ms(uint64_t deadline_ms, int *wait_ms) {
    *wait_ms = -1;
    if (!deadline_ms) return 0;
    uint64_t now = (uint64_t)md_now_ms();
    if (now >= deadline_ms) { errno = ETIMEDOUT; return -1; }
    uint64_t left = deadline_ms - now;
    *wait_ms = left > INT_MAX ? INT_MAX : (int)left;
    return 0;
}

/* Give the writer one opportunity to shed queued work before committing
 * to disconnect. No in-flight bytes can be withdrawn from a framed stream. */
static int packet_write_wait(MdStream *s, uint64_t deadline, int *wait_ms,
                             bool *pressure_sent) {
    if (write_wait_ms(deadline, wait_ms)) return -1;
    if (pressure_sent && !*pressure_sent && s->write_pressure) {
        if (*wait_ms > 500) *wait_ms -= 500;
        else {
            *pressure_sent = true;
            s->write_pressure(s->write_pressure_data);
            return write_wait_ms(deadline, wait_ms);
        }
    }
    return 0;
}

/* Write exactly n bytes, handling partial writes.
 * Uses SSL_write when TLS is active (see ssl_io), md_socket_send otherwise. */
static int write_exact(MdStream *s, const uint8_t *buf, size_t n,
                       const uint8_t *tail, size_t tail_len,
                       uint64_t *deadline_ms, bool *pressure_sent) {
    const size_t prefix_len = n;
    n += tail_len;
    size_t total = 0;
    bool logged_stall = false;

    while (total < n) {
        if (!RLX_LOAD(s->connected)) { errno = ECANCELED; return -1; }
        int wait_ms;
        if (packet_write_wait(s, *deadline_ms, &wait_ms, pressure_sent)) {
            MD_LOG_D("write deadline after %zu of %zu bytes", total, n);
            return -1;
        }
        if (s->ssl) {
            /* A retry after WANT_WRITE passes the same buf + total and length,
             * as SSL_write requires: total only moves on success. */
            int err = SSL_ERROR_NONE;
            int w = ssl_io(s, true, (void *)(buf + total), n - total, &err,
                           pressure_sent ? deadline_ms : NULL);
            if (w <= 0) {
                if (err == SSL_ERROR_ZERO_RETURN) {
                    errno = EPIPE;
                    return -1;  /* clean TLS close */
                }
                if (err == SSL_ERROR_WANT_WRITE && !logged_stall) {
                    logged_stall = true;
                    MD_LOG_D("TLS write waiting (WANT_WRITE)");
                }
                /* Clip the wait after the SSL call (and diagnostic), not
                 * against a budget sampled before entering OpenSSL. */
                if (packet_write_wait(s, *deadline_ms, &wait_ms, pressure_sent)) return -1;
                if (err == SSL_ERROR_WANT_READ && (wait_ms < 0 || wait_ms > SSL_WRITE_WANT_READ_SLICE_MS))
                    wait_ms = SSL_WRITE_WANT_READ_SLICE_MS;
                if (ssl_retry_wait(s, err, wait_ms) < 0) return -1;
                continue;
            }
            total += (size_t)w;
        } else {
            /* A peer that closed mid-send must surface as EPIPE, not kill
             * the process: MSG_NOSIGNAL on Linux, SO_NOSIGPIPE (set in
             * stream_from_fd) on macOS/BSD. */
            const uint8_t *part = total < prefix_len ? buf + total : tail + (total - prefix_len);
            size_t left = total < prefix_len ? prefix_len - total : n - total;
            ssize_t w;
            if (total < prefix_len && tail_len) {
#ifdef _WIN32
                WSABUF vec[2] = {{(ULONG)left, (char *)part}, {(ULONG)tail_len, (char *)tail}};
                DWORD wrote = 0;
                if (WSASend(s->fd, vec, 2, &wrote, 0, NULL, NULL) == 0) w = (ssize_t)wrote;
                else {
                    int err = WSAGetLastError();
                    errno = err == WSAEWOULDBLOCK ? EWOULDBLOCK : err == WSAEINTR ? EINTR : EPIPE;
                    w = -1;
                }
#else
                struct iovec vec[2] = {{(void *)part, left}, {(void *)tail, tail_len}};
#ifdef MSG_NOSIGNAL
                struct msghdr msg = {.msg_iov = vec, .msg_iovlen = 2};
                w = sendmsg(s->fd, &msg, MSG_NOSIGNAL);
#else
                w = writev(s->fd, vec, 2);
#endif
#endif
            } else {
#ifdef MSG_NOSIGNAL
                w = md_socket_send(s->fd, part, left, MSG_NOSIGNAL);
#else
                w = md_socket_send(s->fd, part, left, 0);
#endif
            }
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                if (w < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) {
                    if (packet_write_wait(s, *deadline_ms, &wait_ms, pressure_sent) ||
                        ssl_retry_wait(s, SSL_ERROR_WANT_WRITE, wait_ms) < 0) return -1;
                    continue;
                }
                return -1;
            }
            total += (size_t)w;
            if (pressure_sent) {
                uint64_t now = (uint64_t)md_now_ms();
                if (now < *deadline_ms) *deadline_ms = now + write_stall_ms(s);
            }
        }
        if (write_wait_ms(*deadline_ms, &wait_ms)) return -1;
    }
    return 0;
}

/* Set TCP_NODELAY to minimize latency (disable Nagle's algorithm). */
static void set_tcp_nodelay(MdSocket fd) {
    int flag = 1;
    if (md_socket_setopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag)) != 0) {
        MD_LOG_W("warning: failed to set TCP_NODELAY: %s", strerror(errno));
    }
}

/* After a blocking handshake, a TLS socket goes non-blocking so that
 * ssl_io never blocks while holding ssl_mu (see the note at the top). */
static int set_nonblocking(MdSocket fd) {
    return md_socket_nonblocking(fd, true);
}

/* Create an MdStream from a connected fd (optionally with TLS, its handshake
 * done and fd already non-blocking). */
static MdStream *stream_from_socket(MdSocket fd, SSL *ssl, bool tcp) {
    /* TLS sockets are already nonblocking after the handshake. */
    if (!ssl && set_nonblocking(fd) != 0) {
        int saved = errno;
        md_socket_close(fd);
        errno = saved;
        return NULL;
    }
    MdStream *s = calloc(1, sizeof(MdStream));
    if (!s || pthread_mutex_init(&s->ssl_mu, NULL) != 0) {
        free(s);
        if (ssl) SSL_free(ssl);
        md_socket_close(fd);
        return NULL;
    }
    s->fd = fd;
    s->ssl = ssl;
    atomic_init(&s->connected, true);
    atomic_init(&s->reason_state, 0);
    atomic_init(&s->ping_send_ms, 0);
    atomic_init(&s->last_rtt_ms, 0);
    atomic_init(&s->avg_rtt_ms, 0);
    atomic_init(&s->min_rtt_ms, UINT32_MAX);
#ifdef _WIN32
    if (stream_wake_init(s) < 0) {
        if (ssl) SSL_free(ssl);
        md_socket_close(fd);
        pthread_mutex_destroy(&s->ssl_mu);
        free(s);
        return NULL;
    }
#endif
    if (tcp) set_tcp_nodelay(fd);
#ifdef SO_NOSIGPIPE
    int one = 1;
    md_socket_setopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return s;
}

static MdStream *stream_from_fd(MdSocket fd, SSL *ssl) {
    return stream_from_socket(fd, ssl, true);
}

MdStream *md_stream_adopt(MdSocket fd) {
    if (fd < 0) return NULL;
    return stream_from_socket(fd, NULL, false);
}

/* OpenSSL's socket BIO API takes int even on native Windows. Refuse a
 * non-representable handle rather than silently narrowing a Winsock SOCKET. */
static int ssl_socket_fd(MdSocket fd) {
#ifdef _WIN32
    if (fd > INT_MAX || fd < 0) {
        MD_LOG_E("TLS socket handle exceeds OpenSSL's int socket API");
        return -1;
    }
#endif
    return (int)fd;
}

#if defined(MSG_NOSIGNAL) && !defined(_WIN32)
/* OpenSSL's socket BIO writes with write(), which raises SIGPIPE when the
 * peer has gone: in the handshake, in SSL_write and in the close_notify of
 * SSL_shutdown. A library must not depend on its host ignoring that signal,
 * so TLS gets a BIO over the same socket that sends with MSG_NOSIGNAL. The
 * socket stays the stream's: the BIO never closes it. */
static int nosig_fd(BIO *b) { return (int)(intptr_t)BIO_get_data(b); }

/* A failed call asks for a retry on the transient errors OpenSSL's own
 * socket BIO accepts (not only EAGAIN: a socket whose connect has just
 * completed can still answer ENOTCONN). A read of 0 is the end of the stream
 * whatever errno still holds from an earlier call: only a result below zero
 * makes errno mean anything, and reading a leftover EAGAIN as "try again"
 * would have the caller wait on a peer that has already hung up. */
static int nosig_retry(BIO *b, ssize_t n, bool writing) {
    if (n < 0) {
        if (BIO_sock_should_retry(-1)) {
            if (writing) BIO_set_retry_write(b);
            else BIO_set_retry_read(b);
        }
    } else if (n == 0 && !writing) {
        BIO_set_flags(b, BIO_FLAGS_IN_EOF);
    }
    return (int)n;
}

static int nosig_write(BIO *b, const char *buf, int len) {
    BIO_clear_retry_flags(b);
    if (!buf || len <= 0) return 0;
    return nosig_retry(b, send(nosig_fd(b), buf, (size_t)len, MSG_NOSIGNAL), true);
}

static int nosig_read(BIO *b, char *buf, int len) {
    BIO_clear_retry_flags(b);
    if (!buf || len <= 0) return 0;
    return nosig_retry(b, recv(nosig_fd(b), buf, (size_t)len, 0), false);
}

static long nosig_ctrl(BIO *b, int cmd, long num, void *ptr) {
    (void)num;
    switch (cmd) {
    case BIO_CTRL_FLUSH:
    case BIO_CTRL_DUP:
        return 1;
    case BIO_C_GET_FD:
        if (ptr) *(int *)ptr = nosig_fd(b);
        return nosig_fd(b);
    case BIO_CTRL_EOF:
        return BIO_test_flags(b, BIO_FLAGS_IN_EOF) != 0;
    default:
        return 0;
    }
}

static int nosig_create(BIO *b) {
    BIO_set_init(b, 1);
    return 1;
}

static BIO_METHOD *g_nosig_method;
static pthread_once_t g_nosig_once = PTHREAD_ONCE_INIT;

static void nosig_method_init(void) {
    BIO_METHOD *m = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK | BIO_TYPE_DESCRIPTOR,
                                 "metadesk socket");
    if (m && BIO_meth_set_write(m, nosig_write) && BIO_meth_set_read(m, nosig_read) &&
        BIO_meth_set_ctrl(m, nosig_ctrl) && BIO_meth_set_create(m, nosig_create)) {
        g_nosig_method = m;
    } else if (m) {
        BIO_meth_free(m);
    }
}
#endif

/* Give `ssl` the socket to read and write. 0, or -1. */
static int ssl_attach(SSL *ssl, MdSocket fd) {
    int ssl_fd = ssl_socket_fd(fd);
    if (ssl_fd < 0) return -1;
#ifdef SO_NOSIGPIPE
    /* Before the handshake, which already writes. */
    int one = 1;
    md_socket_setopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#if defined(MSG_NOSIGNAL) && !defined(_WIN32)
    pthread_once(&g_nosig_once, nosig_method_init);
    BIO *bio = g_nosig_method ? BIO_new(g_nosig_method) : NULL;
    if (!bio) return -1;
    BIO_set_data(bio, (void *)(intptr_t)ssl_fd);
    SSL_set_bio(ssl, bio, bio);
    return 0;
#else
    return SSL_set_fd(ssl, ssl_fd) == 1 ? 0 : -1;
#endif
}

/* ── TLS helpers ─────────────────────────────────────────────── */

/* Generate a self-signed EC certificate + key for ephemeral TLS.
 * Used when the server has no cert_path configured. */
static SSL_CTX *tls_server_ctx_self_signed(void) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return NULL;

    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);

    /* Generate ephemeral EC key (P-256) */
    EVP_PKEY *pkey = EVP_EC_gen("prime256v1");
    if (!pkey) {
        SSL_CTX_free(ctx);
        return NULL;
    }

    /* Self-signed X509 certificate, valid for 24h */
    X509 *cert = X509_new();
    if (!cert) {
        EVP_PKEY_free(pkey);
        SSL_CTX_free(ctx);
        return NULL;
    }

    X509_NAME *name = X509_get_subject_name(cert);

    /* A failure anywhere here yields an unsigned or keyless cert that would
     * make every TLS handshake fail with an opaque error; bail loudly. */
    if (!ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) ||
        !X509_gmtime_adj(X509_get_notBefore(cert), 0) ||
        !X509_gmtime_adj(X509_get_notAfter(cert), 86400L) ||
        !X509_set_pubkey(cert, pkey) ||
        !X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                    (unsigned char *)"metadesk", -1, -1, 0) ||
        !X509_set_issuer_name(cert, name) ||
        !X509_sign(cert, pkey, EVP_sha256()) ||
        SSL_CTX_use_certificate(ctx, cert) != 1 ||
        SSL_CTX_use_PrivateKey(ctx, pkey) != 1) {
        MD_LOG_E("failed to build self-signed TLS certificate");
        X509_free(cert);
        EVP_PKEY_free(pkey);
        SSL_CTX_free(ctx);
        return NULL;
    }

    X509_free(cert);
    EVP_PKEY_free(pkey);
    return ctx;
}

static SSL_CTX *tls_server_ctx_from_files(const char *cert_path,
                                          const char *key_path) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) return NULL;

    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);

    if (SSL_CTX_use_certificate_chain_file(ctx, cert_path) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key_path, SSL_FILETYPE_PEM) != 1) {
        MD_LOG_E("failed to load TLS cert/key from %s / %s", cert_path, key_path);
        SSL_CTX_free(ctx);
        return NULL;
    }
    return ctx;
}

static SSL_CTX *tls_client_ctx(bool verify_peer) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;

    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);

    if (verify_peer) {
        SSL_CTX_set_default_verify_paths(ctx);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    } else {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    }
    return ctx;
}

static int cert_fingerprint(X509 *cert, char out[65]) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!cert || X509_digest(cert, EVP_sha256(), digest, &len) != 1 || len != 32)
        return -1;
    static const char hex[] = "0123456789abcdef";
    for (unsigned int i = 0; i < len; i++) {
        out[2 * i] = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 15];
    }
    out[64] = '\0';
    return 0;
}

/* Candidates are not published to another I/O owner until this finishes.
 * Nonblocking handshake + absolute deadline also bounds silent/slow peers. */
static int tls_handshake(SSL *ssl, MdSocket fd, bool server, uint32_t timeout_ms) {
    if (set_nonblocking(fd) != 0) return -1;
    uint64_t deadline = md_monotonic_ns() / 1000000u +
        (timeout_ms ? timeout_ms : MD_SESSION_BIND_TIMEOUT_MS);
    for (;;) {
        ERR_clear_error();
        errno = 0;
        int rc = server ? SSL_accept(ssl) : SSL_connect(ssl);
        if (rc == 1) {
            /* Yield after each accepted record so slow but progressing writes
             * refresh the inactivity budget and don't monopolize ssl_mu. */
            SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);
            return 0;
        }
        int saved = errno;
        int err = SSL_get_error(ssl, rc);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
            /* Say why: the callers only know that it failed. */
            unsigned long code = ERR_peek_last_error();
            const char *reason = code ? ERR_reason_error_string(code) : NULL;
            if (!reason) {
                if (err == SSL_ERROR_SYSCALL && saved) reason = strerror(saved);
                else if (err == SSL_ERROR_SYSCALL || err == SSL_ERROR_ZERO_RETURN)
                    reason = "the connection ended";
                else reason = "no reason given";
            }
            MD_LOG_W("TLS handshake stopped: %s", reason);
            return -1;
        }
        uint64_t now = md_monotonic_ns() / 1000000u;
        if (now >= deadline) { MD_LOG_W("TLS handshake stopped: timed out"); return -1; }
        uint64_t left = deadline - now;
        MdPollFd pfd = { .fd = fd,
            .events = err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT };
        int ready = md_socket_poll(&pfd, 1, left > INT_MAX ? INT_MAX : (int)left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return -1;
    }
}

/* ── Server API ──────────────────────────────────────────────── */

MdStreamServer *md_stream_server_create(const char *bind_addr, uint16_t port) {
    return md_stream_server_create_tls(bind_addr, port, NULL);
}

/* Set up the TLS context if requested; 0, or -1 with nothing held. */
static int server_tls_init(MdStreamServer *srv, const MdStreamTlsConfig *tls) {
    if (!tls || !tls->enabled) return 0;
    if (tls->cert_path && tls->key_path) {
        srv->ssl_ctx = tls_server_ctx_from_files(tls->cert_path, tls->key_path);
    } else {
        srv->ssl_ctx = tls_server_ctx_self_signed();
        if (srv->ssl_ctx)
            MD_LOG_I("using ephemeral self-signed TLS cert");
    }
    if (!srv->ssl_ctx) {
        MD_LOG_E("ERROR — failed to initialize TLS context");
        return -1;
    }
    MD_LOG_I("TLS enabled (TLS 1.3)");
    return 0;
}

MdStreamServer *md_stream_server_create_tls(const char *bind_addr, uint16_t port,
                                            const MdStreamTlsConfig *tls) {
    /* Create IPv6 socket with dual-stack (accepts IPv4 too) */
    MdSocket fd = md_socket_open(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0)
        return NULL;

    /* Allow address reuse */
    if (md_socket_listener_reuse(fd) != 0) { md_socket_close(fd); return NULL; }

    /* Enable dual-stack: accept both IPv4 and IPv6 */
    int v6only = 0;
    md_socket_setopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));

    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(port);

    if (bind_addr) {
        if (inet_pton(AF_INET6, bind_addr, &addr.sin6_addr) != 1) {
            struct in_addr v4_addr;
            if (inet_pton(AF_INET, bind_addr, &v4_addr) == 1) {
                memset(&addr.sin6_addr, 0, sizeof(addr.sin6_addr));
                addr.sin6_addr.s6_addr[10] = 0xff;
                addr.sin6_addr.s6_addr[11] = 0xff;
                memcpy(&addr.sin6_addr.s6_addr[12], &v4_addr, sizeof(v4_addr));
            } else {
                MD_LOG_E("invalid TCP bind address '%s': expected an IPv4 or IPv6 literal",
                         bind_addr);
                md_socket_close(fd);
                errno = EINVAL;
                return NULL;
            }
        }
    } else {
        addr.sin6_addr = in6addr_any;
    }

    if (md_socket_bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        md_socket_close(fd);
        return NULL;
    }

    if (md_socket_listen(fd, 1) < 0) {
        md_socket_close(fd);
        return NULL;
    }

    MdStreamServer *srv = calloc(1, sizeof(MdStreamServer));
    if (!srv) {
        md_socket_close(fd);
        return NULL;
    }

    srv->fd = fd;
    socklen_t bound_len = sizeof(addr);
    if (md_socket_getname(fd, (struct sockaddr *)&addr, &bound_len) != 0) {
        md_socket_close(fd);
        free(srv);
        return NULL;
    }
    srv->port = ntohs(addr.sin6_port);

    if (server_tls_init(srv, tls) != 0) {
        md_socket_close(fd);
        free(srv);
        return NULL;
    }
    return srv;
}

MdStreamServer *md_stream_server_create_acceptor(const MdStreamAcceptor *acceptor,
                                                 uint16_t port,
                                                 const MdStreamTlsConfig *tls) {
    if (!acceptor || !acceptor->accept) return NULL;
    MdStreamServer *srv = calloc(1, sizeof(MdStreamServer));
    if (!srv) return NULL;
    srv->fd = -1;
    srv->port = port;
    if (server_tls_init(srv, tls) != 0) {
        free(srv);
        return NULL;
    }
    /* Only now does the server own the acceptor: a failed create leaves
     * the caller to release its context. */
    srv->acceptor = *acceptor;
    return srv;
}

static MdSocket server_accept_socket(MdStreamServer *srv, uint32_t timeout_ms,
                                     char addr_str[MD_STREAM_PEER_MAX]) {
    MdSocket client_fd;
    if (srv->acceptor.accept) {
        return srv->acceptor.accept(srv->acceptor.ctx, timeout_ms,
                                    addr_str, MD_STREAM_PEER_MAX);
    } else {
        if (timeout_ms > 0) {
            MdPollFd pfd = { .fd = srv->fd, .events = POLLIN };
            int ret = md_socket_poll(&pfd, 1, timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms);
            if (ret <= 0 || !(pfd.revents & POLLIN))
                return -1;
        }

        struct sockaddr_in6 client_addr;
        socklen_t addr_len = sizeof(client_addr);
        client_fd = md_socket_accept(srv->fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0)
            return -1;
        inet_ntop(AF_INET6, &client_addr.sin6_addr, addr_str, MD_STREAM_PEER_MAX);
    }
    return client_fd;
}

void md_stream_server_reject_one(MdStreamServer *srv, uint32_t timeout_ms) {
    if (!srv || !timeout_ms) return;
    char peer[MD_STREAM_PEER_MAX] = "";
    MdSocket fd = server_accept_socket(srv, timeout_ms, peer);
    if (fd >= 0) md_socket_close(fd);
}

MdStream *md_stream_server_accept(MdStreamServer *srv, uint32_t timeout_ms) {
    if (!srv) return NULL;
    char addr_str[MD_STREAM_PEER_MAX] = "";
    MdSocket client_fd = server_accept_socket(srv, timeout_ms, addr_str);
    if (client_fd < 0) return NULL;
    MD_LOG_I("accepted connection from %s", addr_str[0] ? addr_str : "unnamed peer");
    if (srv->filter && !srv->filter(srv->filter_ctx, addr_str)) {
        MD_LOG_W("closed connection from %s before any handshake", addr_str[0] ? addr_str : "unnamed peer");
        md_socket_close(client_fd);
        errno = EACCES;
        return NULL;
    }

    /* TLS handshake if server has a TLS context */
    SSL *ssl = NULL;
    if (srv->ssl_ctx) {
        ssl = SSL_new(srv->ssl_ctx);
        if (!ssl) {
            md_socket_close(client_fd);
            return NULL;
        }
        if (ssl_attach(ssl, client_fd) != 0 || tls_handshake(ssl, client_fd, true, timeout_ms) != 0) {
            MD_LOG_E("TLS handshake failed for %s", addr_str);
            SSL_free(ssl);
            md_socket_close(client_fd);
            return NULL;
        }
        MD_LOG_I("TLS handshake complete (%s)", SSL_get_version(ssl));
    }

    MdStream *s = stream_from_socket(client_fd, ssl, !srv->acceptor.accept);
    if (s) snprintf(s->peer, sizeof(s->peer), "%s", addr_str);
    return s;
}

void md_stream_server_set_peer_filter(MdStreamServer *srv, MdStreamPeerFilter filter, void *ctx) {
    if (!srv) return;
    srv->filter = filter;
    srv->filter_ctx = ctx;
}

const char *md_stream_peer(const MdStream *s) { return s ? s->peer : ""; }

int md_stream_server_tls_fingerprint(const MdStreamServer *srv, char out[65]) {
    if (!out) return -1;
    out[0] = '\0';
    return srv && srv->ssl_ctx
        ? cert_fingerprint(SSL_CTX_get0_certificate(srv->ssl_ctx), out) : -1;
}

uint16_t md_stream_server_port(const MdStreamServer *srv) {
    return srv ? srv->port : 0;
}

void md_stream_server_destroy(MdStreamServer *srv) {
    if (!srv) return;
    if (srv->ssl_ctx)
        SSL_CTX_free(srv->ssl_ctx);
    if (srv->acceptor.close)
        srv->acceptor.close(srv->acceptor.ctx);
    if (srv->fd >= 0)
        md_socket_close(srv->fd);
    free(srv);
}

/* ── Client API ──────────────────────────────────────────────── */

MdStream *md_stream_connect(const char *host, uint16_t port, uint32_t timeout_ms) {
    if (!host) return NULL;

    if (md_socket_init()) return NULL;

#ifdef _WIN32
    /* Windows getaddrinfo(AF_UNSPEC) rejects IPv4-mapped numeric IPv6 even
     * though InetPton and dual-stack listeners accept it. Resolve its IPv4
     * endpoint without involving DNS. */
    struct in6_addr numeric;
    char mapped[INET_ADDRSTRLEN];
    if (inet_pton(AF_INET6, host, &numeric) == 1 && IN6_IS_ADDR_V4MAPPED(&numeric)) {
        if (!inet_ntop(AF_INET, &numeric.s6_addr[12], mapped, sizeof(mapped))) return NULL;
        host = mapped;
    }
#endif
    /* One connect budget across the resolver and every address candidate. */
    uint64_t deadline = timeout_ms ? (uint64_t)md_now_ms() + timeout_ms : 0;
    struct addrinfo hints, *res, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;     /* IPv4 or IPv6 */
    hints.ai_socktype = SOCK_STREAM;

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0)
        return NULL;

    MdSocket fd = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        if (deadline && (uint64_t)md_now_ms() >= deadline) break;
        fd = md_socket_open(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;

        /* Non-blocking connect with timeout */
        if (timeout_ms > 0) {
            if (md_socket_nonblocking(fd, true) != 0) {
                md_socket_close(fd);
                fd = -1;
                continue;
            }

            int ret = md_socket_connect(fd, rp->ai_addr, rp->ai_addrlen);
            if (ret < 0 && errno == EINPROGRESS) {
                MdPollFd pfd = { .fd = fd, .events = POLLOUT };
                uint64_t now = md_now_ms();
                uint64_t left = now < deadline ? deadline - now : 0;
                ret = left ? md_socket_poll(&pfd, 1, left > INT_MAX ? INT_MAX : (int)left) : 0;
                if (ret <= 0) {
                    md_socket_close(fd);
                    fd = -1;
                    continue;
                }
                /* Check connect result */
                int err = 0;
                socklen_t errlen = sizeof(err);
                md_socket_getopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen);
                if (err != 0) {
                    md_socket_close(fd);
                    fd = -1;
                    continue;
                }
            } else if (ret < 0) {
                md_socket_close(fd);
                fd = -1;
                continue;
            }

            /* Restore blocking mode */
            if (md_socket_nonblocking(fd, false) != 0) {
                md_socket_close(fd);
                fd = -1;
                continue;
            }
        } else {
            if (md_socket_connect(fd, rp->ai_addr, rp->ai_addrlen) < 0) {
                md_socket_close(fd);
                fd = -1;
                continue;
            }
        }

        break; /* connected */
    }

    freeaddrinfo(res);

    if (fd < 0)
        return NULL;

    return stream_from_fd(fd, NULL);
}

static int stream_start_tls(MdStream *s, const char *host, uint32_t timeout_ms,
                            const MdStreamTlsConfig *tls);

MdStream *md_stream_connect_tls(const char *host, uint16_t port,
                                uint32_t timeout_ms,
                                const MdStreamTlsConfig *tls) {
    /* First establish the TCP connection */
    MdStream *s = md_stream_connect(host, port, timeout_ms);
    if (!s) return NULL;

    if (!tls || !tls->enabled)
        return s;

    if (stream_start_tls(s, host, timeout_ms, tls) != 0) {
        md_stream_destroy(s);
        return NULL;
    }
    return s;
}

int md_stream_start_tls(MdStream *s, uint32_t timeout_ms, const MdStreamTlsConfig *tls) {
    return stream_start_tls(s, NULL, timeout_ms, tls);
}

static int stream_start_tls(MdStream *s, const char *host, uint32_t timeout_ms,
                            const MdStreamTlsConfig *tls) {
    if (!s || s->ssl || !tls || !tls->enabled || !md_stream_is_connected(s)) return -1;
    if (tls->cert_sha256 && (strlen(tls->cert_sha256) != 64 ||
        strspn(tls->cert_sha256, "0123456789abcdef") != 64)) {
        md_stream_close(s);
        return -1;
    }
    if (tls->verify_peer && !host) { md_stream_close(s); return -1; }
    /* Set up client TLS context */
    SSL_CTX *ctx = tls_client_ctx(tls->verify_peer);
    if (!ctx) {
        md_stream_close(s);
        return -1;
    }

    SSL *ssl = SSL_new(ctx);
    SSL_CTX_free(ctx); /* SSL retains a ref; ctx can be freed */
    if (!ssl) {
        md_stream_close(s);
        return -1;
    }

    if (ssl_attach(ssl, s->fd) != 0) {
        SSL_free(ssl);
        md_stream_close(s);
        return -1;
    }

    if (host) SSL_set_tlsext_host_name(ssl, host);
    if (tls->verify_peer && SSL_set1_host(ssl, host) != 1) {
        SSL_free(ssl); md_stream_close(s); return -1;
    }
    if (tls_handshake(ssl, s->fd, false, timeout_ms) != 0) {
        MD_LOG_E("TLS 1.3 handshake failed (no plaintext fallback)");
        SSL_free(ssl);
        md_stream_close(s);
        return -1;
    }

    if (tls->cert_sha256) {
        char actual[65];
        X509 *cert = SSL_get1_peer_certificate(ssl);
        int rc = cert_fingerprint(cert, actual);
        X509_free(cert);
        if (rc != 0 || CRYPTO_memcmp(actual, tls->cert_sha256, 64) != 0) {
            MD_LOG_E("TLS certificate pin mismatch; refusing stream (no token sent)");
            SSL_free(ssl);
            md_stream_close(s);
            return -1;
        }
    }
    s->ssl = ssl;
    MD_LOG_I("TLS connected (%s)", SSL_get_version(ssl));
    return 0;
}

/* ── FIPS-aware connect ──────────────────────────────────────── */

MdStream *md_stream_connect_fips(const char *npub, uint16_t port,
                                 uint32_t timeout_ms) {
    if (!npub || !md_fips_is_npub(npub))
        return NULL;

    uint64_t deadline = timeout_ms ? (uint64_t)md_now_ms() + timeout_ms : 0;
    /* Resolve npub → fd00::/8 IPv6 address.
     * md_fips_resolve tries DNS first (primes identity cache),
     * then falls back to direct computation. */
    char ipv6_str[MD_FIPS_IPV6_STRLEN];
    if (md_fips_resolve(npub, ipv6_str, sizeof(ipv6_str)) < 0) {
        MD_LOG_E("failed to resolve FIPS address for npub");
        return NULL;
    }

    MD_LOG_I("FIPS resolved %.*s... → %s", 12, npub, ipv6_str);

    /* The DNS lookup consumes the same budget as TCP connect. */
    if (deadline) {
        uint64_t now = md_now_ms();
        if (now >= deadline) return NULL;
        timeout_ms = (uint32_t)(deadline - now);
    }
    return md_stream_connect(ipv6_str, port, timeout_ms);
}

/* ── Stream I/O ──────────────────────────────────────────────── */

static int send_packet(MdStream *s, uint8_t type, uint32_t seq,
                       const uint8_t *payload, uint32_t payload_len,
                       uint64_t deadline_ms, bool progress_deadline,
                       const uint8_t *prefix, uint32_t prefix_len,
                       const uint8_t *stamp, uint32_t stamp_len, uint32_t stamp_seq) {
    if (payload_len > MD_STREAM_MAX_PAYLOAD - prefix_len) return -1;
    uint32_t wire_len = payload_len + prefix_len;
    if (!s || !RLX_LOAD(s->connected) || (payload_len && !payload) ||
        (type==MD_PKT_CLIPBOARD && payload_len>MD_CLIPBOARD_MAX_UTF8) ||
        (type==MD_PKT_FEATURE && payload_len>MD_FEATURE_PAYLOAD_MAX) ||
        (type==MD_PKT_FEATURE_AVAILABILITY && payload_len!=MD_FEATURE_AVAILABILITY_V1_SIZE) ||
        ((type==MD_PKT_SESSION_CONTROL || type==MD_PKT_SESSION_STATE) && payload_len>MD_SESSION_JSON_MAX))
        return -1;

    /* Build header */
    /* Fit the header and as much payload as possible into the first TLS
     * record. Larger legacy packets already need multiple records; their
     * remaining payload goes straight from the caller's buffer. */
    uint8_t first_record[SSL3_RT_MAX_PLAIN_LENGTH];
    MdPacketHeader hdr = {
        .version      = MD_PROTOCOL_VERSION,
        .type         = type,
        .flags        = 0,
        .payload_len  = wire_len,
        .sequence     = seq,
        .timestamp_ms = md_stream_now_ms(),
    };

    size_t lead = 0;
    if (stamp_len) {
        MdPacketHeader clock = hdr;
        clock.type = MD_PKT_FEATURE;
        clock.payload_len = stamp_len;
        clock.sequence = stamp_seq;
        if (md_packet_header_write(&clock, first_record, sizeof(first_record)) < 0) return -1;
        memcpy(first_record + MD_PACKET_HEADER_SIZE, stamp, stamp_len);
        lead = MD_PACKET_HEADER_SIZE + stamp_len;
    }
    if (md_packet_header_write(&hdr, first_record + lead, sizeof(first_record) - lead) < 0)
        return -1;

    size_t head_len = lead + MD_PACKET_HEADER_SIZE + prefix_len;
    if (prefix_len) memcpy(first_record + lead + MD_PACKET_HEADER_SIZE, prefix, prefix_len);
    if (type == MD_PKT_PING) RLX_STORE(s->ping_send_ms, hdr.timestamp_ms);
    int rc;
    bool shed = false;
    bool *pressure_sent = progress_deadline ? &shed : NULL;
    if (!s->ssl) {
        rc = write_exact(s, first_record, head_len, payload, payload_len,
                         &deadline_ms, pressure_sent);
    } else {
        size_t first = sizeof(first_record) - head_len;
        if (first > payload_len) first = payload_len;
        if (first) memcpy(first_record + head_len, payload, first);
        rc = write_exact(s, first_record, head_len + first, NULL, 0,
                         &deadline_ms, pressure_sent);
        if (!rc && first < payload_len)
            rc = write_exact(s, payload + first, payload_len - first, NULL, 0,
                             &deadline_ms, pressure_sent);
    }
    if (rc < 0) {
        int err = errno;
        if (err == ETIMEDOUT)
            stream_note(s, "send stalled: the peer read nothing for %u ms (packet type 0x%02x, %u bytes)",
                        progress_deadline ? write_stall_ms(s) : 0u, type, wire_len);
        else {
            char what[48];
            snprintf(what, sizeof(what), "send of packet type 0x%02x", type);
            stream_note_errno(s, what, err);
        }
        md_stream_close(s);
        return -1;
    }

    RLX_ADD(s->bytes_sent, (uint64_t)MD_PACKET_HEADER_SIZE + wire_len + lead);
    RLX_ADD(s->packets_sent, stamp_len ? 2 : 1);
    return 0;
}

int md_stream_send(MdStream *s, uint8_t type, uint32_t seq,
                   const uint8_t *payload, uint32_t payload_len) {
    return send_packet(s, type, seq, payload, payload_len, 0, false, NULL, 0, NULL, 0, 0);
}

int md_stream_send_until(MdStream *s, uint8_t type, uint32_t seq,
                         const uint8_t *payload, uint32_t payload_len,
                         uint64_t deadline_ms) {
    if (!deadline_ms) return -1;
    return send_packet(s, type, seq, payload, payload_len, deadline_ms, false, NULL, 0, NULL, 0, 0);
}

int md_stream_send_progress(MdStream *s, uint8_t type, uint32_t seq,
                            const uint8_t *payload, uint32_t payload_len) {
    if (!s) return -1;
    uint64_t started = type == MD_PKT_VIDEO_FRAME ? MD_PERF_START() : 0;
    int rc = send_packet(s, type, seq, payload, payload_len,
                         (uint64_t)md_now_ms() + write_stall_ms(s), true, NULL, 0, NULL, 0, 0);
    if (!rc) MD_PERF_END(video_send, started);
    return rc;
}

int md_stream_send_stamped_video(MdStream *s, uint32_t stamp_seq,
    const uint8_t *stamp, uint32_t stamp_len, uint32_t seq,
    const uint8_t *data, uint32_t size) {
    if (!s || !stamp || !stamp_len || stamp_len > MD_FEATURE_PAYLOAD_MAX ||
        size > MD_STREAM_MAX_PAYLOAD || (size && !data)) return -1;
    if (!s->ssl || (uint64_t)stamp_len + size + 2 * MD_PACKET_HEADER_SIZE > SSL3_RT_MAX_PLAIN_LENGTH) {
        if (md_stream_send_progress(s, MD_PKT_FEATURE, stamp_seq, stamp, stamp_len)) return -1;
        return md_stream_send_progress(s, MD_PKT_VIDEO_FRAME, seq, data, size);
    }
    uint64_t started = MD_PERF_START();
    int rc = send_packet(s, MD_PKT_VIDEO_FRAME, seq, data, size,
        (uint64_t)md_now_ms() + write_stall_ms(s), true, NULL, 0, stamp, stamp_len, stamp_seq);
    if (!rc) MD_PERF_END(video_send, started);
    return rc;
}

int md_stream_send_video_chunk(MdStream *s, uint32_t seq, const uint8_t *data,
                               uint32_t size, uint32_t offset, uint32_t count) {
    if (!s || offset > size || count > size - offset || size > MD_VIDEO_CHUNK_FRAME_MAX ||
        count > MD_VIDEO_CHUNK_MAX - MD_VIDEO_CHUNK_PREFIX || (size && (!data || !count))) return -1;
    uint8_t prefix[MD_VIDEO_CHUNK_PREFIX];
    md_video_chunk_prefix(prefix, size, offset);
    return send_packet(s, MD_PKT_VIDEO_CHUNK, seq, data ? data + offset : NULL, count,
        (uint64_t)md_now_ms() + write_stall_ms(s), true, prefix, sizeof(prefix), NULL, 0, 0);
}

void md_stream_set_write_pressure(MdStream *s, MdStreamWritePressure cb, void *data) {
    s->write_pressure = cb;
    s->write_pressure_data = data;
}

int md_stream_limit_send_backlog(MdStream *s) {
    if (!s) return -1;
#ifdef TCP_NOTSENT_LOWAT
    int lowat = 128 * 1024;
    int lowat_rc = md_socket_setopt(s->fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
#ifndef __APPLE__
    if (!lowat_rc) return 0;
#else
    /* Darwin's option gates writability notifications, not send(). Keep
     * the send-buffer cap for video/audio contention. */
    (void)lowat_rc;
#endif
#endif
    /* Use a send-buffer cap on other stacks. Darwin's low-water option
     * describes notification, not a hard send-buffer cap. Darwin counts
     * SO_SNDBUF directly; 128 KiB fits about one second at 1 Mbit/s and
     * can drain in time even when readiness is delivered in batches. */
#if defined(__APPLE__) || defined(__linux__)
    /* Linux doubles SO_SNDBUF requests, so its fallback is 256 KiB
     * of kernel accounting (including socket bookkeeping). */
    int size = 128 * 1024;
#else
    int size = 256 * 1024;
#endif
    int current;
    socklen_t len = sizeof(current);
    if (md_socket_getopt(s->fd, SOL_SOCKET, SO_SNDBUF, &current, &len) != 0)
        return -1;
#ifdef __linux__
    int cap = size * 2;
#else
    int cap = size;
#endif
    /* This is a cap, not a minimum. In particular, Darwin socketpairs can
     * accept more than the peer's receive high water if we enlarge SO_SNDBUF,
     * but POLLOUT then waits for that excess to drain before reporting room.
     * Keep the native socketpair buffers balanced. */
    s->send_buffer_ceiling = current < cap ? current : cap;
    if (current <= cap) return 0;
    return md_socket_setopt(s->fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
}

void md_stream_budget_video_backlog(MdStream *s, uint32_t bitrate, uint32_t rtt_ms,
                                   uint32_t chunk_bytes, bool bulk) {
#ifdef TCP_NOTSENT_LOWAT
    int lowat = (int)(chunk_bytes * 2);
    if (chunk_bytes && lowat != s->video_lowat) {
        s->video_lowat = lowat;
        md_socket_setopt(s->fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
    }
#else
    (void)chunk_bytes;
#endif
    /* Darwin's low-water option only gates readiness; pure A/V needs a
     * bounded send buffer. Bulk shares this socket and cannot be sized
     * from video bitrate, so restore the full baseline while it runs. */
    if (!s->send_buffer_ceiling) return;
    uint64_t bytes = (uint64_t)bitrate * (rtt_ms > 20 ? rtt_ms : 20) / 8000;
    bytes += chunk_bytes * 2;
    if (bytes > 128 * 1024) bytes = 128 * 1024;
    int cap = (int)((bytes + 16383) / 16384) * 16384;
#ifdef __linux__
    cap *= 2;
#endif
    if (bulk || cap > s->send_buffer_ceiling) cap = s->send_buffer_ceiling;
    if (s->video_backlog != cap) {
        s->video_backlog = cap;
#ifdef __linux__
        cap /= 2;
#endif
        md_socket_setopt(s->fd, SOL_SOCKET, SO_SNDBUF, &cap, sizeof(cap));
    }
}

size_t md_stream_file_room(void *stream) {
    MdStream *s = stream;
#ifdef SIOCOUTQNSD
    int unsent = 0;
    if (ioctl(s->fd, SIOCOUTQNSD, &unsent) == 0)
        return unsent == 0 ? MD_FEATURE_PAYLOAD_MAX : 0;
#endif
#if defined(__APPLE__) && defined(TCP_CONNECTION_INFO)
    struct tcp_connection_info info = {0};
    socklen_t len = sizeof(info);
    if (md_socket_getopt(s->fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &len) == 0) {
        /* Darwin reports in-flight plus unsent bytes. On a WAN, use the
         * smaller TCP window as an upper bound on flight, reserving space
         * for the next chunk. Keep the loopback queue shallow. */
        uint32_t flight = info.tcpi_snd_cwnd < info.tcpi_snd_wnd ?
            info.tcpi_snd_cwnd : info.tcpi_snd_wnd;
        uint32_t threshold = info.tcpi_srtt >= 5 && flight > MD_FEATURE_PAYLOAD_MAX ?
            flight - MD_FEATURE_PAYLOAD_MAX : 0;
        return info.tcpi_snd_sbbytes <= threshold ? MD_FEATURE_PAYLOAD_MAX : 0;
    }
#endif
#ifdef SO_NWRITE
    {
        int queued = 0;
        socklen_t len = sizeof(queued);
        if (md_socket_getopt(s->fd, SOL_SOCKET, SO_NWRITE, &queued, &len) == 0)
            return queued <= (int)MD_FEATURE_PAYLOAD_MAX ? MD_FEATURE_PAYLOAD_MAX : 0;
    }
#elif defined(SIOCOUTQ)
    {
        int queued = 0;
        if (ioctl(s->fd, SIOCOUTQ, &queued) == 0)
            return queued <= (int)MD_FEATURE_PAYLOAD_MAX ? MD_FEATURE_PAYLOAD_MAX : 0;
    }
#endif
    short events = 0;
    return stream_poll(s, POLLOUT, 0, &events) > 0 && (events & POLLOUT)
        ? MD_FEATURE_PAYLOAD_MAX : 0;
}

#define RECEIVE_SILENCE_NS (MD_SESSION_SILENCE_MS * UINT64_C(1000000))
/* The minimum supported upload is 1 Mbit/s (125,000 bytes/s). */
#define RECEIVE_NS_PER_BYTE (UINT64_C(1000000000) / 125000)

/* Expiry and renewal serialize here so late progress cannot resurrect it. */
static bool liveness_due(MdStream *s, uint64_t now) {
    if (now < s->liveness->deadline_ns) return false;
    if (RLX_LOAD(s->connected)) {
        RLX_STORE(s->liveness->expired, true);
        stream_note(s, "peer silent: no keepalive or packet for %u ms", (unsigned)MD_SESSION_SILENCE_MS);
        md_stream_close(s);
    }
    return true;
}

/* A nonzero frame deadline is used only for authenticated payload reads. */
static int record_receive_progress(MdStream *s, uint64_t frame_deadline_ns, bool renew) {
    MdStreamLiveness *live = s->liveness;
    pthread_mutex_lock(&live->mu);
    uint64_t now = md_monotonic_ns();
    int ret = -1;
    if (!liveness_due(s, now) && RLX_LOAD(s->connected)) {
        uint64_t next = now + RECEIVE_SILENCE_NS;
        if (frame_deadline_ns && frame_deadline_ns < next) next = frame_deadline_ns;
        if (renew) live->deadline_ns = next;
        ret = 0;
    }
    pthread_mutex_unlock(&live->mu);
    return ret;
}

static void *watch_liveness(void *data) {
    MdStream *s = data;
    MdStreamLiveness *live = s->liveness;
    pthread_mutex_lock(&live->mu);
    while (!live->stop && RLX_LOAD(s->connected)) {
        if (liveness_due(s, md_monotonic_ns())) break;
        int rc = md_cond_timedwait_until(&live->wake, &live->mu, live->deadline_ns);
        if (rc && rc != ETIMEDOUT) { md_stream_close(s); break; }
    }
    pthread_mutex_unlock(&live->mu);
    return NULL;
}

int md_stream_start_liveness(MdStream *s) {
    if (!s || !RLX_LOAD(s->connected) || s->liveness) return -1;
    MdStreamLiveness *live = calloc(1, sizeof(*live));
    if (!live) return -1;
    if (pthread_mutex_init(&live->mu, NULL)) { free(live); return -1; }
    if (!md_cond_init_monotonic(&live->wake)) {
        atomic_init(&live->expired, false);
        live->deadline_ns = md_monotonic_ns() + RECEIVE_SILENCE_NS;
        s->liveness = live;
        if (!pthread_create(&live->thread, NULL, watch_liveness, s)) return 0;
        s->liveness = NULL;
        pthread_cond_destroy(&live->wake);
    }
    pthread_mutex_destroy(&live->mu);
    free(live);
    return -1;
}

bool md_stream_silence_expired(const MdStream *s) {
    return s && s->liveness && RLX_LOAD(s->liveness->expired);
}

static bool liveness_packet(const MdPacketHeader *hdr) {
    switch (hdr->type) {
    case MD_PKT_PING:
    case MD_PKT_PONG:
        return !hdr->payload_len;
    case MD_PKT_VIDEO_FRAME:
    case MD_PKT_ACTION:
    case MD_PKT_UI_TREE:
    case MD_PKT_UI_TREE_DELTA:
    case MD_PKT_SCREENSHOT:
    case MD_PKT_INPUT:
    case MD_PKT_CLIPBOARD:
    case MD_PKT_SESSION_CONTROL:
    case MD_PKT_SESSION_STATE:
        return hdr->payload_len != 0;
    case MD_PKT_FEATURE:
        /* Neither complete nor partial feature payloads replace keepalives. */
        return false;
    default:
        return false;
    }
}

void md_stream_enable_video_chunks(MdStream *s) {
    s->recv_video_chunks = true;
}

static AVBufferRef *receive_video_buffer(void *opaque, size_t size) {
    MdStream *s = opaque;
    if (size > s->video_pool_capacity) {
        size_t capacity = 4096;
        while (capacity < size) capacity *= 2;
        AVBufferPool *pool = av_buffer_pool_init(capacity + AV_INPUT_BUFFER_PADDING_SIZE, NULL);
        if (!pool) return NULL;
        /* Outstanding decoder refs keep the old pool alive until released. */
        av_buffer_pool_uninit(&s->video_pool);
        s->video_pool = pool;
        s->video_pool_capacity = capacity;
    }
    AVBufferRef *ref = av_buffer_pool_get(s->video_pool);
    if (ref) memset(ref->data + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    return ref;
}

static void receive_payload_clear(MdStream *s) {
    if (s->recv_video_ref) av_buffer_unref(&s->recv_video_ref);
    else if (s->recv_payload != s->chunk_scratch) free(s->recv_payload);
    s->recv_payload = NULL;
}

static int stream_recv(MdStream *s, MdPacketHeader *hdr, uint8_t **payload_out,
                       AVBufferRef **video_ref, uint32_t timeout_ms) {
    if (video_ref) *video_ref = NULL;
    if (!s || !RLX_LOAD(s->connected) || !hdr)
        return -1;

    if (payload_out) *payload_out = NULL;
    uint32_t started = md_stream_now_ms();
    int ret = 0;
    uint32_t packet_timeout;
next_packet:
    packet_timeout = timeout_ms;
    if (s->assembly.data) {
        uint64_t now = md_monotonic_ns();
        uint64_t elapsed = md_stream_now_ms() - started;
        if (now < s->assembly_deadline_ns) {
            uint64_t bound = elapsed + (s->assembly_deadline_ns - now + 999999u) / 1000000u;
            if (!packet_timeout || bound < packet_timeout) packet_timeout = (uint32_t)bound;
        } else {
            stream_note(s, "video frame assembly timed out");
            ret = -1;
            goto incomplete;
        }
    }
    if (!s->recv_header_ready) {
        uint32_t elapsed = md_stream_now_ms() - started;
        if (packet_timeout && elapsed >= packet_timeout) return 1;
        ret = read_exact_progress(s, s->recv_header_buf, MD_PACKET_HEADER_SIZE,
                                  &s->recv_header_bytes, packet_timeout ? packet_timeout - elapsed : 0, 0);
        if (ret != 0) goto incomplete;
        if (md_packet_header_read(&s->recv_header, s->recv_header_buf,
                                  sizeof(s->recv_header_buf)) < 0 ||
            s->recv_header.payload_len > MD_STREAM_MAX_PAYLOAD ||
            (s->recv_header.type == MD_PKT_VIDEO_CHUNK && (!s->recv_video_chunks ||
                s->recv_header.payload_len < MD_VIDEO_CHUNK_PREFIX ||
                s->recv_header.payload_len > MD_VIDEO_CHUNK_MAX)) ||
            (s->recv_header.type == MD_PKT_VIDEO_FRAME && s->assembly.data) ||
            (s->recv_header.type==MD_PKT_CLIPBOARD && s->recv_header.payload_len>MD_CLIPBOARD_MAX_UTF8) ||
            (s->recv_header.type==MD_PKT_FEATURE && s->recv_header.payload_len>MD_FEATURE_PAYLOAD_MAX) ||
            (s->recv_header.type==MD_PKT_FEATURE_AVAILABILITY &&
             s->recv_header.payload_len!=MD_FEATURE_AVAILABILITY_V1_SIZE) ||
            ((s->recv_header.type==MD_PKT_SESSION_CONTROL || s->recv_header.type==MD_PKT_SESSION_STATE) &&
             s->recv_header.payload_len>MD_SESSION_JSON_MAX)) {
            stream_note(s, "invalid packet header from peer (type 0x%02x, %u bytes)",
                        s->recv_header.type, s->recv_header.payload_len);
            ret = -1;
            goto incomplete;
        }
        if (s->recv_header.payload_len > 0) {
            if (video_ref && s->recv_header.type == MD_PKT_VIDEO_FRAME) {
                s->recv_video_ref = receive_video_buffer(s, s->recv_header.payload_len);
                if (s->recv_video_ref) s->recv_payload = s->recv_video_ref->data;
            } else if (video_ref && s->recv_header.type == MD_PKT_VIDEO_CHUNK) {
                if (!s->chunk_scratch) s->chunk_scratch = malloc(MD_VIDEO_CHUNK_MAX);
                s->recv_payload = s->chunk_scratch;
            } else s->recv_payload = malloc(s->recv_header.payload_len);
            if (!s->recv_payload) {
                stream_note(s, "out of memory receiving %u bytes", s->recv_header.payload_len);
                ret = -1;
                goto incomplete;
            }
        }
        /* Only a recognized payload on a bound TLS stream can refresh on
         * partial reads. Bound the whole frame too, so trickle traffic
         * can't keep a partial frame (and its allocation) alive forever. */
        if (s->liveness && s->ssl &&
            s->recv_header.payload_len && liveness_packet(&s->recv_header))
            s->recv_frame_deadline_ns = md_monotonic_ns() + RECEIVE_SILENCE_NS +
                s->recv_header.payload_len * RECEIVE_NS_PER_BYTE;
        s->recv_header_ready = true;
    }
    if (s->recv_header.payload_len > s->recv_payload_bytes) {
        uint32_t remaining = packet_timeout;
        if (packet_timeout > 0) {
            uint32_t elapsed = md_stream_now_ms() - started;
            if (elapsed >= packet_timeout) return 1;
            remaining -= elapsed;
        }
        ret = read_exact_progress(s, s->recv_payload, s->recv_header.payload_len,
                                  &s->recv_payload_bytes, remaining, s->recv_frame_deadline_ns);
        if (ret != 0) goto incomplete;
    }

    bool chunk = s->recv_header.type == MD_PKT_VIDEO_CHUNK;
    if (s->liveness) {
        ret = record_receive_progress(s, 0, !chunk && liveness_packet(&s->recv_header));
        if (ret < 0) goto incomplete;
    }
    *hdr = s->recv_header;
    RLX_ADD(s->bytes_recv, (uint64_t)MD_PACKET_HEADER_SIZE + hdr->payload_len);
    RLX_ADD(s->packets_recv, 1);
    if (chunk) {
        bool first = !s->assembly.data;
        if (!first && md_monotonic_ns() >= s->assembly_deadline_ns) ret = -1;
        else ret = md_video_assembly_add_ref(&s->assembly, s->recv_payload, hdr->payload_len,
                                              video_ref ? receive_video_buffer : NULL, s);
        if (ret < 0) {
            stream_note(s, "invalid video fragment");
            goto incomplete;
        }
        receive_payload_clear(s);
        if (first) s->assembly_deadline_ns = md_monotonic_ns() + RECEIVE_SILENCE_NS +
            s->assembly.size * RECEIVE_NS_PER_BYTE;
        if (s->liveness && s->assembly.data && record_receive_progress(s, 0, true) < 0) {
            ret = -1;
            goto incomplete;
        }
        if (ret == 1) {
            hdr->type = MD_PKT_VIDEO_FRAME;
            hdr->payload_len = s->assembly.size;
            s->recv_payload = s->assembly.data;
            s->recv_video_ref = s->assembly.buffer;
            s->assembly = (MdVideoAssembly){0};
        }
    }
    s->recv_payload_bytes = s->recv_header_bytes = 0;
    s->recv_frame_deadline_ns = 0;
    s->recv_header_ready = false;
    if (chunk && !ret) goto next_packet;
    if (payload_out) {
        *payload_out = s->recv_payload;
        if (video_ref) *video_ref = s->recv_video_ref;
        s->recv_payload = NULL;
        s->recv_video_ref = NULL;
    } else receive_payload_clear(s);
    return 0;

incomplete:
    if (ret > 0 && s->assembly.data && md_monotonic_ns() >= s->assembly_deadline_ns) {
        stream_note(s, "video frame assembly timed out");
        ret = -1;
    }
    if (ret < 0) {
        md_stream_close(s);
        receive_payload_clear(s);
        md_video_assembly_clear(&s->assembly);
        s->recv_payload_bytes = s->recv_header_bytes = 0;
        s->recv_frame_deadline_ns = 0;
        s->recv_header_ready = false;
    }
    return ret;
}

int md_stream_recv(MdStream *s, MdPacketHeader *hdr, uint8_t **payload_out, uint32_t timeout_ms) {
    return stream_recv(s, hdr, payload_out, NULL, timeout_ms);
}

int md_stream_recv_video_ref(MdStream *s, MdPacketHeader *hdr, uint8_t **payload_out,
                             AVBufferRef **video_ref, uint32_t timeout_ms) {
    return stream_recv(s, hdr, payload_out, video_ref, timeout_ms);
}

/* Session binding deadlines share md_session_prepare_binding()'s clock. */
static uint64_t stream_now_ms64(void) {
    return (uint64_t)md_now_ms();
}

void md_stream_close(MdStream *s) {
    /* The binding fields are immutable after handoff. Only the atomic
     * connected flag is shared with concurrent close and I/O owners. */
    if (!s) return;
    stream_note(s, "closed locally");
    if (!atomic_exchange(&s->connected, false)) return;
#ifdef _WIN32
    /* Never drain this byte: closure must also win a race with entering poll. */
    if (md_socket_send(s->wake_write, "", 1, 0) < 0 && errno != EWOULDBLOCK)
        MD_LOG_W("failed to signal stream closure: %s", strerror(errno));
#endif
    if (s->fd >= 0) md_socket_shutdown(s->fd, SHUT_RDWR);
}

void md_stream_close_because(MdStream *s, const char *fmt, ...) {
    if (!s) return;
    if (RLX_LOAD(s->connected)) {
        va_list ap;
        va_start(ap, fmt);
        stream_note_v(s, fmt, ap);
        va_end(ap);
    }
    md_stream_close(s);
}

const char *md_stream_close_reason(const MdStream *s) {
    return s && atomic_load_explicit(&((MdStream *)s)->reason_state, memory_order_acquire) == 2
        ? s->reason : NULL;
}

bool md_stream_has_capability(const MdStream *s, uint32_t caps) {
    return s && RLX_LOAD(s->connected) && s->session_bound &&
        (s->granted_caps & caps) == caps;
}

int md_stream_accept_binding_commit(MdStream *s, MdSession *session,
                                    MdStreamBindCommit commit, void *data) {
    if (!s || !RLX_LOAD(s->connected) || s->session_bound || !session ||
        session->state != MD_SESSION_NEGOTIATING || !session->stream_token[0])
        goto reject;
    uint64_t deadline = stream_now_ms64() + MD_SESSION_BIND_TIMEOUT_MS;
    uint8_t header[MD_PACKET_HEADER_SIZE];
    MdPacketHeader hdr;
    /* Never allocate the general 16 MiB packet budget for an unproven peer. */
    if (read_exact(s, header, sizeof(header), MD_SESSION_BIND_TIMEOUT_MS) != 0 ||
        md_packet_header_read(&hdr, header, sizeof(header)) < 0 ||
        hdr.type != MD_PKT_SESSION_INFO || hdr.payload_len == 0 ||
        hdr.payload_len > MD_SESSION_JSON_MAX)
        goto reject;
    uint64_t now = stream_now_ms64();
    if (now >= deadline) goto reject;
    uint8_t payload[MD_SESSION_JSON_MAX];
    if (read_exact(s, payload, hdr.payload_len, (uint32_t)(deadline - now)) != 0)
        goto reject;
    now = stream_now_ms64();
    int ret = now >= deadline ? -1 : commit ?
        commit(session, payload, hdr.payload_len, deadline, data) :
        md_session_consume_binding(session, payload, hdr.payload_len, now);
    OPENSSL_cleanse(payload, hdr.payload_len);
    if (ret != 0) goto reject;
    /* No token in the ACK, and no client-supplied grants are echoed. */
    MdSessionAccept ack = {
        .clipboard_directions = session->clipboard_directions,
        .quality = session->quality, .quality_present = session->quality_present,
        .granted = session->capabilities, .features = session->features,
        .live_grants = session->features != 0,
        .video_chunks = session->video_chunks,
        .tree_format = session->tree_format,
    };
    memcpy(ack.session_id, session->session_id, sizeof(ack.session_id));
    char *json = md_session_accept_to_json(&ack);
    if (!json) goto reject;
    uint64_t write_deadline = now + MD_STREAM_WRITE_STALL_MS;
    if (write_deadline > deadline) write_deadline = deadline;
    ret = md_stream_send_until(s, MD_PKT_SESSION_INFO, 0,
                               (const uint8_t *)json, (uint32_t)strlen(json), write_deadline);
    free(json);
    if (ret != 0) goto reject;
    s->granted_caps = session->capabilities;
    s->session_bound = true;
    return 0;
reject:
    md_stream_close(s);
    return -1;
}

int md_stream_accept_binding(MdStream *s, MdSession *session) {
    return md_stream_accept_binding_commit(s, session, NULL, NULL);
}

/* ── Ping/Pong ───────────────────────────────────────────────── */

int md_stream_send_ping(MdStream *s) {
    if (!s) return -1;

    return md_stream_send(s, MD_PKT_PING, s->send_seq++, NULL, 0);
}

void md_stream_handle_pong(MdStream *s, const MdPacketHeader *hdr) {
    if (!s || !hdr) return;

    uint32_t sent = atomic_exchange_explicit(&s->ping_send_ms, 0, memory_order_relaxed);
    if (!sent) return; /* An unsolicited keepalive does not measure RTT. */
    uint32_t now_ms = md_stream_now_ms();
    uint32_t rtt = now_ms - sent;
    RLX_STORE(s->last_rtt_ms, rtt);
    uint32_t min = md_rtt_window_add(&s->rtt_window, now_ms, rtt);
    if (min != RLX_LOAD(s->min_rtt_ms)) RLX_STORE(s->min_rtt_ms, min);

    /* Exponential moving average: avg = avg * 7/8 + rtt * 1/8 */
    uint32_t avg = RLX_LOAD(s->avg_rtt_ms);
    RLX_STORE(s->avg_rtt_ms, avg ? (uint32_t)((7u * (uint64_t)avg + rtt) / 8u) : rtt);
}

/* ── Stats and utilities ─────────────────────────────────────── */

uint32_t md_stream_avg_rtt_ms(const MdStream *s) {
    return RLX_LOAD(s->avg_rtt_ms);
}

bool md_stream_rtt_queue_ms(const MdStream *s, uint32_t *delay_ms) {
    uint32_t min = RLX_LOAD(s->min_rtt_ms), avg = RLX_LOAD(s->avg_rtt_ms);
    *delay_ms = avg > min ? avg - min : 0;
    return min != UINT32_MAX;
}

void md_stream_get_stats(const MdStream *s, MdStreamStats *stats) {
    if (!s || !stats) return;
    stats->last_rtt_ms  = RLX_LOAD(s->last_rtt_ms);
    stats->avg_rtt_ms   = RLX_LOAD(s->avg_rtt_ms);
    stats->bytes_sent   = RLX_LOAD(s->bytes_sent);
    stats->bytes_recv   = RLX_LOAD(s->bytes_recv);
    stats->packets_sent = RLX_LOAD(s->packets_sent);
    stats->packets_recv = RLX_LOAD(s->packets_recv);
}

MdSocket md_stream_get_fd(const MdStream *s) {
    return s ? s->fd : -1;
}

bool md_stream_is_connected(const MdStream *s) {
    return s ? RLX_LOAD(s->connected) : false;
}

bool md_stream_is_tls(const MdStream *s) {
    return s && s->ssl != NULL;
}

void md_stream_destroy(MdStream *s) {
    if (!s) return;
    MdStreamLiveness *live = s->liveness;
    if (live) {
        pthread_mutex_lock(&live->mu);
        live->stop = true;
        pthread_cond_signal(&live->wake);
        pthread_mutex_unlock(&live->mu);
        pthread_join(live->thread, NULL);
        pthread_cond_destroy(&live->wake);
        pthread_mutex_destroy(&live->mu);
        free(live);
    }
    if (s->ssl) {
        SSL_shutdown(s->ssl);
        SSL_free(s->ssl);
    }
    if (s->fd >= 0)
        md_socket_close(s->fd);
#ifdef _WIN32
    md_socket_close(s->wake_read);
    md_socket_close(s->wake_write);
#endif
    pthread_mutex_destroy(&s->ssl_mu);
    receive_payload_clear(s);
    free(s->chunk_scratch);
    md_video_assembly_clear(&s->assembly);
    av_buffer_pool_uninit(&s->video_pool);
    free(s);
}
