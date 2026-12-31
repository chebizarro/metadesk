/*
 * metadesk — mcp_stdio.c
 * stdio transport for MCP server.
 *
 * Reads newline-delimited JSON-RPC messages from in_fd, dispatches
 * to the MCP server, writes responses to out_fd.
 */
#include "mcp_stdio.h"
#define MD_LOG_TAG "mcp-stdio"
#include "log.h"
#include "io_util.h"
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#endif

/* ── Initial line buffer size ────────────────────────────────── */

#define INITIAL_BUF_SIZE 4096
#define MD_MCP_STDIO_WRITE_TIMEOUT_MS 2000

#define WRITER_DEPTH 16

typedef struct {
    char *json;
    MdMcpReply reply;
} StdioFrame;

static atomic_uint_fast64_t next_connection = 1;

/* ── stdio context ───────────────────────────────────────────── */

struct MdMcpStdio {
    MdMcpServer    *server;
    int             in_fd;
    int             out_fd;
    bool            out_is_socket;
    int             write_timeout_ms;
    bool            write_error_logged;
    bool            output_failed; /* partial frame cannot be safely resumed */
    atomic_bool     shutdown, input_ended, fenced;
    pthread_mutex_t write_mu;  /* serialize writes to out_fd */
    MdMcpCaller     caller;
    pthread_mutex_t queue_mu;
    pthread_cond_t  queue_cv;
    pthread_t       writer;
    bool            queued, drain;
#ifdef _WIN32
    HANDLE          stopped;
#else
    int             wake[2];
#endif
    size_t          head, count;
    StdioFrame      queue[WRITER_DEPTH];
};

/* Stop both the blocked input read and queue backpressure. The POSIX
 * pipe is a one-shot wakeup: closing its write end produces persistent HUP. */
static void stop_io(MdMcpStdio *ctx)
{
    pthread_mutex_lock(&ctx->queue_mu);
    if (!atomic_exchange(&ctx->shutdown, true)) {
#ifdef _WIN32
        SetEvent(ctx->stopped);
#else
        close(ctx->wake[1]);
#endif
    }
    pthread_cond_broadcast(&ctx->queue_cv);
    pthread_mutex_unlock(&ctx->queue_mu);
}

/* ── Write callback (called by MCP server to send responses) ── */

static int write_frame(MdMcpStdio *ctx, const char *json, size_t len, MdMcpReply *reply,
                       bool detached)
{
    if (!ctx || atomic_load(&ctx->shutdown) || atomic_load(&ctx->fenced)) return -1;
    if (reply) md_mcp_reply_complete(reply);

    pthread_mutex_lock(&ctx->write_mu);

    if (ctx->output_failed || atomic_load(&ctx->shutdown) || atomic_load(&ctx->fenced)) {
        pthread_mutex_unlock(&ctx->write_mu);
        return -1;
    }

    bool guarded = false;
    char *body = reply ? md_mcp_reply_render(reply, &guarded) : NULL;
    if (reply && !body) { pthread_mutex_unlock(&ctx->write_mu); return -1; }
    if (body) { json = body; len = strlen(body); }

    /* Responses and notifications share a budget, including the newline. */
    int64_t deadline = md_now_ms() + ctx->write_timeout_ms;
    size_t total = 0;
    int rc = md_fd_write_deadline(ctx->out_fd, json, len, deadline,
                                  ctx->out_is_socket, &total);
    if (rc == 0)
        rc = md_fd_write_deadline(ctx->out_fd, "\n", 1, deadline,
                                  ctx->out_is_socket, &total);
    if (!rc && guarded) md_mcp_reply_delivered(reply);
    if (rc < 0) {
        /* Do not append another JSON message to a truncated frame. */
        if (total > 0
#ifdef _WIN32
            || errno == ETIMEDOUT /* CancelSynchronousIo may have committed unknown bytes. */
#endif
        ) ctx->output_failed = true;
        if (detached) stop_io(ctx);
        if (!ctx->write_error_logged) {
            MD_LOG_W("dropping stdio message after failed or timed-out write");
            ctx->write_error_logged = true;
        }
    }
    pthread_mutex_unlock(&ctx->write_mu);
    free(body);
    return rc;
}

