/*
 * metadesk — agent.c
 * Agent action handler: the host-side orchestrator for agent interactions.
 *
 * Flow per action:
 *   1. Parse MD_PKT_ACTION JSON → MdAction
 *   2. If action has target_id, resolve to screen coordinates by
 *      walking the accessibility tree and finding the matching node
 *   3. Inject the action via md_input_execute_action()
 *   4. Wait settle_ms for the UI to update
 *   5. Compute accessibility tree delta
 *   6. Send MD_PKT_UI_TREE_DELTA (or full tree if delta is too large)
 *
 * Target resolution: accessibility nodes are identified by their node ID
 * (e.g. "n42"). The agent handler searches the current tree snapshot
 * to find the node's bounding box center, then uses those coordinates
 * for mouse-based actions (click, dbl_click, right_click).
 */
#include "agent.h"
#include "a11y_query.h"
#ifdef __linux__
#include <cjson/cJSON.h>
#include "atspi.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <limits.h>
#include <pthread.h>
#include "log.h"
#define MD_LOG_TAG "agent"

/* Maximum delta JSON size before falling back to full tree (64 KB) */
#define MD_AGENT_MAX_DELTA_SIZE (64 * 1024)

struct MdAgent {
    MdA11yCtx    *a11y;
    MdInput      *input;
    pthread_mutex_t *input_mu;
    MdTreeFormat  tree_format;
    uint32_t      settle_ms;
    uint32_t      action_count;
    pthread_mutex_t mu;

    /* Cached last tree for target resolution */
    MdA11yNode   *cached_tree;
};

/* ── Target resolution ───────────────────────────────────────── */

/* Resolve a target_id to the center of the node's bounding box.
 * Returns 0 on success, -1 if node not found. */
static int resolve_target(MdAgent *agent, const char *target_id,
                          int *x_out, int *y_out, bool verify_hit) {
    if (!target_id || target_id[0] == '\0')
        return -1;

    /* Bounds and native identity must come from a current walk, not a stale
     * snapshot after the user moved a window or another app covered it. */
    md_a11y_node_free(agent->cached_tree);
    agent->cached_tree = NULL;
    if (agent->a11y) {
        agent->cached_tree = md_a11y_walk(agent->a11y);
    }

    if (!agent->cached_tree) {
        MD_LOG_E("target resolution refused: accessibility tree unavailable");
        return -1;
    }

    const MdA11yNode *node = md_a11y_find_node_by_id(agent->cached_tree, target_id);
    if (!node) {
        MD_LOG_E("target resolution refused: ID not in current tree");
        return -1;
    }
    if (node->w <= 0 || node->h <= 0) {
        MD_LOG_E("target resolution refused: empty bounds");
        return -1;
    }

    /* Return center of bounding box */
    int64_t x = (int64_t)node->x + node->w / 2;
    int64_t y = (int64_t)node->y + node->h / 2;
    if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX) {
        MD_LOG_E("target resolution refused: centre out of range");
        return -1;
    }
    *x_out = (int)x;
    *y_out = (int)y;
    if (!verify_hit || md_a11y_target_at_point(agent->a11y, target_id, *x_out, *y_out))
        return 0;
    MD_LOG_E("target resolution refused: no matching global native hit");
    return -1;
}

/* ── Sleep helper ────────────────────────────────────────────── */

static void sleep_ms(uint32_t ms) {
    struct timespec ts = {
        .tv_sec  = ms / 1000,
        .tv_nsec = (long)(ms % 1000) * 1000000L,
    };
    nanosleep(&ts, NULL);
}

/* ── Serialize tree in the negotiated format ─────────────────── */

static char *serialize_tree(const MdA11yNode *root, MdTreeFormat fmt) {
    if (!root) return NULL;

    switch (fmt) {
    case MD_TREE_FORMAT_JSON:
        return md_a11y_to_json(root);
    case MD_TREE_FORMAT_COMPACT:
        return md_a11y_to_compact(root);
    }
    return NULL; /* MdTreeFormat is exhaustive */
}

