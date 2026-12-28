/*
 * metadesk — agent.c
 * Agent action handler: the host-side orchestrator for agent interactions.
 *
 * Flow per action:
 *   1. Parse MD_PKT_ACTION JSON → MdAction
 *   2. Pointer actions with a target_id: when the backend has a semantic
 *      action, it locates the exact native element and presses, picks,
 *      focuses or selects it, or returns a point whose native hit it has
 *      just verified. Otherwise the node is resolved (single-node lookup or
 *      a fresh walk) and the hit at its centre must be the target.
 *   3. Inject input via md_input_execute_action() where needed
 *   4. Wait settle_ms for the UI to update
 *   5. Stream: compute the tree delta and send MD_PKT_UI_TREE_DELTA (or a
 *      full tree). MCP: a compact result naming the outcome, the method and
 *      the target node, never the desktop tree.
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
#include <stdarg.h>
#include <pthread.h>
#include "log.h"
#include "md_time.h"
#define MD_LOG_TAG "agent"

/* Maximum delta JSON size before falling back to full tree (64 KB) */
#define MD_AGENT_MAX_DELTA_SIZE (64 * 1024)

/* Children of the target listed in an MCP action result */
#define MD_AGENT_RESULT_MAX_CHILDREN 24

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

/* ── Per-action record ───────────────────────────────────────── */

typedef struct {
    MdActionType type;
    char         target_id[sizeof(((MdAction *)0)->target_id)];
    const char  *method;      /* static name of the method that ran, or NULL */
    char         reason[256]; /* refusal or failure reason, or a fallback note */
    bool         refused;     /* nothing was done */
    bool         unconfirmed; /* the application did not acknowledge in time */
    bool         keyboard_unconfirmed; /* posting keys is not proof of delivery */
    bool         occlusion_unverified;
    MdA11yNode  *before;      /* owned: the target as resolved before acting */
} AgentRun;

static void run_refuse(AgentRun *run, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void run_refuse(AgentRun *run, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(run->reason, sizeof(run->reason), fmt, ap);
    va_end(ap);
    run->refused = true;
    MD_LOG_E("action refused: %s", run->reason);
}

/* ── Target resolution ───────────────────────────────────────── */

/* Resolve a target_id to the center of the node's bounding box, for
 * backends without a semantic action. Bounds and native identity come from
 * a current lookup, not a stale snapshot after the user moved a window or
 * another app covered it: the backend's single-node resolve when it has
 * one, otherwise a fresh walk. Returns 0 on success, -1 (refused) if not. */
static int resolve_target(MdAgent *agent, const char *target_id,
                          int *x_out, int *y_out, bool verify_hit, AgentRun *run) {
    md_a11y_node_free(agent->cached_tree);
    agent->cached_tree = NULL;
    const MdA11yNode *node = NULL;
    if (agent->a11y && agent->a11y->vtable && agent->a11y->vtable->resolve) {
        agent->cached_tree = md_a11y_resolve(agent->a11y, target_id, 1);
        node = agent->cached_tree;
    } else {
        if (agent->a11y) agent->cached_tree = md_a11y_walk(agent->a11y);
        if (!agent->cached_tree) {
            run_refuse(run, "accessibility tree unavailable");
            return -1;
        }
        node = md_a11y_find_node_by_id(agent->cached_tree, target_id);
    }
    if (!node) {
        run_refuse(run, "target %s is not in the current accessibility tree "
                   "(it may have closed or changed; find it again)", target_id);
        return -1;
    }
    md_a11y_node_free(run->before);
    run->before = md_a11y_node_clone(node, 1);
    if (node->w <= 0 || node->h <= 0) {
        run_refuse(run, "target %s has no on-screen bounds", target_id);
        return -1;
    }

    /* Return center of bounding box */
    int64_t x = (int64_t)node->x + node->w / 2;
    int64_t y = (int64_t)node->y + node->h / 2;
    if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX) {
        run_refuse(run, "target %s centre is out of range", target_id);
        return -1;
    }
    *x_out = (int)x;
    *y_out = (int)y;
    if (!verify_hit || md_a11y_target_at_point(agent->a11y, target_id, *x_out, *y_out))
        return 0;
    run_refuse(run, "no matching native hit: the point (%d,%d) at the centre of target %s "
               "is covered by another element, or this platform cannot confirm the hit",
               *x_out, *y_out, target_id);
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

static bool agent_input_ready(MdAgent *agent) {
    if (agent->input_mu) pthread_mutex_lock(agent->input_mu);
    bool ready = md_input_is_ready(agent->input);
    if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);
    return ready;
}