static int enqueue_locked(MdMcpStdio *ctx, StdioFrame frame)
{
    if (ctx->drain || atomic_load(&ctx->shutdown) || atomic_load(&ctx->fenced) || ctx->count == WRITER_DEPTH) return -1;
    ctx->queue[(ctx->head + ctx->count++) % WRITER_DEPTH] = frame;
    pthread_cond_signal(&ctx->queue_cv);
    return 0;
}

static int stdio_send(const char *json, size_t len, void *userdata, bool response)
{
    MdMcpStdio *ctx = userdata;
    if (!ctx) return -1;
    pthread_mutex_lock(&ctx->queue_mu);
    if (!ctx->queued) {
        pthread_mutex_unlock(&ctx->queue_mu);
        return write_frame(ctx, json, len, NULL, false);
    }
    /* Reserve one slot for the reader's current response. Notifications
     * are best-effort, like the existing deadline-bounded writer. */
    size_t limit = response ? WRITER_DEPTH : WRITER_DEPTH - 1;
    char *copy = ctx->count < limit && len <= MD_MCP_REPLY_MAX ? malloc(len + 1) : NULL;
    if (copy) { memcpy(copy, json, len); copy[len] = '\0'; }
    int rc = copy ? enqueue_locked(ctx, (StdioFrame){ .json = copy }) : -1;
    pthread_mutex_unlock(&ctx->queue_mu);
    if (rc) free(copy);
    return rc;
}

int md_mcp_stdio_write(const char *json, size_t len, void *userdata)
{
    return stdio_send(json, len, userdata, false);
}

typedef struct {
    MdMcpStdio *ctx;
    const char *input;
    size_t len;
} StdioRequest;

static int stdio_response(const char *json, size_t len, void *userdata)
{
    const StdioRequest *request = userdata;
    MdMcpStdio *ctx = request->ctx;
    if (!ctx->queued || len <= MD_MCP_REPLY_MAX) return stdio_send(json, len, ctx, true);
    /* Rare legacy overflow: recover the ID from the bounded input, never
     * reparse the oversized output or silently drop a valid request. */
    MdJsonRpcRequest rpc;
    if (md_jsonrpc_parse_request(&rpc, request->input, request->len) != MD_JSONRPC_OK)
        return -1;
    char *error = md_jsonrpc_make_error_simple(&rpc.id, MD_JSONRPC_INTERNAL_ERROR,
                                               "Response exceeds stdio size limit");
    md_jsonrpc_request_free(&rpc);
    int rc = error ? stdio_send(error, strlen(error), ctx, true) : -1;
    free(error);
    return rc;
}

static void *stdio_writer(void *data)
{
    MdMcpStdio *ctx = data;
#ifndef _WIN32
    /* A reader can disappear between POLLOUT and write. Keep SIGPIPE
     * blocked for this dedicated thread's lifetime, not process-wide. */
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &signals, NULL) != 0) {
        stop_io(ctx);
        return NULL;
    }
#endif
    pthread_mutex_lock(&ctx->queue_mu);
    while (!atomic_load(&ctx->shutdown)) {
        if (!ctx->count) {
            if (ctx->drain) break;
            pthread_cond_wait(&ctx->queue_cv, &ctx->queue_mu);
            continue;
        }
        StdioFrame frame = ctx->queue[ctx->head];
        ctx->queue[ctx->head] = (StdioFrame){0};
        ctx->head = (ctx->head + 1) % WRITER_DEPTH;
        --ctx->count;
        pthread_cond_broadcast(&ctx->queue_cv);
        pthread_mutex_unlock(&ctx->queue_mu);
        if (frame.json) write_frame(ctx, frame.json, strlen(frame.json), NULL, true);
        else write_frame(ctx, NULL, 0, &frame.reply, true);
        free(frame.json);
        md_mcp_reply_clear(&frame.reply);
        pthread_mutex_lock(&ctx->queue_mu);
    }
    pthread_mutex_unlock(&ctx->queue_mu);
    return NULL;
}

