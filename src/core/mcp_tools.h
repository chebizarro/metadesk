/*
 * metadesk — mcp_tools.h
 * MCP accessibility read tools and the 9 metadesk action types.
 *
 * Registers tools with an MdMcpServer so agents discover them via tools/list.
 * Tool handlers bridge MCP calls into the MdAgent action pipeline.
 */
#ifndef MD_MCP_TOOLS_H
#define MD_MCP_TOOLS_H

#include "desktop_access.h"
#include "mcp_server.h"
#include "agent.h"
#include "a11y_snapshot.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Context passed to all MCP tool handlers — holds the agent used to
 * execute actions. */
typedef struct {
    MdDesktopAccessStatus (*desktop_status)(void *data);
    void *desktop_data;
    const MdMcpHostProviders *host_providers; /* borrowed */
    void *host_provider_context;
    MdDesktopAccessStatus desktop_access; /* optional startup accessibility status */
    MdA11ySnapshot *snapshot;   /* borrowed; shared MCP read snapshot */
    MdInput   *input;           /* borrowed; real input readiness gates actions */
    MdAgent   *agent;           /* agent handler for action dispatch   */
    void      *_handler_ctxs;   /* internal: heap-allocated per-tool contexts,
                                   freed by md_mcp_tools_cleanup()       */
} MdMcpToolCtx;

/* Register read tools, plus action tools only when input is ready.
 * The tool_ctx must remain valid for the lifetime of the server.
 * Returns 0 on success, -1 if any registration fails. */
int md_mcp_register_tools(MdMcpServer *server, MdMcpToolCtx *tool_ctx);

/* Register contextual capture tools when the host supplies their provider. */
int md_mcp_register_screenshot_tools(MdMcpServer *server, MdMcpToolCtx *tool_ctx);
int md_mcp_register_computer(MdMcpServer *server, MdMcpToolCtx *tool_ctx);
int md_mcp_register_media_cancel(MdMcpServer *server, uint32_t features);

/* Free internal allocations made by md_mcp_register_tools().
 * Call this when destroying the MCP server. */
void md_mcp_tools_cleanup(MdMcpToolCtx *tool_ctx);

#ifdef __cplusplus
}
#endif

#endif /* MD_MCP_TOOLS_H */