static bool is_pointer_action(MdActionType type) {
    return type == MD_ACTION_CLICK || type == MD_ACTION_DBL_CLICK ||
           type == MD_ACTION_RIGHT_CLICK || type == MD_ACTION_FOCUS;
}

/* Name of the plain input path for an action, reported in results. */
static const char *input_method(MdActionType type) {
    switch (type) {
    case MD_ACTION_CLICK: case MD_ACTION_DBL_CLICK:
    case MD_ACTION_RIGHT_CLICK: case MD_ACTION_FOCUS:
        return "coordinate-click";
    case MD_ACTION_TYPE:      return "type-text";
    case MD_ACTION_KEY_COMBO: return "key-events";
    case MD_ACTION_SCROLL:    return "scroll-events";
    case MD_ACTION_SET_VALUE: return "select-all-and-type";
    default:                  return "input";
    }
}

/* Semantic path: the backend locates the exact element natively and either
 * performs the action, or returns a point it has just verified for a pointer
 * click. Caller holds agent->mu. */
static int agent_act_semantic_locked(MdAgent *agent, MdAction *action, AgentRun *run) {
    MdA11yVerb verb = action->type == MD_ACTION_CLICK ? MD_A11Y_VERB_CLICK
                    : action->type == MD_ACTION_FOCUS ? MD_A11Y_VERB_FOCUS
                    : MD_A11Y_VERB_POINT;
    MdA11yActResult res;
    memset(&res, 0, sizeof(res));
    if (agent->input_mu) pthread_mutex_lock(agent->input_mu);
    if (!md_input_is_ready(agent->input)) {
        if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);
        run_refuse(run, "input capability unavailable");
        return -1;
    }
    MdA11yActOutcome outcome = agent->a11y->vtable->act(agent->a11y, action->target_id, verb, &res);
    int ret = 0;
    if (outcome == MD_A11Y_ACT_POINT) {
        action->region[0] = res.x;
        action->region[1] = res.y;
        if (action->type == MD_ACTION_FOCUS) action->type = MD_ACTION_CLICK;
        ret = md_input_execute_action(agent->input, action);
    }
    if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);

    if (outcome == MD_A11Y_ACT_REFUSED) {
        run_refuse(run, "%s", res.reason[0] ? res.reason : "the accessibility backend refused the target");
        return -1;
    }
    run->method = res.method ? res.method
                : outcome == MD_A11Y_ACT_POINT ? "coordinate-click" : "accessibility-action";
    run->unconfirmed = res.unconfirmed;
    snprintf(run->reason, sizeof(run->reason), "%s", res.reason);
    if (ret < 0) {
        snprintf(run->reason, sizeof(run->reason),
                 "pointer injection at the verified point (%d,%d) failed", res.x, res.y);
        MD_LOG_I("action injection failed: %s", run->reason);
        return -1;
    }
    MD_LOG_I("action=%s target=%s method=%s%s%s", md_action_type_str(run->type),
             action->target_id, run->method, run->reason[0] ? " note=" : "", run->reason);
    return 0;
}

/* ── Shared action pipeline ──────────────────────────────────────
 * Steps 1–5: parse JSON → resolve target → inject → settle →
 * invalidate the cached tree. Caller holds agent->mu.
 * Returns 0 on success, -1 on failure; run says which method ran and why
 * an action was refused or failed. */
