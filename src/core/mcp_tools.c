#include "md_compat.h"
/*
 * metadesk — mcp_tools.c
 * MCP accessibility read tools and handlers for the 9 action types.
 *
 * One FieldDef table per tool drives BOTH the JSON Schema handed to
 * the LLM and the argument extraction/validation at call time — one
 * source of truth, so the two cannot disagree.
 */
#include "mcp_tools.h"
#include "mcp_computer_schema.h"
#include "a11y_query.h"
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ── Field table ─────────────────────────────────────────────── */

typedef enum {
    FIELD_STRING,       /* fixed-size char[] in MdAction        */
    FIELD_STRING_ARRAY, /* keys[]                               */
    FIELD_INT,          /* dx / dy                             */
} FieldKind;

typedef struct {
    const char *name;
    FieldKind   kind;
    bool        required;
    const char *desc;
    size_t      offset;    /* offset of the char[] in MdAction (FIELD_STRING) */
    size_t      max_len;   /* sizeof of that char[]                    */
} FieldDef;

#define STR_FIELD(nm, req, dsc, fld) \
    { nm, FIELD_STRING, req, dsc, offsetof(MdAction, fld), sizeof(((MdAction *)0)->fld) }

static const FieldDef fields_target_only[] = {
    STR_FIELD("target_id", true, "Accessibility node ID to act on", target_id),
};
static const FieldDef fields_type_text[] = {
    STR_FIELD("target_id", true, "Accessibility node ID", target_id),
    STR_FIELD("text",      true, "Text to type",            text),
};
static const FieldDef fields_key_combo[] = {
    { "keys", FIELD_STRING_ARRAY, true, "Key names, e.g. [\"ctrl\", \"s\"]", 0, 0 },
};
static const FieldDef fields_scroll[] = {
    STR_FIELD("target_id", true,  "Accessibility node ID", target_id),
    { "dx",   FIELD_INT,    false, "Horizontal scroll delta", 0, 0 },
    { "dy",   FIELD_INT,    false, "Vertical scroll delta",   0, 0 },
};
static const FieldDef fields_set_value[] = {
    STR_FIELD("target_id", true, "Accessibility node ID", target_id),
    STR_FIELD("text",      true, "Value to set",           text),
};

/* ── Schema emission (driven by the same table) ──────────────── */

static cJSON *field_schema(const FieldDef *f)
{
    cJSON *p = cJSON_CreateObject();
    switch (f->kind) {
    case FIELD_STRING:
        cJSON_AddStringToObject(p, "type", "string");
        break;
    case FIELD_STRING_ARRAY: {
        cJSON_AddStringToObject(p, "type", "array");
        cJSON *items = cJSON_CreateObject();
        cJSON_AddStringToObject(items, "type", "string");
        cJSON_AddItemToObject(p, "items", items);
        break;
    }
    case FIELD_INT:
        cJSON_AddStringToObject(p, "type", "integer");
        break;
    }
    if (f->desc)
        cJSON_AddStringToObject(p, "description", f->desc);
    return p;
}

static cJSON *build_schema(const FieldDef *fields, int field_count)
{
    cJSON *s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "type", "object");

    cJSON *props = cJSON_CreateObject();
    cJSON *req = cJSON_CreateArray();
    for (int i = 0; i < field_count; i++) {
        cJSON_AddItemToObject(props, fields[i].name,
                              field_schema(&fields[i]));
        if (fields[i].required)
            cJSON_AddItemToArray(req, cJSON_CreateString(fields[i].name));
    }
    cJSON_AddItemToObject(s, "properties", props);
    if (cJSON_GetArraySize(req) > 0)
        cJSON_AddItemToObject(s, "required", req);
    else
        cJSON_Delete(req);
    cJSON_AddFalseToObject(s, "additionalProperties");
    return s;
}

/* ── Argument extraction + validation (driven by the same table) ── */

/* Extract arguments into `action` per the table.
 * Returns 0 on success; on failure sets *error_msg (malloc'd) and
 * returns -1. Over-length strings are errors, never silent truncation. */
