#ifndef MD_MCP_COMPUTER_SCHEMA_H
#define MD_MCP_COMPUTER_SCHEMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct cJSON;

#define MD_COMPUTER_LONG_EDGE_MIN 320
#define MD_COMPUTER_LONG_EDGE_MAX 1568
#define MD_COMPUTER_LONG_EDGE_DEFAULT 1280
#define MD_COMPUTER_ID_MAX 128
#define MD_COMPUTER_PATH_MAX 64
#define MD_COMPUTER_KEYS_MAX 8
#define MD_COMPUTER_MODIFIERS_MAX 4

typedef enum {
    MD_COMPUTER_SCREENSHOT, MD_COMPUTER_OBSERVE, MD_COMPUTER_ZOOM,
    MD_COMPUTER_CURSOR_POSITION, MD_COMPUTER_MOUSE_MOVE, MD_COMPUTER_LEFT_CLICK,
    MD_COMPUTER_RIGHT_CLICK, MD_COMPUTER_MIDDLE_CLICK, MD_COMPUTER_DOUBLE_CLICK,
    MD_COMPUTER_TRIPLE_CLICK, MD_COMPUTER_LEFT_CLICK_DRAG, MD_COMPUTER_LEFT_MOUSE_DOWN,
    MD_COMPUTER_LEFT_MOUSE_UP, MD_COMPUTER_SCROLL, MD_COMPUTER_TYPE, MD_COMPUTER_KEY,
    MD_COMPUTER_HOLD_KEY, MD_COMPUTER_WAIT,
} MdComputerAction;

typedef struct { uint32_t x, y; } MdComputerPoint;

typedef struct MdComputerArgs {
    MdComputerAction action;
    /* String members borrow storage from the parsed arguments object. */
    const char *screenshot_id, *target_id, *text;
    bool has_coordinate, has_start_coordinate, normalized_1000;
    MdComputerPoint coordinate, start_coordinate, path[MD_COMPUTER_PATH_MAX];
    size_t path_len;
    MdComputerPoint region_min, region_max; /* half-open zoom bounds */
    const char *keys[MD_COMPUTER_KEYS_MAX], *modifiers[MD_COMPUTER_MODIFIERS_MAX];
    size_t key_count, modifier_count;
    int dx, dy; /* HAL detents: right and up are positive */
    uint32_t repeat, duration_ms, max_long_edge;
    bool screenshot_after, resource_link;
} MdComputerArgs;

/* Owned JSON Schema object (cJSON_Delete), or NULL on allocation failure. */
struct cJSON *md_mcp_computer_schema(void);
/* Parses shape and values, not capabilities, observation IDs or live image
 * bounds. Requires an arguments tree parsed without embedded NULs (as in
 * MCP request ingress). On failure *out is unchanged. */
bool md_mcp_computer_parse(const struct cJSON *args, MdComputerArgs *out);
/* Map [0,999] onto [0,extent-1] with nearest-pixel rounding. */
bool md_mcp_computer_normalized_pixel(uint32_t value, uint32_t extent, uint32_t *pixel);

#endif