static int agent_execute_locked(MdAgent *agent,
                                const uint8_t *payload, uint32_t payload_len,
                                AgentRun *run) {
    MdAction action;
    memset(&action, 0, sizeof(action));

    int ret = md_action_parse(&action, (const char *)payload, payload_len);
    if (ret < 0) {
        run_refuse(run, "failed to parse action JSON");
        return -1;
    }
    run->type = action.type;
    snprintf(run->target_id, sizeof(run->target_id), "%s", action.target_id);

    MD_LOG_I("action=%s target=%s", md_action_type_str(action.type), action.target_id[0] ? action.target_id : "(none)");

    /* Fail fast, before any accessibility work, when input is gone. */
    if (!agent_input_ready(agent)) {
        run_refuse(run, "input capability unavailable");
        md_action_cleanup(&action);
        return -1;
    }

    bool has_target = action.target_id[0] != '\0';
    bool atspi_click = false, wayland_click = false;
#ifdef __linux__
    atspi_click = action.type == MD_ACTION_CLICK && has_target &&
                  md_atspi_is_backend(agent->a11y);
    wayland_click = atspi_click && md_atspi_wayland_session();
#endif
    bool semantic = has_target && is_pointer_action(action.type) && !atspi_click &&
                    agent->a11y && agent->a11y->vtable && agent->a11y->vtable->act;

    const MdA11yBackend *backend = agent->a11y ? agent->a11y->vtable : NULL;
    bool verify_keys = backend && backend->prepare_text_edit && backend->finish_text_edit;
#ifdef __APPLE__
    /* Without AX there is no delivery observation, even if input is ready. */
    verify_keys = true;
#endif
    bool text_edit = verify_keys &&
        (action.type == MD_ACTION_TYPE || action.type == MD_ACTION_SET_VALUE);
    void *edit = NULL;
    if (semantic) {
        ret = agent_act_semantic_locked(agent, &action, run);
        md_action_cleanup(&action);
        if (ret < 0) return -1;
    } else {
        /* AT-SPI verifies the hit as part of exact-element activation below.
         * No other pointer action can use these coordinates without a native
         * hit. Keyboard actions do not use the target's coordinates at all. */
        if (has_target && is_pointer_action(action.type) && !wayland_click) {
            int tx, ty;
            /* Coordinate actions with an unresolvable target must not fall
             * through to a click at stale or (0,0) coordinates. */
            if (resolve_target(agent, action.target_id, &tx, &ty, !atspi_click, run) < 0) {
                md_action_cleanup(&action);
                return -1;
            }
            action.region[0] = tx;
            action.region[1] = ty;
            if (action.type == MD_ACTION_FOCUS)
                action.type = MD_ACTION_CLICK; /* focus by clicking the element centre */
        }

        /* Do not acknowledge an action that could not be injected. */
        if (agent->input_mu) pthread_mutex_lock(agent->input_mu);
        if (!md_input_is_ready(agent->input)) {
            if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);
            run_refuse(run, "input capability unavailable");
            md_action_cleanup(&action);
            return -1;
        }
        if (text_edit && backend && backend->prepare_text_edit && backend->finish_text_edit &&
            !backend->prepare_text_edit(agent->a11y, action.target_id, action.text,
                                        action.type == MD_ACTION_SET_VALUE, &edit)) {
            if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);
            run_refuse(run, "the requested target could not be verified as holding keyboard focus");
            md_action_cleanup(&action);
            return -1;
        }
        run->method = input_method(run->type);
#ifdef __linux__
        if (wayland_click) {
            run->method = "atspi-action-occlusion-unverified";
            ret = md_atspi_wayland_click(agent->a11y, action.target_id, true);
        } else if (atspi_click) {
            run->method = "atspi-action";
            ret = md_atspi_resolve_click(agent->a11y, action.target_id,
                                         action.region[0], action.region[1], true);
        } else
#endif
        ret = md_input_execute_action(agent->input, &action);
        if (agent->input_mu) pthread_mutex_unlock(agent->input_mu);
        md_action_cleanup(&action);
        if (ret < 0) {
            if (edit) backend->finish_text_edit(edit, false);
            if (atspi_click) {
                run->refused = true;
                snprintf(run->reason, sizeof(run->reason),
                         "the AT-SPI backend refused the click (see the host log)");
            } else {
                snprintf(run->reason, sizeof(run->reason), "input injection failed");
            }
            MD_LOG_I("action injection failed: %s", run->reason);
            return -1;
        }
    }

    run->occlusion_unverified = wayland_click;
    agent->action_count++;

    /* The Wayland action already observed target-app changes, or reached
     * its bounded no-change deadline. Do not sleep again before sampling. */
    if (!wayland_click) sleep_ms(agent->settle_ms);

    const char *unconfirmed = NULL;
    if (text_edit) {
        unconfirmed = backend && backend->prepare_text_edit && backend->finish_text_edit
            ? backend->finish_text_edit(edit, true) : "no AX text readback available";
    } else if (verify_keys && run->type == MD_ACTION_KEY_COMBO) {
        unconfirmed = "key events were posted but the shortcut has no verifiable result";
    }
    if (unconfirmed) {
        run->keyboard_unconfirmed = true;
        snprintf(run->reason, sizeof(run->reason), "%s", unconfirmed);
    }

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
    if (!payload || !payload_len) return -1;
    AgentRun run;
    memset(&run, 0, sizeof(run));
    int rc = agent_execute_locked(agent, payload, payload_len, &run);
    md_a11y_node_free(run.before);
    if (rc < 0) return -1;
    bool occlusion_unverified = run.occlusion_unverified;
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