static int extract_args(const FieldDef *fields, int field_count,
                        const cJSON *arguments, MdAction *action,
                        char **error_msg)
{
    if (arguments && !cJSON_IsObject(arguments)) {
        if (asprintf(error_msg, "Arguments must be an object") < 0)
            *error_msg = NULL;
        return -1;
    }

    for (int i = 0; i < field_count; i++) {
        const FieldDef *f = &fields[i];
        const cJSON *item =
            arguments ? cJSON_GetObjectItemCaseSensitive(arguments, f->name)
                      : NULL;

        if (!item) {
            if (f->required) {
                if (asprintf(error_msg, "Missing required '%s'", f->name) < 0)
                    *error_msg = NULL;
                return -1;
            }
            continue;
        }

        switch (f->kind) {
        case FIELD_STRING: {
            if (!cJSON_IsString(item)) {
                if (asprintf(error_msg, "'%s' must be a string", f->name) < 0)
                    *error_msg = NULL;
                return -1;
            }
            size_t len = strlen(item->valuestring);
            if (len >= f->max_len) {
                if (asprintf(error_msg,
                             "'%s' is %zu chars; maximum is %zu",
                             f->name, len, f->max_len - 1) < 0)
                    *error_msg = NULL;
                return -1;
            }
            char *dst = (char *)action + f->offset;
            memcpy(dst, item->valuestring, len);
            dst[len] = '\0';
            break;
        }
        case FIELD_STRING_ARRAY: {
            if (!cJSON_IsArray(item)) {
                if (asprintf(error_msg, "'%s' must be an array", f->name) < 0)
                    *error_msg = NULL;
                return -1;
            }
            int count = cJSON_GetArraySize(item);
            if (count == 0) {
                if (asprintf(error_msg, "'%s' must not be empty", f->name) < 0)
                    *error_msg = NULL;
                return -1;
            }
            if (count > MD_MAX_KEYS)
                count = MD_MAX_KEYS;
            for (int k = 0; k < count; k++) {
                const cJSON *el = cJSON_GetArrayItem(item, k);
                if (!cJSON_IsString(el)) {
                    if (asprintf(error_msg,
                                 "'%s' entries must be strings", f->name) < 0)
                        *error_msg = NULL;
                    return -1;
                }
                action->keys[action->key_count++] = strdup(el->valuestring);
            }
            break;
        }
        case FIELD_INT: {
            if (!cJSON_IsNumber(item)) {
                if (asprintf(error_msg, "'%s' must be an integer", f->name) < 0)
                    *error_msg = NULL;
                return -1;
            }
            if (strcmp(f->name, "dx") == 0)
                action->dx = item->valueint;
            else
                action->dy = item->valueint;
            break;
        }
        }
    }
    return 0;
}

/* ── Tool handler ────────────────────────────────────────────── */

typedef struct {
    MdMcpToolCtx  *ctx;
    MdActionType   action_type;
    const FieldDef *fields;
    int            field_count;
    int            read_kind;
    const cJSON   *read_schema; /* borrowed from the registered tool */
} ToolHandlerCtx;

static void append_text_content(cJSON *arr, const char *text)
{
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text);
    cJSON_AddItemToArray(arr, item);
}

static cJSON *make_text_content(const char *text)
{
    cJSON *arr = cJSON_CreateArray();
    append_text_content(arr, text);
    return arr;
}

static cJSON *tool_handler(const cJSON *arguments,
                           bool *is_error, char **error_msg,
                           void *userdata)
{
    ToolHandlerCtx *hctx = (ToolHandlerCtx *)userdata;
    MdMcpToolCtx *ctx = hctx->ctx;

    MdAction action;
    memset(&action, 0, sizeof(action));
    action.type = hctx->action_type;

    if (extract_args(hctx->fields, hctx->field_count,
                     arguments, &action, error_msg) != 0) {
        md_action_cleanup(&action);
        *is_error = true;
        return make_text_content(*error_msg ? *error_msg : "Invalid arguments");
    }

    /* Encode action to JSON for the agent pipeline */
    char *action_json = md_action_encode(&action);
    md_action_cleanup(&action);

    if (!action_json) {
        *is_error = true;
        *error_msg = strdup("Failed to encode action");
        return make_text_content("Error: action encode failed");
    }

    if (!ctx->agent) {
        *is_error = true;
        *error_msg = strdup("No agent session active");
        free(action_json);
        return make_text_content("Error: no agent session active — "
                                 "the MCP bridge was created without an agent");
    }

    if (!md_input_is_ready(ctx->input)) {
        *is_error = true;
        *error_msg = strdup("Input capability unavailable");
        free(action_json);
        return make_text_content("Error: input capability unavailable");
    }

    /* Dispatch through the agent pipeline. The result is compact: outcome,
     * method, reason and the target node, never the desktop tree. */
    bool ok = false;
    char *result_str = md_agent_act(ctx->agent, (const uint8_t *)action_json,
                                    (uint32_t)strlen(action_json), &ok);
    md_a11y_snapshot_invalidate(ctx->snapshot);
    free(action_json);

    if (!result_str) {
        *is_error = true;
        *error_msg = strdup("Action result unavailable");
        return make_text_content("Error: action result unavailable");
    }
    if (!ok) {
        *is_error = true;
        *error_msg = strdup("Action refused or failed");
    }
    cJSON *result = make_text_content(result_str);
    free(result_str);
    return result;
}