/* ── Lifecycle ───────────────────────────────────────────────── */

static bool stdio_connected(void *data)
{
    const MdMcpStdio *ctx = data;
    return !atomic_load(&ctx->shutdown) && !atomic_load(&ctx->input_ended) && !atomic_load(&ctx->fenced);
}

MdMcpStdio *md_mcp_stdio_create(MdMcpServer *server, int in_fd, int out_fd)
{
    return md_mcp_stdio_create_ex(server, in_fd, out_fd, MD_MCP_STDIO_WRITE_TIMEOUT_MS);
}

MdMcpStdio *md_mcp_stdio_create_ex(MdMcpServer *server, int in_fd, int out_fd,
                                  int write_timeout_ms)
{
    struct stat st;
    if (!server || fstat(out_fd, &st) < 0) return NULL;

    MdMcpStdio *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

#ifdef _WIN32
    /* The public stdio API takes CRT descriptors, never Winsock handles. */
    ctx->out_is_socket = false;
#else
    ctx->out_is_socket = S_ISSOCK(st.st_mode);
#endif
#ifdef _WIN32
    ctx->stopped = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ctx->stopped) { free(ctx); return NULL; }
#else
    if (pipe(ctx->wake) < 0) { free(ctx); return NULL; }
    if (fcntl(ctx->wake[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(ctx->wake[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(ctx->wake[0]);
        close(ctx->wake[1]);
        free(ctx);
        return NULL;
    }
#endif
    ctx->write_timeout_ms = write_timeout_ms > 0
        ? write_timeout_ms : MD_MCP_STDIO_WRITE_TIMEOUT_MS;

    ctx->server = server;
    ctx->in_fd = in_fd;
    ctx->out_fd = out_fd;
    atomic_init(&ctx->shutdown, false);
    atomic_init(&ctx->fenced, false);
    atomic_init(&ctx->input_ended, false);
    pthread_mutex_init(&ctx->write_mu, NULL);
    pthread_mutex_init(&ctx->queue_mu, NULL);
    pthread_cond_init(&ctx->queue_cv, NULL);
    ctx->caller = (MdMcpCaller){ .context = md_mcp_server_context(server),
        .provenance = MD_MCP_STDIO, .caps = MD_MCP_CALLER_ALL_CAPS,
        .connected = stdio_connected, .transport = ctx,
        .connection = atomic_fetch_add(&next_connection, 1) };

    return ctx;
}

/* ── Run loop ────────────────────────────────────────────────── */

static int run_input(MdMcpStdio *ctx)
{

    /* Line buffer for reading newline-delimited JSON */
    size_t buf_cap = INITIAL_BUF_SIZE;
    char *buf = malloc(buf_cap);
    if (!buf) return -1;
    size_t buf_len = 0;

    while (!atomic_load(&ctx->shutdown)) {
        /* Read a chunk */
        if (buf_len + 1 >= buf_cap) {
            if (buf_cap >= MD_MCP_MAX_MESSAGE_SIZE) {
                /* A peer that never sends a newline must not grow the
                 * buffer until realloc fails — drop the connection. */
                free(buf);
                return -1;
            }
            buf_cap *= 2;
            char *new_buf = realloc(buf, buf_cap);
            if (!new_buf) { free(buf); return -1; }
            buf = new_buf;
        }

        ssize_t n = md_fd_read_until_stop(ctx->in_fd, buf + buf_len,
                                          buf_cap - buf_len - 1,
#ifdef _WIN32
                                          (intptr_t)ctx->stopped);
#else
                                          ctx->wake[0]);
#endif
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* Nonblocking launchers can race readiness; retry the poll. */
            continue;
        }
        if (n <= 0) {
            /* EOF or error */
            if (n == 0 || (n < 0 && errno != EINTR)) {
                break;
            }
            continue;  /* EINTR — retry */
        }
        buf_len += (size_t)n;
        buf[buf_len] = '\0';

        /* Process complete lines */
        char *start = buf;
        char *newline;
        while ((newline = strchr(start, '\n')) != NULL) {
            *newline = '\0';
            size_t line_len = (size_t)(newline - start);

            /* Skip empty lines */
            if (line_len > 0) {
                /* Backpressure is on the transport reader, before taking
                 * dispatch_mu, and never on the contextual handler. */
                pthread_mutex_lock(&ctx->queue_mu);
                while (ctx->count == WRITER_DEPTH && !atomic_load(&ctx->shutdown))
                    pthread_cond_wait(&ctx->queue_cv, &ctx->queue_mu);
                pthread_mutex_unlock(&ctx->queue_mu);
                if (atomic_load(&ctx->shutdown)) break;
                MdMcpReply reply = {0};
                StdioRequest request = { .ctx = ctx, .input = start, .len = line_len };
                md_mcp_server_handle_caller(ctx->server, start, line_len,
                                            stdio_response, &request, ctx->caller, &reply);
                if (reply.prefix) {
                    pthread_mutex_lock(&ctx->queue_mu);
                    int rc = enqueue_locked(ctx, (StdioFrame){ .reply = reply });
                    pthread_mutex_unlock(&ctx->queue_mu);
                    if (rc) md_mcp_reply_clear(&reply);
                }
            }

            start = newline + 1;
        }

        /* Shift remaining partial line to front of buffer */
        size_t remaining = buf_len - (size_t)(start - buf);
        if (remaining > 0 && start != buf) {
            memmove(buf, start, remaining);
        }
        buf_len = remaining;
    }

    free(buf);
    return 0;
}

int md_mcp_stdio_run(MdMcpStdio *ctx)
{
    if (!ctx) return -1;
    bool contextual = md_mcp_server_has_contextual(ctx->server);
    if (contextual) {
        pthread_mutex_lock(&ctx->queue_mu);
        ctx->queued = pthread_create(&ctx->writer, NULL, stdio_writer, ctx) == 0;
        pthread_mutex_unlock(&ctx->queue_mu);
        if (!ctx->queued) return -1;
    }
    int rc = run_input(ctx);
    atomic_store(&ctx->input_ended, true);
    md_mcp_caller_disconnect(&ctx->caller);
    if (contextual) {
        pthread_mutex_lock(&ctx->queue_mu);
        ctx->drain = true;
        pthread_cond_broadcast(&ctx->queue_cv);
        pthread_mutex_unlock(&ctx->queue_mu);
        pthread_join(ctx->writer, NULL);
    }
    return rc;
}

void md_mcp_stdio_fence(MdMcpStdio *ctx)
{
    if (ctx) atomic_store(&ctx->fenced, true);
}

void md_mcp_stdio_shutdown(MdMcpStdio *ctx)
{
    if (!ctx) return;
    stop_io(ctx);
    md_mcp_caller_disconnect(&ctx->caller);
}

void md_mcp_stdio_destroy(MdMcpStdio *ctx)
{
    if (!ctx) return;
    for (size_t i = 0; i < WRITER_DEPTH; ++i) {
        free(ctx->queue[i].json);
        md_mcp_reply_clear(&ctx->queue[i].reply);
    }
#ifdef _WIN32
    CloseHandle(ctx->stopped);
#else
    close(ctx->wake[0]);
    if (!atomic_load(&ctx->shutdown)) close(ctx->wake[1]);
#endif
    pthread_cond_destroy(&ctx->queue_cv);
    pthread_mutex_destroy(&ctx->queue_mu);
    pthread_mutex_destroy(&ctx->write_mu);
    free(ctx);
}
