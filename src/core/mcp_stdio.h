/*
 * metadesk — mcp_stdio.h
 * stdio transport for MCP server.
 *
 * Reads newline-delimited JSON from an input fd, dispatches to the MCP
 * server, and writes responses as newline-delimited JSON to an output fd.
 */
#ifndef MD_MCP_STDIO_H
#define MD_MCP_STDIO_H

#include "mcp_server.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MdMcpStdio MdMcpStdio;

/* Create a stdio transport wired to the given MCP server.
 * in_fd: file descriptor to read from (e.g. STDIN_FILENO)
 * out_fd: file descriptor to write to (e.g. STDOUT_FILENO).
 * Borrowed output must be exclusively written through this transport.
 * Descriptor flags are unchanged. POSIX hosts must ignore SIGPIPE. Windows
 * callers pass CRT file/pipe descriptors, not Winsock SOCKET values. */
MdMcpStdio *md_mcp_stdio_create(MdMcpServer *server, int in_fd, int out_fd);

/* Configurable per-message write budget; <=0 uses the 2000ms default. */
MdMcpStdio *md_mcp_stdio_create_ex(MdMcpServer *server, int in_fd, int out_fd,
                                  int write_timeout_ms);

/* Run the blocking event loop. Returns when EOF is reached on in_fd
 * or md_mcp_stdio_shutdown() is called.
 * Returns 0 on clean shutdown, -1 on error. */
int md_mcp_stdio_run(MdMcpStdio *stdio_ctx);

/* Signal the run loop to exit (thread-safe). */
void md_mcp_stdio_shutdown(MdMcpStdio *stdio_ctx);
/* Suppress new and queued publication without joining the writer. */
void md_mcp_stdio_fence(MdMcpStdio *stdio_ctx);

/* Destroy the stdio transport. */
void md_mcp_stdio_destroy(MdMcpStdio *stdio_ctx);

/* Write one framed JSON message to the transport's output fd (newline
 * delimited, thread-safe). Matches MdMcpWriteFn; userdata is the
 * MdMcpStdio*. Responses and notifications share the configured write budget.
 * Returns -1 on failure; a partial frame permanently disables output to avoid
 * corrupting subsequent JSON. Used as the server's notification sink. */
int md_mcp_stdio_write(const char *json, size_t len, void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* MD_MCP_STDIO_H */