struct MdAgentTreeJob {
    MdA11yCtx *a11y;
    MdTreeFormat format;
    pthread_t thread;
    pthread_mutex_t mu;
    bool done;
    char *data;
    MdA11yNode *baseline; /* published only by take, never by a discarded job */
};

static void *agent_tree_worker(void *data) {
    MdAgentTreeJob *job = data;
    MdA11yNode *root = md_a11y_walk(job->a11y);
    char *tree = serialize_tree(root, job->format);
    if (!tree || job->format != MD_TREE_FORMAT_JSON) {
        md_a11y_node_free(root);
        root = NULL;
    }
    pthread_mutex_lock(&job->mu);
    job->data = tree;
    job->baseline = root;
    job->done = true;
    pthread_mutex_unlock(&job->mu);
    return NULL;
}

MdAgentTreeJob *md_agent_tree_start(MdAgent *agent) {
    if (!agent || !agent->a11y) return NULL;
    MdAgentTreeJob *job = calloc(1, sizeof(*job));
    if (!job) return NULL;
    job->a11y = agent->a11y;
    job->format = agent->tree_format;
    /* No delta may refer to a previous connection's tree, even if this job
     * is cancelled before it can publish a new baseline. */
    if (job->format == MD_TREE_FORMAT_JSON) md_a11y_set_snapshot(job->a11y, NULL);
    if (pthread_mutex_init(&job->mu, NULL) != 0) {
        free(job);
        return NULL;
    }
    if (pthread_create(&job->thread, NULL, agent_tree_worker, job) != 0) {
        pthread_mutex_destroy(&job->mu);
        free(job);
        return NULL;
    }
    return job;
}

int md_agent_tree_take(MdAgentTreeJob *job, char **out) {
    if (!out) return -1;
    *out = NULL;
    if (!job) return -1;
    pthread_mutex_lock(&job->mu);
    bool done = job->done;
    if (done) {
        *out = job->data;
        job->data = NULL;
        if (*out && job->baseline) {
            md_a11y_set_snapshot(job->a11y, job->baseline);
            job->baseline = NULL;
        }
    }
    pthread_mutex_unlock(&job->mu);
    return done ? 1 : 0;
}

char *md_agent_tree_finish(MdAgentTreeJob *job) {
    if (!job) return NULL;
    pthread_join(job->thread, NULL);
    char *data = job->data;
    md_a11y_node_free(job->baseline);
    pthread_mutex_destroy(&job->mu);
    free(job);
    return data;
}

/* ── Public API ──────────────────────────────────────────────── */

MdAgent *md_agent_create(const MdAgentConfig *cfg) {
    if (!cfg) return NULL;

    MdAgent *agent = calloc(1, sizeof(MdAgent));
    if (!agent) return NULL;

    agent->a11y        = cfg->a11y;
    agent->input       = cfg->input;
    agent->input_mu = cfg->input_mu;
    agent->tree_format = cfg->tree_format;
    agent->settle_ms   = cfg->settle_ms > 0 ? cfg->settle_ms
                                             : MD_AGENT_DEFAULT_SETTLE_MS;
    if (pthread_mutex_init(&agent->mu, NULL) != 0) {
        free(agent);
        return NULL;
    }

    return agent;
}

static int md_agent_send_tree_locked(MdAgent *agent, MdStream *stream,
                                     uint32_t *seq, bool missing_ok);

/* ── Shared action pipeline ──────────────────────────────────────
 * Steps 1–5: parse JSON → resolve target → inject → settle →
 * invalidate the cached tree. Caller holds agent->mu.
 * Returns 0 on success, -1 on failure. */