/* ── Accessibility read tools ───────────────────────────────── */

#define MD_MCP_FIND_MAX_LIMIT 500
#define MD_MCP_SUBTREE_MAX_DEPTH 64

enum { READ_FIND = 1, READ_SUBTREE, READ_NODE, READ_FOCUSED, READ_WINDOWS };

#define READ_STRING(nm, req) { nm, FIELD_STRING, req, NULL, 0, 0 }
static const FieldDef fields_windows[] = { READ_STRING("scope", false) };
static const FieldDef fields_find[] = {
    READ_STRING("scope", false),
    READ_STRING("role", false), READ_STRING("label_contains", false),
    READ_STRING("state", false), READ_STRING("format", false),
    { "limit", FIELD_INT, false, NULL, 0, 0 },
};
static const FieldDef fields_subtree[] = {
    READ_STRING("id", true), READ_STRING("format", false), READ_STRING("scope", false),
    { "depth", FIELD_INT, false, NULL, 0, 0 },
};
static const FieldDef fields_node[] = { READ_STRING("id", true) };

static cJSON *build_read_schema(const FieldDef *fields, int count)
{
    cJSON *schema = build_schema(fields, count);
    cJSON *props = cJSON_GetObjectItemCaseSensitive(schema, "properties");
    cJSON *format = cJSON_GetObjectItemCaseSensitive(props, "format");
    if (format) {
        cJSON *values = cJSON_CreateStringArray((const char *[]){"compact", "json"}, 2);
        cJSON_AddItemToObject(format, "enum", values);
        cJSON_AddStringToObject(format, "default", "compact");
    }
    cJSON *scope = cJSON_GetObjectItemCaseSensitive(props, "scope");
    if (scope) {
        cJSON_AddItemToObject(scope, "enum",
            cJSON_CreateStringArray((const char *[]){"frontmost", "all"}, 2));
        cJSON_AddStringToObject(scope, "default", "frontmost");
        cJSON_AddStringToObject(scope, "description",
            "macOS desktop queries: frontmost app only, or all GUI apps (slower). "
            "Other platforms and subtrees selected by a non-desktop id are unaffected.");
    }
    const char *names[] = { "limit", "depth" };
    for (int i = 0; i < 2; i++) {
        cJSON *p = cJSON_GetObjectItemCaseSensitive(props, names[i]);
        if (!p) continue;
        cJSON_AddNumberToObject(p, "minimum", i == 0 ? 1 : 0);
        cJSON_AddNumberToObject(p, "maximum", i == 0
            ? MD_MCP_FIND_MAX_LIMIT : MD_MCP_SUBTREE_MAX_DEPTH);
        cJSON_AddNumberToObject(p, "default", i == 0 ? 50 : 2);
    }
    return schema;
}

/* The MCP registry advertises schemas but does not validate them itself.
 * Validate the read schemas here, including additionalProperties. */