/* ── MCP: compact action result ──────────────────────────────────
 * One node (or the focused node) and its direct children, never the
 * desktop tree. */

static cJSON *compact_node_json(const MdA11yNode *node) {
    cJSON *obj = md_a11y_node_to_json(node, 1);
    if (!obj) return NULL;
    cJSON *children = cJSON_GetObjectItemCaseSensitive(obj, "children");
    int count = cJSON_GetArraySize(children);
    if (count > MD_AGENT_RESULT_MAX_CHILDREN) {
        while (cJSON_GetArraySize(children) > MD_AGENT_RESULT_MAX_CHILDREN)
            cJSON_DeleteItemFromArray(children, MD_AGENT_RESULT_MAX_CHILDREN);
        cJSON_AddBoolToObject(obj, "children_truncated", true);
    }
    cJSON_AddNumberToObject(obj, "child_count", node->child_count);
    return obj;
}

static char *agent_act_report_locked(MdAgent *agent, const AgentRun *run, int rc, int64_t start_ms) {
    cJSON *doc = cJSON_CreateObject();
    if (!doc) return NULL;
    cJSON_AddStringToObject(doc, "outcome", run->keyboard_unconfirmed ? "unconfirmed" :
                            rc == 0 ? "ok" : run->refused ? "refused" : "failed");
    cJSON_AddStringToObject(doc, "action", md_action_type_str(run->type));
    if (run->target_id[0]) cJSON_AddStringToObject(doc, "target_id", run->target_id);
    if (run->method) cJSON_AddStringToObject(doc, "method", run->method);
    if (rc == 0 && (run->unconfirmed || run->keyboard_unconfirmed))
        cJSON_AddFalseToObject(doc, "confirmed");
    if (rc == 0 && run->occlusion_unverified)
        cJSON_AddStringToObject(doc, "guarantee", MD_AGENT_OCCLUSION_UNVERIFIED);
    if (run->reason[0]) cJSON_AddStringToObject(doc, rc == 0 && !run->keyboard_unconfirmed ? "note" : "reason", run->reason);

    /* The target as it is now, read from the element itself when the
     * backend can; otherwise as resolved just before the action. */
    MdA11yNode *node = run->target_id[0] ? md_a11y_resolve(agent->a11y, run->target_id, 1) : NULL;
    const MdA11yNode *shown = node ? node : run->before;
    if (shown) {
        cJSON *item = compact_node_json(shown);
        if (item) {
            cJSON_AddItemToObject(doc, "target", item);
            cJSON_AddStringToObject(doc, "observed", node ? "after" : "before");
        }
    } else if (!run->target_id[0] && rc == 0) {
        MdA11yNode *focused = md_a11y_focused_node(agent->a11y);
        cJSON *item = focused ? compact_node_json(focused) : NULL;
        if (item) cJSON_AddItemToObject(doc, "focused", item);
        md_a11y_node_free(focused);
    }
    md_a11y_node_free(node);
    cJSON_AddNumberToObject(doc, "elapsed_ms", (double)(md_now_ms() - start_ms));
    char *out = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    return out;
}

char *md_agent_act(MdAgent *agent, const uint8_t *payload, uint32_t payload_len, bool *ok) {
    if (ok) *ok = false;
    if (!agent) return NULL;
    int64_t start = md_now_ms();
    AgentRun run;
    memset(&run, 0, sizeof(run));
    run.type = MD_ACTION_UNKNOWN;
    pthread_mutex_lock(&agent->mu);
    int rc = payload && payload_len
        ? agent_execute_locked(agent, payload, payload_len, &run) : -1;
    if (rc < 0 && !run.reason[0]) run_refuse(&run, "empty action");
    char *out = agent_act_report_locked(agent, &run, rc, start);
    pthread_mutex_unlock(&agent->mu);
    md_a11y_node_free(run.before);
    if (ok) *ok = rc == 0 && !run.keyboard_unconfirmed;
    return out;
}

char *md_agent_handle_action_mcp(MdAgent *agent,
                                 const uint8_t *payload, uint32_t payload_len) {
    bool ok;
    char *out = md_agent_act(agent, payload, payload_len, &ok);
    if (ok) return out;
    free(out);
    return NULL;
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