static int agent_execute_locked(MdAgent *agent,
                                const uint8_t *payload, uint32_t payload_len,
                                bool *occlusion_unverified) {
    MdAction action;
    memset(&action, 0, sizeof(action));

    int ret = md_action_parse(&action, (const char *)payload, payload_len);
    if (ret < 0) {
        MD_LOG_E("failed to parse action JSON");
        return -1;
    }

    MD_LOG_I("action=%s target=%s", md_action_type_str(action.type), action.target_id[0] ? action.target_id : "(none)");

    *occlusion_unverified = false;
    bool atspi_click = false, wayland_click = false;
#ifdef __linux__
    atspi_click = action.type == MD_ACTION_CLICK && action.target_id[0] &&
                  md_atspi_is_backend(agent->a11y);
    wayland_click = atspi_click && md_atspi_wayland_session();
#endif
    /* AT-SPI verifies the hit as part of exact-element activation below.
     * No other action can use these coordinates without a native hit. */
    if (action.target_id[0] != '\0' && !wayland_click) {
        int tx, ty;
        if (resolve_target(agent, action.target_id, &tx, &ty, !atspi_click) == 0) {
            switch (action.type) {
            case MD_ACTION_CLICK:
            case MD_ACTION_DBL_CLICK:
            case MD_ACTION_RIGHT_CLICK:
                action.region[0] = tx;
                action.region[1] = ty;
                break;
            case MD_ACTION_FOCUS:
                /* Focus by clicking the element center */
                action.region[0] = tx;
                action.region[1] = ty;
                action.type = MD_ACTION_CLICK;
                break;
            default:
                break;
            }
        } else {
            /* Coordinate actions with an unresolvable target must not fall
             * through to a click at stale or (0,0) coordinates. */
            switch (action.type) {
            case MD_ACTION_CLICK:
            case MD_ACTION_DBL_CLICK:
            case MD_ACTION_RIGHT_CLICK:
            case MD_ACTION_FOCUS:
                MD_LOG_E("could not resolve target '%s'", action.target_id);
                md_action_cleanup(&action);
                return -1;
            default:
                /* key_combo, type, etc. don't need coordinates */
                break;
            }
        }
    }

    /* Do not acknowledge an action that could not be injected. */
    if (agent->input_mu) pthread_mutex_lock(agent->input_mu);
    if (!md_input_is_ready(agent->input)) {
        if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);
        MD_LOG_E("input capability unavailable");
        md_action_cleanup(&action);
        return -1;
    }

#ifdef __linux__
    if (wayland_click)
        ret = md_atspi_wayland_click(agent->a11y, action.target_id, true);
    else if (atspi_click)
        ret = md_atspi_resolve_click(agent->a11y, action.target_id,
                                     action.region[0], action.region[1], true);
    else
#endif
    if (action.type == MD_ACTION_CLICK && action.target_id[0] &&
        agent->a11y && agent->a11y->vtable->click_target)
        ret = agent->a11y->vtable->click_target(agent->a11y, action.target_id,
                                               action.region[0], action.region[1]);
    else
        ret = md_input_execute_action(agent->input, &action);
    if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);
    if (ret < 0) {
        MD_LOG_I("action injection failed");
        md_action_cleanup(&action);
        return -1;
    }

    *occlusion_unverified = wayland_click;
    md_action_cleanup(&action);
    agent->action_count++;

    /* The Wayland action already observed target-app changes, or reached
     * its bounded no-change deadline. Do not sleep again before sampling. */
    if (!wayland_click) sleep_ms(agent->settle_ms);

    /* Invalidate cached tree (UI changed) */
    if (agent->cached_tree) {
        md_a11y_node_free(agent->cached_tree);
        agent->cached_tree = NULL;
    }

    return 0;
}

/* Step 6: render the post-action UI update as a string.
 * Sets *out_is_delta when the result is a delta JSON (else full tree).
 * Deltas larger than MD_AGENT_MAX_DELTA_SIZE fall back to a full tree.
 * Caller holds agent->mu; caller frees the result. */