static const char *invalid_read_field(const cJSON *args, const cJSON *schema)
{
    if (args && !cJSON_IsObject(args)) return "arguments";
    const cJSON *props = cJSON_GetObjectItemCaseSensitive(schema, "properties");
    const cJSON *required = cJSON_GetObjectItemCaseSensitive(schema, "required");
    const cJSON *item;
    cJSON_ArrayForEach(item, required)
        if (!cJSON_GetObjectItemCaseSensitive(args, item->valuestring)) return item->valuestring;
    cJSON_ArrayForEach(item, args) {
        const cJSON *p = cJSON_GetObjectItemCaseSensitive(props, item->string);
        if (!p) return item->string;
        const char *type = cJSON_GetObjectItemCaseSensitive(p, "type")->valuestring;
        if (strcmp(type, "string") == 0) {
            if (!cJSON_IsString(item)) return item->string;
            const cJSON *values = cJSON_GetObjectItemCaseSensitive(p, "enum");
            if (values) {
                bool found = false;
                const cJSON *value;
                cJSON_ArrayForEach(value, values)
                    if (strcmp(item->valuestring, value->valuestring) == 0) found = true;
                if (!found) return item->string;
            }
        } else {
            if (!cJSON_IsNumber(item) || item->valuedouble < 0 ||
                item->valuedouble > INT_MAX ||
                item->valuedouble != (double)item->valueint) return item->string;
            const cJSON *min = cJSON_GetObjectItemCaseSensitive(p, "minimum");
            if (min && item->valuedouble < min->valuedouble) return item->string;
            const cJSON *max = cJSON_GetObjectItemCaseSensitive(p, "maximum");
            if (max && item->valuedouble > max->valuedouble) return item->string;
        }
    }
    return NULL;
}

static const char *read_string(const cJSON *args, const char *name)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, name));
}

static cJSON *node_detail(const MdA11yNode *node)
{
    cJSON *obj = md_a11y_node_to_json(node, 0);
    if (!obj) return NULL;
    cJSON_DeleteItemFromObjectCaseSensitive(obj, "children");
    if (!cJSON_HasObjectItem(obj, "state"))
        cJSON_AddItemToObject(obj, "state", cJSON_CreateArray());
    cJSON_AddNumberToObject(obj, "child_count", node->child_count);
    return obj;
}

static void append_window(const MdA11yNode *node, void *userdata)
{
    cJSON *obj = md_a11y_node_to_json(node, 0);
    cJSON_DeleteItemFromObjectCaseSensitive(obj, "children");
    cJSON_DeleteItemFromObjectCaseSensitive(obj, "state");
    cJSON_AddItemToArray(userdata, obj);
}

