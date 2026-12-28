/*
 * metadesk — agent.h
 * Agent action handler: receive actions, resolve targets, inject, report deltas.
 *
 * This module orchestrates the agent interaction loop on the host side:
 *   1. Parse incoming MD_PKT_ACTION JSON
 *   2. Act on target_id: a backend semantic action on the exact native
 *      element when the backend has one (press, pick, focus, select), else
 *      resolve it to verified screen coordinates
 *   3. Inject pointer or keyboard input where needed
 *   4. Wait briefly for the UI to settle
 *   5. Stream sessions: walk the tree for deltas and send MD_PKT_UI_TREE or
 *      MD_PKT_UI_TREE_DELTA. MCP: report a compact result for the target.
 *
 * See spec §10.2 for the interaction loop and §3.2 for action format.
 */
#ifndef MD_AGENT_H
#define MD_AGENT_H

#include <pthread.h>
#include "action.h"
#include "a11y.h"
#include "input.h"
#include "stream.h"
#include "packet.h"
#include "session.h"

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque agent handler context */
typedef struct MdAgent MdAgent;

/* Agent configuration */
typedef struct {
    MdA11yCtx    *a11y;         /* shared accessibility tree context    */
    MdInput      *input;        /* shared input injection context       */
    MdTreeFormat  tree_format;  /* negotiated tree format for client   */
    uint32_t      settle_ms;    /* ms to wait after injection (default: 100) */
    pthread_mutex_t *input_mu; /* optional shared native input lock */
} MdAgentConfig;

/* Default settle time after action injection */
#define MD_AGENT_DEFAULT_SETTLE_MS 100

/* Create agent handler. Takes shared references (does NOT own them). */
MdAgent *md_agent_create(const MdAgentConfig *cfg);

/* Execute an action and return its owned full tree or delta without doing I/O
 * on a stream. A successful action may have no update. */
int md_agent_action_update(MdAgent *agent, const uint8_t *payload, uint32_t payload_len,
                           char **update, bool *is_delta);

/* Handle an incoming MD_PKT_ACTION packet.
 * Parses the JSON, resolves target, injects action, computes delta,
 * and sends the response packet(s) on the stream.
 *
 * stream: the client connection to send responses on
 * seq: pointer to the packet sequence counter (incremented per send)
 * payload: the raw JSON action payload
 * payload_len: byte length
 *
 * Returns 0 on success, -1 on error. */
int md_agent_handle_action(MdAgent *agent, MdStream *stream,
                           uint32_t *seq,
                           const uint8_t *payload, uint32_t payload_len);

/* Send a full UI tree snapshot to the client.
 * Called on initial connection or when client requests a full refresh. */
int md_agent_send_tree(MdAgent *agent, MdStream *stream, uint32_t *seq);

/* Initial snapshots are built off the transport thread. The job borrows the
 * a11y context, not the stream or agent; finish/join it before that context.
 * take returns 0 while pending, 1 when complete (possibly NULL on walk failure).
 * A completed result is transferred exactly once; caller frees it. */
typedef struct MdAgentTreeJob MdAgentTreeJob;
MdAgentTreeJob *md_agent_tree_start(MdAgent *agent);
int md_agent_tree_take(MdAgentTreeJob *job, char **out);
/* Join and free the job; returns any result not yet taken. Caller frees. */
char *md_agent_tree_finish(MdAgentTreeJob *job);

/* JSON sessions: send a delta against the previous snapshot, if changed.
 * Compact sessions: send a full compact snapshot as MD_PKT_UI_TREE.
 * Returns 0 if sent or nothing is available (including a NULL walk),
 * -1 on invalid arguments, serialization failure, or stream send failure. */
int md_agent_send_delta(MdAgent *agent, MdStream *stream, uint32_t *seq);

/* MCP action: execute and return a compact owned JSON result, never the
 * desktop tree (docs/AGENT_API.md, "Action results"):
 *   {"outcome":"ok"|"refused"|"failed","action":...,"target_id":...,
 *    "method":...,"reason"|"note":...,"target":{node + children},
 *    "observed":"after"|"before","focused":{...},"elapsed_ms":n, ...}
 * *ok is false for refusals, failures and unconfirmed keyboard delivery.
 * Returns NULL only for a NULL agent
 * or allocation failure. Does not walk the desktop when the backend can
 * resolve single nodes. Caller frees. */
char *md_agent_act(MdAgent *agent, const uint8_t *payload, uint32_t payload_len, bool *ok);

/* md_agent_act() for callers that only need success: the compact result,
 * or NULL on refusal, failure or unconfirmed keyboard delivery. Caller frees. */
char *md_agent_handle_action_mcp(MdAgent *agent,
                                 const uint8_t *payload, uint32_t payload_len);

/* Guarantee reported for Wayland AT-SPI activation, which cannot verify
 * occlusion: stream replies tag action_guarantee, MCP results guarantee. */
#define MD_AGENT_OCCLUSION_UNVERIFIED "occlusion-unverified"

/* Get the number of actions handled. */
uint32_t md_agent_get_action_count(const MdAgent *agent);

/* Destroy agent handler. Does NOT destroy shared atspi/input contexts. */
void md_agent_destroy(MdAgent *agent);

#ifdef __cplusplus
}
#endif

#endif /* MD_AGENT_H */