static char *agent_render_update_locked(MdAgent *agent, bool *out_is_delta, bool full) {
    if (!agent->a11y) return NULL;

    int delta_count = 0;
    MdA11yDelta *deltas = !full && agent->tree_format == MD_TREE_FORMAT_JSON
        ? md_a11y_diff(agent->a11y, &delta_count) : NULL;

    if (deltas && delta_count > 0) {
        char *delta_json = md_a11y_delta_to_json(deltas, delta_count);
        md_a11y_delta_free(deltas, delta_count);
        if (delta_json && strlen(delta_json) < MD_AGENT_MAX_DELTA_SIZE) {
            *out_is_delta = true;
            return delta_json;
        }
        free(delta_json);
        /* Delta too large — fall through to a full tree */
    }

    /* No delta available or no changes detected — send a full tree */
    MdA11yNode *root = md_a11y_walk(agent->a11y);
    if (!root) return NULL;
    char *tree_json = serialize_tree(root, agent->tree_format);
    if (agent->tree_format == MD_TREE_FORMAT_JSON)
        md_a11y_set_snapshot(agent->a11y, tree_json ? root : NULL);
    if (!tree_json || agent->tree_format != MD_TREE_FORMAT_JSON)
        md_a11y_node_free(root);
    *out_is_delta = false;
    return tree_json;
}

static int agent_action_update_locked(MdAgent *agent, const uint8_t *payload, uint32_t payload_len,
                                      char **update, bool *is_delta) {
    *update = NULL;
    *is_delta = false;
    bool occlusion_unverified;
    if (!payload || !payload_len ||
        agent_execute_locked(agent, payload, payload_len, &occlusion_unverified) < 0)
        return -1;
    if (agent->a11y) *update = agent_render_update_locked(agent, is_delta, occlusion_unverified);
#ifdef __linux__
    /* Compact headers are not extensible. A Wayland JSON reply always
     * carries the guarantee on the same full observation, not a partial
     * patch that could be applied to an unrelated client's baseline. */
    if (occlusion_unverified && *update && agent->tree_format == MD_TREE_FORMAT_JSON) {
        cJSON *doc = cJSON_Parse(*update);
        char *tagged = cJSON_AddStringToObject(doc, "action_guarantee", MD_AGENT_OCCLUSION_UNVERIFIED)
            ? cJSON_PrintUnformatted(doc) : NULL;
        cJSON_Delete(doc);
        free(*update);
        *update = tagged;
        if (!tagged) md_a11y_set_snapshot(agent->a11y, NULL);
    }
#endif
    return 0;
}

int md_agent_action_update(MdAgent *agent, const uint8_t *payload, uint32_t payload_len,
                           char **update, bool *is_delta) {
    if (!update || !is_delta) return -1;
    if (!agent) { *update = NULL; *is_delta = false; return -1; }
    pthread_mutex_lock(&agent->mu);
    int rc = agent_action_update_locked(agent, payload, payload_len, update, is_delta);
    pthread_mutex_unlock(&agent->mu);
    return rc;
}

int md_agent_handle_action(MdAgent *agent, MdStream *stream, uint32_t *seq,
                           const uint8_t *payload, uint32_t payload_len) {
    if (!agent || !stream || !seq) return -1;
    bool is_delta;
    char *update;
    pthread_mutex_lock(&agent->mu);
    int rc = agent_action_update_locked(agent, payload, payload_len, &update, &is_delta);
    if (update) {
        md_stream_send(stream, is_delta ? MD_PKT_UI_TREE_DELTA : MD_PKT_UI_TREE,
                       (*seq)++, (const uint8_t *)update, (uint32_t)strlen(update));
        free(update);
    }
    pthread_mutex_unlock(&agent->mu);
    return rc;
}

/* ── MCP variant: returns delta as string instead of writing to stream ── */

char *md_agent_handle_action_mcp_with_guarantee(MdAgent *agent,
        const uint8_t *payload, uint32_t payload_len, const char **guarantee) {
    if (guarantee) *guarantee = NULL;
    if (!agent || !payload || payload_len == 0)
        return NULL;

    pthread_mutex_lock(&agent->mu);
    bool occlusion_unverified;
    if (agent_execute_locked(agent, payload, payload_len, &occlusion_unverified) < 0) {
        pthread_mutex_unlock(&agent->mu);
        return NULL;
    }

    if (occlusion_unverified && guarantee) *guarantee = MD_AGENT_OCCLUSION_UNVERIFIED;
    bool is_delta = false;
    char *out = agent_render_update_locked(agent, &is_delta, occlusion_unverified);

    pthread_mutex_unlock(&agent->mu);
    return out;  /* caller frees */
}