static cJSON *read_tool_handler(const cJSON *args, bool *is_error,
                                char **error_msg, void *userdata, cJSON *result)
{
    ToolHandlerCtx *hctx = userdata;
    const char *error = NULL;
    const MdA11yNode *root = NULL;
    bool acquired = false;
    MdA11yNode *query_root = NULL;
    cJSON *value = NULL;
    char *text = NULL;
    char validation_error[256];
    const char *field = invalid_read_field(args, hctx->read_schema);
    if (field) {
        snprintf(validation_error, sizeof(validation_error),
                 "Invalid '%s': read tool argument violates schema", field);
        error = validation_error;
        goto done;
    }
    const char *id = read_string(args, "id");
    bool desktop_subtree = hctx->read_kind == READ_SUBTREE && id && strcmp(id, "desktop") == 0;
    bool desktop_query = desktop_subtree || hctx->read_kind == READ_FIND ||
                         hctx->read_kind == READ_WINDOWS;
    const cJSON *depth_arg = cJSON_GetObjectItemCaseSensitive(args, "depth");
    int depth = depth_arg ? depth_arg->valueint : 2;
    const char *scope = read_string(args, "scope");
    bool all_apps = scope && strcmp(scope, "all") == 0;
    if ((desktop_subtree || (desktop_query && !all_apps)) &&
        md_a11y_snapshot_query(hctx->ctx->snapshot, all_apps,
                               desktop_subtree ? depth : -1, &query_root)) {
        root = query_root;
    } else {
        root = md_a11y_snapshot_acquire(hctx->ctx->snapshot);
        acquired = true;
    }
    if (!root) {
        error = "Accessibility snapshot unavailable";
        goto done;
    }
    const char *format = read_string(args, "format");
    bool json = format && strcmp(format, "json") == 0;
    const MdA11yNode *node = NULL;
    if (hctx->read_kind == READ_NODE || hctx->read_kind == READ_SUBTREE) {
        node = md_a11y_find_node_by_id(root, id);
        if (!node) {
            error = "Accessibility node not found";
            goto done;
        }
    }
    switch (hctx->read_kind) {
    case READ_FIND: {
        const cJSON *arg = cJSON_GetObjectItemCaseSensitive(args, "limit");
        int limit = arg ? arg->valueint : 50;
        if (limit < 1 || limit > MD_MCP_FIND_MAX_LIMIT) {
            error = "Invalid 'limit': expected an integer from 1 to 500";
            break;
        }
        const MdA11yNode **nodes = calloc((size_t)limit, sizeof(*nodes));
        if (!nodes) break;
        int count = md_a11y_find(root, read_string(args, "role"),
                                 read_string(args, "label_contains"),
                                 read_string(args, "state"), nodes, limit);
        if (json) {
            value = cJSON_CreateArray();
            for (int i = 0; i < count; i++)
                cJSON_AddItemToArray(value, node_detail(nodes[i]));
        } else {
            text = md_a11y_matches_to_compact(nodes, count);
        }
        free(nodes);
        break;
    }
    case READ_SUBTREE:
        if (json) value = md_a11y_node_to_json(node, depth);
        else text = md_a11y_query_to_compact(node, depth);
        break;
    case READ_NODE:
        value = node_detail(node);
        break;
    case READ_FOCUSED: {
        const MdA11yNode *window;
        node = md_a11y_find_focused(root, &window);
        if (!node) { error = "Focused node not found"; break; }
        value = cJSON_CreateObject();
        cJSON_AddItemToObject(value, "node", node_detail(node));
        cJSON_AddItemToObject(value, "window", window ? node_detail(window) : cJSON_CreateNull());
        break;
    }
    case READ_WINDOWS:
        value = cJSON_CreateArray();
        md_a11y_visit_windows(root, append_window, value);
        break;
    }
    if (!text && value && (json || hctx->read_kind != READ_FIND))
        text = cJSON_PrintUnformatted(value);
    if (!text && !error) error = "Failed to serialize accessibility query";
done:
    if (root && root->truncated) {
        cJSON *meta = cJSON_AddObjectToObject(result, "_meta");
        cJSON_AddBoolToObject(meta, "truncated", true);
    }
    if (acquired) md_a11y_snapshot_release(hctx->ctx->snapshot);
    md_a11y_node_free(query_root);
    cJSON_Delete(value);
    if (error) {
        *is_error = true;
        *error_msg = strdup(error);
    }
    cJSON *content = make_text_content(error ? error : text);
    free(text);
    return content;
}

/* ── Tool definitions ────────────────────────────────────────── */

typedef struct {
    const char    *name;
    const char    *description;
    MdActionType   action_type;
    const FieldDef *fields;
    int            field_count;
    int            read_kind; /* zero for actions */
} ToolDef;

#define TOOL(nm, dsc, type, flds) \
    { nm, dsc, type, flds, (int)(sizeof(flds) / sizeof((flds)[0])), 0 }
#define READ_TOOL(nm, dsc, kind, flds) \
    { nm, dsc, 0, flds, (int)(sizeof(flds) / sizeof((flds)[0])), kind }

static const ToolDef tool_defs[] = {
    TOOL("metadesk_click",       "Click a UI element by its accessibility node ID",
         MD_ACTION_CLICK,       fields_target_only),
    TOOL("metadesk_dbl_click",   "Double-click a UI element",
         MD_ACTION_DBL_CLICK,   fields_target_only),
    TOOL("metadesk_right_click", "Right-click a UI element",
         MD_ACTION_RIGHT_CLICK, fields_target_only),
    TOOL("metadesk_type",        "Type text into a UI element",
         MD_ACTION_TYPE,        fields_type_text),
    TOOL("metadesk_key_combo",   "Press a keyboard combination (e.g. ctrl+s)",
         MD_ACTION_KEY_COMBO,   fields_key_combo),
    TOOL("metadesk_scroll",      "Scroll at a UI element",
         MD_ACTION_SCROLL,      fields_scroll),
    TOOL("metadesk_focus",       "Move focus to a UI element",
         MD_ACTION_FOCUS,       fields_target_only),
    TOOL("metadesk_set_value",   "Replace the text in the focused UI element",
         MD_ACTION_SET_VALUE,   fields_set_value),
    READ_TOOL("metadesk_find", "Find nodes by role, label substring and state (case-insensitive)",
              READ_FIND, fields_find),
    READ_TOOL("metadesk_subtree", "Read a subtree; depth 0 includes only its root",
              READ_SUBTREE, fields_subtree),
    READ_TOOL("metadesk_node", "Read JSON node detail including child_count",
              READ_NODE, fields_node),
    { "metadesk_focused", "Read the focused node and its nearest frame/window/dialog/alert ancestor as JSON",
      0, NULL, 0, READ_FOCUSED },
    READ_TOOL("metadesk_windows", "List top-level frames/windows and modal dialogs/alerts as JSON",
              READ_WINDOWS, fields_windows),
};

