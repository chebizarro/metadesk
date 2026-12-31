#include "mcp_computer_schema.h"
#include "input.h"
#include "action.h"

#include <cjson/cJSON.h>
#include <string.h>

/* The variants of an action are mutually exclusive by their allowed and
 * required field masks (destination, drag shape, and wheel form). */
typedef enum {
    ID, TARGET, COORD, START, PATH, SPACE, REGION, TEXT, KEYS, KEY, MODS,
    REPEAT, HOLD, WAIT, DX, DY, DIR, AMOUNT, EDGE, AFTER, DELIVERY, FIELD_COUNT
} Field;

typedef enum { STRING, INT, BOOL, CHOICE, POINT, PATH_ARRAY, RECT, KEY_ARRAY, KEY_NAME } Kind;

static const char *const spaces[] = {"screenshot", "normalized_1000", NULL};
static const char *const directions[] = {"up", "down", "left", "right", NULL};
static const char *const deliveries[] = {"inline", "resource_link", NULL};
static const char *const modifier_names[] = {"lctrl", "rctrl", "lshift", "rshift",
    "lalt", "ralt", "lsuper", "rsuper", NULL};

typedef struct {
    const char *name;
    Kind kind;
    int min, max;
    const char *const *choices;
} FieldDef;

#define BASIC(n, k) {.name = n, .kind = k}
#define BOUNDED(n, k, lo, hi) {.name = n, .kind = k, .min = lo, .max = hi}
#define ENUM(n, values) {.name = n, .kind = CHOICE, .choices = values}
static const FieldDef fields[FIELD_COUNT] = {
    [ID] = BOUNDED("screenshot_id", STRING, 1, MD_COMPUTER_ID_MAX),
    [TARGET] = BOUNDED("target_id", STRING, 1, sizeof(((MdAction *)0)->target_id) - 1),
    [COORD] = BASIC("coordinate", POINT), [START] = BASIC("start_coordinate", POINT),
    [PATH] = BOUNDED("path", PATH_ARRAY, 2, MD_COMPUTER_PATH_MAX),
    [SPACE] = ENUM("coordinate_space", spaces), [REGION] = BASIC("region", RECT),
    [TEXT] = BOUNDED("text", STRING, 1, 1023),
    [KEYS] = BOUNDED("keys", KEY_ARRAY, 1, MD_COMPUTER_KEYS_MAX),
    [KEY] = BASIC("key", KEY_NAME),
    [MODS] = BOUNDED("key_modifiers", KEY_ARRAY, 0, MD_COMPUTER_MODIFIERS_MAX),
    [REPEAT] = BOUNDED("repeat", INT, 1, 10),
    [HOLD] = BOUNDED("duration_ms", INT, 1, 5000), [WAIT] = BOUNDED("duration_ms", INT, 1, 10000),
    [DX] = BOUNDED("dx", INT, -120, 120), [DY] = BOUNDED("dy", INT, -120, 120),
    [DIR] = ENUM("scroll_direction", directions),
    [AMOUNT] = BOUNDED("scroll_amount", INT, 1, 120),
    [EDGE] = BOUNDED("max_long_edge", INT, MD_COMPUTER_LONG_EDGE_MIN, MD_COMPUTER_LONG_EDGE_MAX),
    [AFTER] = BASIC("screenshot_after", BOOL),
    [DELIVERY] = ENUM("image_delivery", deliveries),
};
#undef BASIC
#undef BOUNDED
#undef ENUM

#define F(field) (UINT32_C(1) << (field))
#define IMAGE (F(EDGE) | F(DELIVERY))
#define POST (F(AFTER) | IMAGE)
#define DEST(a, name, req, opt) \
    {a, name, F(ID) | F(COORD) | (req), POST | F(SPACE) | (opt)}, \
    {a, name, F(ID) | F(TARGET) | (req), POST | (opt)}
#define CLICK(a, name) DEST(a, name, 0, F(MODS))