char *md_agent_handle_action_mcp(MdAgent *agent,
                                 const uint8_t *payload, uint32_t payload_len) {
    return md_agent_handle_action_mcp_with_guarantee(agent, payload, payload_len, NULL);
}

static int md_agent_send_tree_locked(MdAgent *agent, MdStream *stream,
                                     uint32_t *seq, bool missing_ok) {
    if (!agent || !stream || !seq || !agent->a11y)
        return -1;

    /* Walk the full tree */
    MdA11yNode *root = md_a11y_walk(agent->a11y);
    if (!root)
        return missing_ok ? 0 : -1;

    /* Update cached tree */
    if (agent->cached_tree)
        md_a11y_node_free(agent->cached_tree);
    agent->cached_tree = NULL; /* walk returns a new tree; we don't cache it
                                  since the caller's tree is separate */

    /* Serialize in negotiated format */
    char *data = serialize_tree(root, agent->tree_format);
    if (!data) {
        md_a11y_node_free(root);
        return -1;
    }

    /* Send as MD_PKT_UI_TREE */
    size_t len = strlen(data);
    int ret = md_stream_send(stream, MD_PKT_UI_TREE, (*seq)++,
                             (const uint8_t *)data, (uint32_t)len);
    free(data);
    if (!ret && agent->tree_format == MD_TREE_FORMAT_JSON)
        md_a11y_set_snapshot(agent->a11y, root);
    else md_a11y_node_free(root);
    return ret;
}

int md_agent_send_tree(MdAgent *agent, MdStream *stream, uint32_t *seq) {
    if (!agent)
        return -1;

    pthread_mutex_lock(&agent->mu);
    int ret = md_agent_send_tree_locked(agent, stream, seq, false);
    pthread_mutex_unlock(&agent->mu);
    return ret;
}

int md_agent_send_delta(MdAgent *agent, MdStream *stream, uint32_t *seq) {
    if (!agent || !stream || !seq || !agent->a11y)
        return -1;

    pthread_mutex_lock(&agent->mu);
    if (agent->tree_format == MD_TREE_FORMAT_COMPACT) {
        int ret = md_agent_send_tree_locked(agent, stream, seq, true);
        pthread_mutex_unlock(&agent->mu);
        return ret;
    }

    int delta_count = 0;
    MdA11yDelta *deltas = md_a11y_diff(agent->a11y, &delta_count);

    if (!deltas || delta_count == 0) {
        pthread_mutex_unlock(&agent->mu);
        return 0; /* no changes */
    }

    char *json = md_a11y_delta_to_json(deltas, delta_count);
    md_a11y_delta_free(deltas, delta_count);

    if (!json) {
        pthread_mutex_unlock(&agent->mu);
        return -1;
    }

    size_t len = strlen(json);
    int ret = md_stream_send(stream, MD_PKT_UI_TREE_DELTA, (*seq)++,
                             (const uint8_t *)json, (uint32_t)len);
    free(json);
    pthread_mutex_unlock(&agent->mu);
    return ret;
}

uint32_t md_agent_get_action_count(const MdAgent *agent) {
    if (!agent) return 0;

    pthread_mutex_lock((pthread_mutex_t *)&agent->mu);
    uint32_t count = agent->action_count;
    pthread_mutex_unlock((pthread_mutex_t *)&agent->mu);
    return count;
}

void md_agent_destroy(MdAgent *agent) {
    if (!agent) return;

    pthread_mutex_lock(&agent->mu);
    if (agent->cached_tree)
        md_a11y_node_free(agent->cached_tree);
    pthread_mutex_unlock(&agent->mu);
    pthread_mutex_destroy(&agent->mu);

    free(agent);
}