#define TOOL_DEF_COUNT (sizeof(tool_defs) / sizeof(tool_defs[0]))

static void desktop_metadata(cJSON *result, void *userdata) {
    ToolHandlerCtx *ctx = userdata;
    MdMcpToolCtx *tools = ctx->ctx;
    cJSON *status = md_desktop_access_json(tools->desktop_status ?
        tools->desktop_status(tools->desktop_data) : tools->desktop_access);
    if (status) {
        cJSON *meta = cJSON_GetObjectItemCaseSensitive(result, "_meta");
        if (!meta) meta = cJSON_AddObjectToObject(result, "_meta");
        cJSON_AddItemToObject(meta, "metadesk/desktop_accessibility", status);
    }
}

/* ── Registration ────────────────────────────────────────────── */

static MdMcpOutcome screenshot_start(const MdMcpCaller *caller, const cJSON *args, void *data)
{
    const MdMcpToolCtx *ctx = data;
    const cJSON *geometry = cJSON_GetObjectItemCaseSensitive(args, "geometry");
    const cJSON *region = cJSON_GetObjectItemCaseSensitive(args, "region");
    MdMcpOutcome invalid = { .code = MD_MCP_INVALID_ARGS };
    uint64_t generation = 0;
    if (geometry) {
        const char *p = cJSON_GetStringValue(geometry);
        if (!p || *p < '1' || *p > '9') return invalid;
        for (; *p; ++p) {
            if (*p < '0' || *p > '9' || generation > (UINT64_MAX - (*p - '0')) / 10)
                return invalid;
            generation = generation * 10 + (*p - '0');
        }
    }
    uint32_t rect[4];
    if (region) {
        if (!generation || !cJSON_IsArray(region) || cJSON_GetArraySize(region) != 4)
            return invalid;
        for (int i = 0; i < 4; ++i) {
            const cJSON *item = cJSON_GetArrayItem(region, i);
            double n = cJSON_GetNumberValue(item);
            if (!cJSON_IsNumber(item) || !(n >= (i >= 2 ? 1 : 0) && n <= UINT32_MAX) ||
                (double)(uint32_t)n != n) return invalid;
            rect[i] = (uint32_t)n;
        }
    }
    return ctx->host_providers->screenshot_start(ctx->host_provider_context, caller,
                                                 region ? rect : NULL, generation);
}

static MdMcpOutcome screenshot_get(const MdMcpCaller *caller, const cJSON *args, void *data)
{
    (void)data;
    return md_mcp_operation_take(caller,
        cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "handle")));
}

static uint32_t cancel_feature(const cJSON *args, void *data)
{
    (void)data;
    const char *feature = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "feature"));
    if (!feature) return 0;
    if (!strcmp(feature, "screenshot")) return MD_FEATURE_SCREENSHOT;
    return !strcmp(feature, "audio-record") ? MD_FEATURE_AUDIO_RECORD : 0;
}

static MdMcpOutcome capability_cancel(const MdMcpCaller *caller, const cJSON *args, void *data)
{
    (void)data;
    return md_mcp_operation_cancel(caller,
        cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "handle")));
}