static const struct {
    MdComputerAction action;
    const char *name;
    uint32_t required, optional;
} actions[] = {
    {MD_COMPUTER_SCREENSHOT, "screenshot", 0, IMAGE},
    {MD_COMPUTER_OBSERVE, "observe", 0, IMAGE},
    {MD_COMPUTER_ZOOM, "zoom", F(ID) | F(REGION), IMAGE},
    {MD_COMPUTER_CURSOR_POSITION, "cursor_position", 0, 0},
    DEST(MD_COMPUTER_MOUSE_MOVE, "mouse_move", 0, 0),
    CLICK(MD_COMPUTER_LEFT_CLICK, "left_click"),
    CLICK(MD_COMPUTER_RIGHT_CLICK, "right_click"),
    CLICK(MD_COMPUTER_MIDDLE_CLICK, "middle_click"),
    CLICK(MD_COMPUTER_DOUBLE_CLICK, "double_click"),
    CLICK(MD_COMPUTER_TRIPLE_CLICK, "triple_click"),
    {MD_COMPUTER_LEFT_CLICK_DRAG, "left_click_drag", F(ID) | F(START) | F(COORD), POST | F(SPACE)},
    {MD_COMPUTER_LEFT_CLICK_DRAG, "left_click_drag", F(ID) | F(START) | F(TARGET), POST | F(SPACE)},
    {MD_COMPUTER_LEFT_CLICK_DRAG, "left_click_drag", F(ID) | F(PATH), POST | F(SPACE)},
    DEST(MD_COMPUTER_LEFT_MOUSE_DOWN, "left_mouse_down", 0, 0),
    {MD_COMPUTER_LEFT_MOUSE_DOWN, "left_mouse_down", 0, POST},
    {MD_COMPUTER_LEFT_MOUSE_UP, "left_mouse_up", 0, POST},
    DEST(MD_COMPUTER_SCROLL, "scroll", F(DX) | F(DY), F(MODS)),
    DEST(MD_COMPUTER_SCROLL, "scroll", F(DIR) | F(AMOUNT), F(MODS)),
    {MD_COMPUTER_TYPE, "type", F(TEXT), POST},
    {MD_COMPUTER_KEY, "key", F(KEYS), POST | F(REPEAT)},
    {MD_COMPUTER_HOLD_KEY, "hold_key", F(KEY) | F(HOLD), POST},
    {MD_COMPUTER_WAIT, "wait", F(WAIT), POST},
};

static bool put(cJSON *parent, const char *name, cJSON *child)
{
    if (name ? cJSON_AddItemToObject(parent, name, child) : cJSON_AddItemToArray(parent, child))
        return true;
    cJSON_Delete(child);
    return false;
}

static cJSON *range_schema(const char *type, const char *min_key, const char *max_key,
                           int min, int max)
{
    cJSON *s = cJSON_CreateObject();
    if (cJSON_AddStringToObject(s, "type", type) &&
        cJSON_AddNumberToObject(s, min_key, min) && cJSON_AddNumberToObject(s, max_key, max))
        return s;
    cJSON_Delete(s);
    return NULL;
}

static cJSON *integer_schema(int min, int max)
{
    return range_schema("integer", "minimum", "maximum", min, max);
}

static cJSON *array_schema(int min, int max, cJSON *items)
{
    cJSON *s = range_schema("array", "minItems", "maxItems", min, max);
    if (put(s, "items", items)) return s;
    cJSON_Delete(s);
    return NULL;
}

static cJSON *point_schema(int max)
{
    return array_schema(2, 2, integer_schema(0, max));
}

static cJSON *key_schema(bool modifier)
{
    cJSON *s = cJSON_CreateObject();
    if (cJSON_AddStringToObject(s, "type", "string") &&
        cJSON_AddStringToObject(s, "description", modifier ?
            "HAL modifier name (Ctrl, Shift, Alt, Super, or a left/right variant)." :
            "HAL key name (case insensitive; e.g. enter, a, ctrl).")) return s;
    cJSON_Delete(s);
    return NULL;
}

