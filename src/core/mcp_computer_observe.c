#include "mcp_computer_observe.h"
#include "a11y_query.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

typedef struct { int64_t left, top, right, bottom; } Box;

static bool clip(const MdComputerTarget *t, const MdInputBounds *f, Box *box)
{
    if (t->w <= 0 || t->h <= 0 || !f->output_width || !f->output_height) return false;
    *box = (Box){t->x, t->y, (int64_t)t->x + t->w, (int64_t)t->y + t->h};
    int64_t right = (int64_t)f->output_x + f->output_width;
    int64_t bottom = (int64_t)f->output_y + f->output_height;
    if (box->left < f->output_x) box->left = f->output_x;
    if (box->top < f->output_y) box->top = f->output_y;
    if (box->right > right) box->right = right;
    if (box->bottom > bottom) box->bottom = bottom;
    return box->left < box->right && box->top < box->bottom;
}

/* Full frame: (global offset * frame / output) * delivered / frame.
 * Cancel the frame dimension before rounding; flooring the intermediate
 * frame edge would lose narrow targets. Round the final box outwards. */
static uint32_t scale_edge(uint32_t offset, uint32_t output, uint32_t delivered, bool upper)
{
    uint64_t n = (uint64_t)offset * delivered;
    return n / output + (upper && n % output != 0);
}

static bool interactive(const MdA11yNode *n)
{
    enum MdA11yRole role = md_a11y_role_lookup(n->role);
    if (role == MD_A11Y_ROLE_DESKTOP || role == MD_A11Y_ROLE_APPLICATION ||
        md_a11y_matches(n, NULL, NULL, "defunct") || md_a11y_matches(n, NULL, NULL, "disabled"))
        return false;
    return md_a11y_role_is_interactable_enum(role) ||
        md_a11y_matches(n, NULL, NULL, "focusable") || md_a11y_matches(n, NULL, NULL, "selectable");
}

typedef struct {
    const MdInputBounds *frame;
    uint32_t width, height;
    cJSON *array;
    MdComputerMarks *marks;
    bool truncated, failed;
} Collector;

static bool mark_node(const MdA11yNode *node, void *data)
{
    Collector *c = data;
    if (!node->id || !*node->id || !interactive(node)) return true;
    MdComputerTarget target = {.x = node->x, .y = node->y, .w = node->w, .h = node->h,
        .role = md_a11y_role_lookup(node->role)};
    if (strlen(node->id) >= sizeof(target.node_id)) return true;
    Box b;
    if (!clip(&target, c->frame, &b)) return true;
    if (c->marks->count == MD_COMPUTER_MARK_LIMIT) {
        c->truncated = true;
        return false;
    }
    strcpy(target.node_id, node->id);
    const MdInputBounds *f = c->frame;
    uint32_t edges[] = {
        scale_edge(b.left - f->output_x, f->output_width, c->width, false),
        scale_edge(b.top - f->output_y, f->output_height, c->height, false),
        scale_edge(b.right - f->output_x, f->output_width, c->width, true),
        scale_edge(b.bottom - f->output_y, f->output_height, c->height, true),
    };
    char id[8], name[513];
    snprintf(id, sizeof(id), "%u", (unsigned)c->marks->count + 1);
    const char *label = node->label ? node->label : "";
    size_t n = strnlen(label, sizeof(name) - 1);
    while (n && ((unsigned char)label[n] & 0xc0) == 0x80) n--;
    memcpy(name, label, n);
    name[n] = '\0';
    cJSON *item = cJSON_CreateObject();
    cJSON *bbox = cJSON_AddArrayToObject(item, "bbox");
    bool ok = bbox && cJSON_AddStringToObject(item, "id", id) &&
        cJSON_AddStringToObject(item, "role", md_a11y_role_name(target.role)) &&
        cJSON_AddStringToObject(item, "name", name);
    for (size_t i = 0; ok && i < sizeof(edges) / sizeof(*edges); i++) {
        cJSON *edge = cJSON_CreateNumber(edges[i]);
        ok = edge && cJSON_AddItemToArray(bbox, edge);
        if (!ok) cJSON_Delete(edge);
    }
    if (!ok || !cJSON_AddItemToArray(c->array, item)) {
        cJSON_Delete(item);
        c->failed = true;
        return false;
    }
    c->marks->targets[c->marks->count++] = target;
    return true;
}