int md_mcp_register_media_cancel(MdMcpServer *server, uint32_t features)
{
    features &= MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_RECORD;
    if (!features || !md_mcp_server_context(server)) return 0;
    static const char *const keys[] = { "handle", "feature" };
    cJSON *schema = cJSON_Parse("{\"type\":\"object\",\"additionalProperties\":false,"
        "\"required\":[\"handle\",\"feature\"],\"properties\":{"
        "\"handle\":{\"type\":\"string\",\"pattern\":\"^[0-9a-f]{32}$\"},\"feature\":{\"enum\":[]}}}");
    cJSON *properties = cJSON_GetObjectItemCaseSensitive(schema, "properties");
    cJSON *allowed = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(properties, "feature"), "enum");
    const char *names[2];
    int count = md_features_to_strings(features, names, 2);
    for (int i = 0; allowed && i < count; ++i) {
        cJSON *name = cJSON_CreateString(names[i]);
        if (!cJSON_AddItemToArray(allowed, name)) { cJSON_Delete(name); break; }
    }
    MdMcpTool tool = {
        .name = "metadesk_capability_cancel", .description = "Cancel a media operation or discard its retained result.",
        .input_schema = schema, .contextual = capability_cancel, .select_feature = cancel_feature,
        .required_caps = MD_CAP_AGENT, .required_feature = features,
        .argument_keys = keys, .required_arguments = 2, .argument_count = 2,
    };
    if (!allowed || cJSON_GetArraySize(allowed) != count || md_mcp_server_register_tool(server, &tool)) {
        cJSON_Delete(schema);
        return -1;
    }
    return 0;
}

static MdMcpOutcome computer_call(const MdMcpCaller *caller, const cJSON *json, void *data)
{
    MdMcpToolCtx *ctx = data;
    MdComputerArgs args;
    if (!md_mcp_computer_parse(json, &args)) return (MdMcpOutcome){.code = MD_MCP_INVALID_ARGS};
    if (args.resource_link || args.target_id || args.action == MD_COMPUTER_OBSERVE ||
        args.action == MD_COMPUTER_CURSOR_POSITION)
        return (MdMcpOutcome){.code = MD_MCP_UNAVAILABLE};
    return ctx->host_providers->computer(ctx->host_provider_context, caller, &args);
}

int md_mcp_register_computer(MdMcpServer *server, MdMcpToolCtx *ctx)
{
    if (!ctx->host_providers || !ctx->host_providers->computer) return 0;
    MdMcpTool tool = {.name = "metadesk_computer",
        .description = "Capture the opted-in desktop or perform a pixel-addressed input action. "
                       "Use the latest screenshot_id for pointer coordinates; input effects are unverified.",
        .required_caps = MD_CAP_AGENT | MD_CAP_INPUT, .required_feature = MD_FEATURE_SCREENSHOT,
        .concurrent = true, .large_reply = true, .parses_arguments = true,
        .contextual = computer_call, .userdata = ctx,
        .input_schema = md_mcp_computer_schema()};
    if (!tool.input_schema) return -1;
    if (!md_mcp_server_register_tool(server, &tool)) return 0;
    cJSON_Delete(tool.input_schema);
    return -1;
}