static cJSON *field_schema(Field f, bool normalized)
{
    const FieldDef *d = &fields[f];
    int point_max = normalized ? 999 : INT32_MAX;
    cJSON *s = NULL;
    switch (d->kind) {
    case POINT: return point_schema(point_max);
    case PATH_ARRAY: return array_schema(d->min, d->max, point_schema(point_max));
    case RECT: return array_schema(4, 4, integer_schema(0, INT32_MAX));
    case KEY_NAME: return key_schema(false);
    case KEY_ARRAY:
        s = array_schema(d->min, d->max, key_schema(f == MODS));
        if (f != MODS || cJSON_AddBoolToObject(s, "uniqueItems", true)) return s;
        break;
    case STRING:
        s = range_schema("string", "minLength", "maxLength", d->min, d->max);
        if (cJSON_AddStringToObject(s, "description", "Length limit is in UTF-8 bytes.")) return s;
        break;
    case INT:
        s = integer_schema(d->min, d->max);
        if (f == EDGE) {
            if (cJSON_AddNumberToObject(s, "default", MD_COMPUTER_LONG_EDGE_DEFAULT)) return s;
        } else if (f != REPEAT || cJSON_AddNumberToObject(s, "default", 1)) return s;
        break;
    case BOOL:
        s = cJSON_CreateObject();
        if (cJSON_AddStringToObject(s, "type", "boolean") &&
            cJSON_AddBoolToObject(s, "default", true)) return s;
        break;
    case CHOICE: {
        s = cJSON_CreateObject();
        if (f == SPACE) {
            if (cJSON_AddStringToObject(s, "const", spaces[normalized]) &&
                (normalized || cJSON_AddStringToObject(s, "default", spaces[0]))) return s;
        } else {
            cJSON *choices = cJSON_AddArrayToObject(s, "enum");
            if (!choices) break;
            for (size_t i = 0; d->choices[i]; i++)
                if (!put(choices, NULL, cJSON_CreateString(d->choices[i]))) goto fail;
            if (f != DELIVERY || (cJSON_AddStringToObject(s, "default", deliveries[0]) &&
                cJSON_AddStringToObject(s, "description",
                    "Inline PNG, or a short-lived caller-bound link read with MCP resources/read."))) return s;
        }
        break;
    }
    }
fail:
    cJSON_Delete(s);
    return NULL;
}

static cJSON *variant_schema(size_t i, bool normalized)
{
    cJSON *s = cJSON_CreateObject();
    cJSON *props = cJSON_AddObjectToObject(s, "properties");
    cJSON *required = cJSON_AddArrayToObject(s, "required");
    cJSON *action = props ? cJSON_AddObjectToObject(props, "action") : NULL;
    if (!required || !cJSON_AddStringToObject(action, "const", actions[i].name) ||
        !cJSON_AddBoolToObject(s, "additionalProperties", false) ||
        !put(required, NULL, cJSON_CreateString("action"))) goto fail;
    uint32_t need = actions[i].required | (normalized ? F(SPACE) : 0);
    uint32_t allow = need | actions[i].optional;
    for (Field f = 0; f < FIELD_COUNT; f++) {
        if ((allow & F(f)) && !put(props, fields[f].name, field_schema(f, normalized))) goto fail;
        if ((need & F(f)) && !put(required, NULL, cJSON_CreateString(fields[f].name))) goto fail;
    }
    if ((need & F(DX)) && !put(s, "not", cJSON_Parse(
        "{\"properties\":{\"dx\":{\"const\":0},\"dy\":{\"const\":0}}}"))) goto fail;
    return s;
fail:
    cJSON_Delete(s);
    return NULL;
}

struct cJSON *md_mcp_computer_schema(void)
{
    cJSON *s = cJSON_CreateObject();
    cJSON *variants = cJSON_AddArrayToObject(s, "oneOf");
    if (!variants || !cJSON_AddStringToObject(s, "type", "object")) goto fail;
    for (size_t i = 0; i < sizeof(actions) / sizeof(actions[0]); i++) {
        if (!put(variants, NULL, variant_schema(i, false))) goto fail;
        if ((actions[i].optional & F(SPACE)) && !put(variants, NULL, variant_schema(i, true))) goto fail;
    }
    return s;
fail:
    cJSON_Delete(s);
    return NULL;
}