bool md_mcp_computer_observe(MdA11ySnapshot *snapshot, const MdInputBounds *frame,
    uint32_t width, uint32_t height, cJSON *meta, MdComputerMarks *marks)
{
    marks->count = 0;
    cJSON *array = cJSON_AddArrayToObject(meta, "marks");
    if (!array) return false;
    MdA11yNode *owned = NULL;
    /* Match the shared tools' bounded foreground query where supported. */
    bool query = md_a11y_snapshot_query(snapshot, false, -1, &owned);
    if (!query) md_a11y_snapshot_invalidate(snapshot);
    const MdA11yNode *root = query ? owned : md_a11y_snapshot_acquire(snapshot);
    bool available = root && frame->output_width && frame->output_height && width && height;
    Collector c = {.frame = frame, .width = width, .height = height, .array = array, .marks = marks,
        .truncated = available && root->truncated};
    if (available) md_a11y_visit(root, mark_node, &c);
    if (!query) md_a11y_snapshot_release(snapshot);
    md_a11y_node_free(owned);
    return !c.failed && cJSON_AddStringToObject(meta, "a11y_status", available ? "ok" : "unavailable") &&
        cJSON_AddBoolToObject(meta, "marks_truncated", c.truncated);
}

const MdComputerTarget *md_mcp_computer_mark(const MdComputerMarks *marks, const char *id)
{
    if (!marks || !id || id[0] < '1' || id[0] > '9') return NULL;
    unsigned i = id[0] - '0';
    if (id[1]) {
        if (id[1] < '0' || id[1] > '9' || id[2]) return NULL;
        i = i * 10 + (unsigned)(id[1] - '0');
    }
    return i <= marks->count ? &marks->targets[i - 1] : NULL;
}

static MdMcpCode check(const MdComputerTarget *t, const MdA11yNode *node)
{
    if (!node || !node->id || strcmp(t->node_id, node->id) || !interactive(node) ||
        t->role != md_a11y_role_lookup(node->role) ||
        t->x != node->x || t->y != node->y || t->w != node->w || t->h != node->h)
        return MD_MCP_STALE_TARGET;
    return MD_MCP_OK;
}

MdMcpCode md_mcp_computer_target_check(MdA11ySnapshot *snapshot, const MdComputerTarget *target)
{
    MdA11yCtx *a11y = md_a11y_snapshot_backend(snapshot);
    if (!target || !target->node_id[0] || !a11y) return MD_MCP_STALE_TARGET;
    if (a11y->vtable && a11y->vtable->resolve) {
        MdA11yNode *node = md_a11y_resolve(a11y, target->node_id, 0);
        MdMcpCode code = check(target, node);
        md_a11y_node_free(node);
        return code;
    }
    md_a11y_snapshot_invalidate(snapshot);
    const MdA11yNode *root = md_a11y_snapshot_acquire(snapshot);
    MdMcpCode code = check(target, md_a11y_find_node_by_id(root, target->node_id));
    md_a11y_snapshot_release(snapshot);
    return code;
}

bool md_mcp_computer_target_center(const MdComputerTarget *t, const MdInputBounds *f, int *x, int *y)
{
    Box box;
    if (!clip(t, f, &box)) return false;
    int64_t gx = box.left + (box.right - box.left) / 2;
    int64_t gy = box.top + (box.bottom - box.top) / 2;
    if (gx > INT_MAX || gy > INT_MAX) return false;
    *x = (int)gx;
    *y = (int)gy;
    return true;
}

bool md_mcp_computer_target_point(MdA11yCtx *a11y, const MdComputerTarget *t,
    const MdInputBounds *f, int gx, int gy, int *fx, int *fy)
{
    Box box;
    if (!clip(t, f, &box) || !f->screen_width || !f->screen_height ||
        gx < box.left || gy < box.top || gx >= box.right || gy >= box.bottom)
        return false;
    uint32_t dx = (int64_t)gx - f->output_x, dy = (int64_t)gy - f->output_y;
    uint32_t x = scale_edge(dx, f->output_width, f->screen_width, true);
    uint32_t y = scale_edge(dy, f->output_height, f->screen_height, true);
    if (x >= f->screen_width || y >= f->screen_height || x > INT_MAX || y > INT_MAX) return false;
    /* Check the point the HAL will actually address, not the pre-scale point. */
    double px = f->output_x + (double)x * f->output_width / f->screen_width;
    double py = f->output_y + (double)y * f->output_height / f->screen_height;
    if (px < box.left || py < box.top || px >= box.right || py >= box.bottom ||
        px > INT_MAX || py > INT_MAX || !md_a11y_target_at_point(a11y, t->node_id, (int)px, (int)py))
        return false;
    *fx = (int)x;
    *fy = (int)y;
    return true;
}