int md_mcp_register_screenshot_tools(MdMcpServer *server, MdMcpToolCtx *ctx)
{
    if (!md_mcp_server_context(server) || !ctx->host_providers ||
        !ctx->host_providers->screenshot_start) return 0;
    static const char *const start_keys[] = { "region", "geometry" };
    static const char *const get_keys[] = { "handle" };
#define HANDLE_SCHEMA "\"handle\":{\"type\":\"string\",\"pattern\":\"^[0-9a-f]{32}$\"}"
    static const struct {
        const char *name, *description, *schema;
        MdMcpOutcome (*handler)(const MdMcpCaller *, const cJSON *, void *);
        const char *const *keys;
        size_t required, count;
    } tools[] = {
        { "metadesk_screenshot", "Start one screenshot of the armed source. Do not automatically retry.",
          "{\"type\":\"object\",\"additionalProperties\":false,"
          "\"dependentRequired\":{\"region\":[\"geometry\"]},\"properties\":{"
          "\"region\":{\"type\":\"array\",\"minItems\":4,\"maxItems\":4,\"items\":false,"
          "\"prefixItems\":[{\"type\":\"integer\",\"minimum\":0,\"maximum\":4294967295},"
          "{\"type\":\"integer\",\"minimum\":0,\"maximum\":4294967295},"
          "{\"type\":\"integer\",\"minimum\":1,\"maximum\":4294967295},"
          "{\"type\":\"integer\",\"minimum\":1,\"maximum\":4294967295}]},"
          "\"geometry\":{\"type\":\"string\",\"pattern\":\"^[1-9][0-9]{0,19}$\"}}}",
          screenshot_start, start_keys, 0, 2 },
        { "metadesk_screenshot_get", "Collect a screenshot as image/png.",
          "{\"type\":\"object\",\"additionalProperties\":false,\"required\":[\"handle\"],"
          "\"properties\":{" HANDLE_SCHEMA "}}", screenshot_get, get_keys, 1, 1 },
    };
#undef HANDLE_SCHEMA
    for (size_t i = 0; i < sizeof(tools) / sizeof(*tools); ++i) {
        MdMcpTool tool = {
            .name = tools[i].name, .description = tools[i].description,
            .input_schema = cJSON_Parse(tools[i].schema), .contextual = tools[i].handler,
            .concurrent = true,
            .required_caps = MD_CAP_AGENT, .required_feature = MD_FEATURE_SCREENSHOT,
            .userdata = ctx, .argument_keys = tools[i].keys,
            .required_arguments = tools[i].required, .argument_count = tools[i].count,
        };
        if (!tool.input_schema || md_mcp_server_register_tool(server, &tool)) {
            cJSON_Delete(tool.input_schema);
            while (i) md_mcp_server_unregister_tool(server, tools[--i].name);
            return -1;
        }
    }
    return 0;
}

int md_mcp_register_tools(MdMcpServer *server, MdMcpToolCtx *tool_ctx)
{
    if (!server || !tool_ctx) return -1;

    /* Allocate handler contexts on the heap — one per tool.
     * These are owned by the caller via tool_ctx and must outlive the server. */
    ToolHandlerCtx *hctxs = calloc(TOOL_DEF_COUNT, sizeof(ToolHandlerCtx));
    if (!hctxs) return -1;
    tool_ctx->_handler_ctxs = hctxs;

    bool register_actions = md_input_is_ready(tool_ctx->input);
    for (size_t i = 0; i < TOOL_DEF_COUNT; i++) {
        if (!tool_defs[i].read_kind && !register_actions)
            continue;
        hctxs[i].ctx = tool_ctx;
        hctxs[i].action_type = tool_defs[i].action_type;
        hctxs[i].fields = tool_defs[i].fields;
        hctxs[i].field_count = tool_defs[i].field_count;
        hctxs[i].read_kind = tool_defs[i].read_kind;

        MdMcpTool tool = {
            .name = tool_defs[i].name,
            .description = tool_defs[i].description,
            .input_schema = tool_defs[i].read_kind
                ? build_read_schema(tool_defs[i].fields, tool_defs[i].field_count)
                : build_schema(tool_defs[i].fields, tool_defs[i].field_count),
            .handler = tool_defs[i].read_kind ? NULL : tool_handler,
            .read_handler = tool_defs[i].read_kind ? read_tool_handler : NULL,
            .concurrent = tool_defs[i].read_kind != 0,
            .ordered_input = tool_defs[i].read_kind == 0,
            .userdata = &hctxs[i],
            .result_metadata = desktop_metadata,
            /* As for session packets: trees need agent, actions agent+input. */
            .required_caps = tool_defs[i].read_kind
                ? MD_CAP_AGENT : MD_CAP_AGENT | MD_CAP_INPUT,
        };

        hctxs[i].read_schema = tool.input_schema;
        if (!tool.input_schema || md_mcp_server_register_tool(server, &tool) != 0) {
            if (tool.input_schema)
                cJSON_Delete(tool.input_schema);
            for (size_t j = 0; j < i; j++) {
                if (hctxs[j].ctx)
                    md_mcp_server_unregister_tool(server, tool_defs[j].name);
            }
            free(hctxs);
            tool_ctx->_handler_ctxs = NULL;
            return -1;
        }
    }

    return 0;
}

void md_mcp_tools_cleanup(MdMcpToolCtx *tool_ctx)
{
    if (!tool_ctx) return;
    free(tool_ctx->_handler_ctxs);
    tool_ctx->_handler_ctxs = NULL;
}