static bool integer(const cJSON *n, int min, int max)
{
    return cJSON_IsNumber(n) && n->valuedouble >= min && n->valuedouble <= max &&
        n->valuedouble == (int)n->valuedouble;
}

static bool utf8_string(const cJSON *node, size_t min, size_t max)
{
    if (!cJSON_IsString(node) || !node->valuestring) return false;
    const unsigned char *s = (const unsigned char *)node->valuestring;
    size_t n = strlen(node->valuestring);
    if (n < min || n > max) return false;
    for (size_t i = 0; i < n;) {
        unsigned c = s[i++];
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        unsigned tail = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (n - i < tail || (c == 0xe0 && s[i] < 0xa0) || (c == 0xed && s[i] >= 0xa0) ||
            (c == 0xf0 && s[i] < 0x90) || (c == 0xf4 && s[i] >= 0x90)) return false;
        while (tail--) if ((s[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

static int choice(const cJSON *n, const char *const *choices)
{
    if (cJSON_IsString(n) && n->valuestring)
        for (int i = 0; choices[i]; i++) if (!strcmp(n->valuestring, choices[i])) return i;
    return -1;
}

static bool vector(const cJSON *n, size_t count, int max, uint32_t *values)
{
    if (!cJSON_IsArray(n)) return false;
    size_t i = 0;
    const cJSON *entry;
    cJSON_ArrayForEach(entry, n) {
        if (i == count || !integer(entry, 0, max)) return false;
        values[i++] = (uint32_t)entry->valuedouble;
    }
    return i == count;
}

static bool point(const cJSON *n, int max, MdComputerPoint *p)
{
    uint32_t v[2];
    if (!vector(n, 2, max, v)) return false;
    *p = (MdComputerPoint){v[0], v[1]};
    return true;
}

static uint32_t keysym(const cJSON *n)
{
    return cJSON_IsString(n) && n->valuestring ? md_input_keysym_from_name(n->valuestring) : 0;
}

static bool key_array(const cJSON *n, Field f, const char **names, size_t *count)
{
    if (!cJSON_IsArray(n)) return false;
    uint32_t seen[MD_COMPUTER_MODIFIERS_MAX];
    const cJSON *entry;
    cJSON_ArrayForEach(entry, n) {
        if (*count == (size_t)fields[f].max) return false;
        uint32_t code = keysym(entry);
        if (!code) return false;
        if (f == MODS) {
            size_t i = 0;
            while (modifier_names[i] && code != md_input_keysym_from_name(modifier_names[i])) i++;
            if (!modifier_names[i]) return false;
            for (i = 0; i < *count; i++) if (code == seen[i]) return false;
            seen[*count] = code;
        }
        names[(*count)++] = entry->valuestring;
    }
    return *count >= (size_t)fields[f].min;
}

static bool extract(Field f, const cJSON *n, MdComputerArgs *a)
{
    const FieldDef *d = &fields[f];
    int v = 0;
    if (d->kind == INT) {
        if (!integer(n, d->min, d->max)) return false;
        v = (int)n->valuedouble;
    } else if (d->kind == STRING && !utf8_string(n, d->min, d->max)) return false;
    int max = a->normalized_1000 ? 999 : INT32_MAX;
    switch (f) {
    case ID: a->screenshot_id = n->valuestring; break;
    case TARGET: a->target_id = n->valuestring; break;
    case TEXT: a->text = n->valuestring; break;
    case COORD: a->has_coordinate = true; return point(n, max, &a->coordinate);
    case START: a->has_start_coordinate = true; return point(n, max, &a->start_coordinate);
    case PATH: {
        if (!cJSON_IsArray(n)) return false;
        const cJSON *entry;
        cJSON_ArrayForEach(entry, n) {
            if (a->path_len == (size_t)d->max || !point(entry, max, &a->path[a->path_len])) return false;
            a->path_len++;
        }
        return a->path_len >= (size_t)d->min;
    }
    case REGION: {
        uint32_t r[4];
        if (!vector(n, 4, INT32_MAX, r) || r[0] >= r[2] || r[1] >= r[3]) return false;
        a->region_min = (MdComputerPoint){r[0], r[1]};
        a->region_max = (MdComputerPoint){r[2], r[3]};
        break;
    }
    case KEY:
        if (!keysym(n)) return false;
        a->keys[0] = n->valuestring;
        a->key_count = 1;
        break;
    case KEYS: return key_array(n, f, a->keys, &a->key_count);
    case MODS: return key_array(n, f, a->modifiers, &a->modifier_count);
    case REPEAT: a->repeat = v; break;
    case WAIT: case HOLD: a->duration_ms = v; break;
    case DX: a->dx = v; break;
    case DY: a->dy = v; break;
    case EDGE: a->max_long_edge = v; break;
    case AFTER:
        if (!cJSON_IsBool(n)) return false;
        a->screenshot_after = cJSON_IsTrue(n);
        break;
    case DELIVERY:
        v = choice(n, deliveries);
        if (v < 0) return false;
        a->resource_link = v == 1;
        break;
    case SPACE: case DIR: case AMOUNT: break; /* handled together with related fields */
    default: return false;
    }
    return true;
}

bool md_mcp_computer_parse(const struct cJSON *args, MdComputerArgs *out)
{
    if (!out || !cJSON_IsObject(args)) return false;
    const cJSON *action = NULL, *n;
    cJSON_ArrayForEach(n, args) {
        if (!n->string) return false;
        if (!strcmp(n->string, "action")) {
            if (action) return false;
            action = n;
        }
    }
    if (!cJSON_IsString(action) || !action->valuestring) return false;
    for (size_t i = 0; i < sizeof(actions) / sizeof(actions[0]); i++) {
        if (strcmp(action->valuestring, actions[i].name)) continue;
        uint32_t allow = actions[i].required | actions[i].optional, seen = 0;
        const cJSON *nodes[FIELD_COUNT] = {0};
        cJSON_ArrayForEach(n, args) {
            if (n == action) continue;
            Field f = 0;
            while (f < FIELD_COUNT && (!(allow & F(f)) || strcmp(n->string, fields[f].name))) f++;
            if (f == FIELD_COUNT || (seen & F(f))) break;
            seen |= F(f);
            nodes[f] = n;
        }
        if (n || (seen & actions[i].required) != actions[i].required) continue;
        MdComputerArgs a = { .action = actions[i].action, .repeat = 1,
            .max_long_edge = MD_COMPUTER_LONG_EDGE_DEFAULT, .screenshot_after = !!(allow & F(AFTER)) };
        if (nodes[SPACE]) {
            int space = choice(nodes[SPACE], spaces);
            if (space < 0) return false;
            a.normalized_1000 = space == 1;
        }
        for (Field f = 0; f < FIELD_COUNT; f++)
            if (nodes[f] && !extract(f, nodes[f], &a)) return false;
        if (nodes[DIR]) {
            int dir = choice(nodes[DIR], directions);
            if (dir < 0) return false;
            int detents = (int)nodes[AMOUNT]->valuedouble;
            if (dir < 2) a.dy = dir == 0 ? detents : -detents;
            else a.dx = dir == 3 ? detents : -detents;
        }
        if (a.action == MD_COMPUTER_SCROLL && !a.dx && !a.dy) return false;
        *out = a;
        return true;
    }
    return false;
}

bool md_mcp_computer_normalized_pixel(uint32_t value, uint32_t extent, uint32_t *pixel)
{
    if (value > 999 || !extent || !pixel) return false;
    *pixel = (uint32_t)(((uint64_t)value * (extent - 1) + 499) / 999);
    return true;
}
