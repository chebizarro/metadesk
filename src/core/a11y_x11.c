#include "a11y_x11.h"

#include <X11/Xmd.h>
#include <X11/extensions/XResproto.h>
#include <X11/extensions/randrproto.h>
#include <xcb/xcbext.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_WINDOWS = 1024, MAX_DEPTH = 32 };

static void *request(xcb_connection_t *c, xcb_extension_t *ext, uint8_t opcode,
                     void *message, size_t size) {
    const xcb_query_extension_reply_t *info = xcb_get_extension_data(c, ext);
    if (!info || !info->present) return NULL;
    struct iovec parts[4] = { [2] = { message, size } };
    xcb_protocol_request_t req = { 2, ext, opcode, 0 };
    unsigned seq = xcb_send_request(c, XCB_REQUEST_CHECKED, parts + 2, &req);
    if (!seq) return NULL;
    xcb_generic_error_t *error = NULL;
    void *reply = xcb_wait_for_reply(c, seq, &error);
    free(error);
    return reply;
}

/* XRes 1.2 obtains the server-observed local client PID, not the
 * client-supplied _NET_WM_PID property. */
static uint32_t owner_pid(xcb_connection_t *c, xcb_window_t window) {
    static xcb_extension_t res = { XRES_NAME, 0 };
    struct { xXResQueryClientIdsReq req; xXResClientIdSpec spec; } query = {
        .req.numSpecs = 1, .spec = { window, X_XResLocalClientPIDMask },
    };
    xXResQueryClientIdsReply *reply =
        request(c, &res, X_XResQueryClientIds, &query, sizeof query);
    uint32_t pid = 0;
    if (reply && reply->numIds == 1 && reply->length == 4) {
        xXResClientIdValue *value = (void *)(reply + 1);
        if (value->spec.mask == X_XResLocalClientPIDMask && value->length == 4)
            memcpy(&pid, value + 1, sizeof pid);
    }
    free(reply);
    return pid;
}

static int on_monitor(xcb_connection_t *c, xcb_window_t root, int x, int y) {
    static xcb_extension_t randr = { RANDR_NAME, 0 };
    /* Root geometry alone includes gaps between outputs. */
    xRRGetMonitorsReq query = { .window = root, .get_active = 1 };
    xRRGetMonitorsReply *reply = request(c, &randr, X_RRGetMonitors, &query, sizeof query);
    if (!reply) return -1;
    const char *p = (const char *)(reply + 1);
    size_t remaining = (size_t)reply->length * 4;
    int result = 0;
    for (uint32_t i = 0; i < reply->nmonitors; ++i) {
        xRRMonitorInfo m;
        if (remaining < sizeof m) { result = -1; break; }
        memcpy(&m, p, sizeof m);
        size_t size = sizeof m + (size_t)m.noutput * 4;
        if (remaining < size) { result = -1; break; }
        if (x >= m.x && y >= m.y && x < m.x + m.width && y < m.y + m.height)
            result = 1;
        p += size;
        remaining -= size;
    }
    free(reply);
    return result;
}

static xcb_atom_t atom(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(
        c, xcb_intern_atom(c, 1, strlen(name), name), NULL);
    xcb_atom_t value = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return value;
}

static xcb_get_property_reply_t *property(xcb_connection_t *c, xcb_window_t window,
                                         xcb_atom_t name, xcb_atom_t type,
                                         uint32_t words, int format) {
    if (!name || !type) return NULL;
    xcb_get_property_reply_t *p = xcb_get_property_reply(
        c, xcb_get_property(c, 0, window, name, type, 0, words), NULL);
    if (p && (p->type != type || p->format != format || p->bytes_after)) {
        free(p);
        p = NULL;
    }
    return p;
}

static xcb_translate_coordinates_reply_t *translate(xcb_connection_t *c,
    xcb_window_t from, xcb_window_t to, int x, int y) {
    xcb_translate_coordinates_reply_t *p = xcb_translate_coordinates_reply(
        c, xcb_translate_coordinates(c, from, to, x, y), NULL);
    if (p && !p->same_screen) { free(p); p = NULL; }
    return p;
}

/* Translation uses the server's stacking and input shapes. Also rule out
 * visible siblings skipped due to input shape (e.g. click-through overlays).
 * Use bounding boxes conservatively: even a transparent pixel can refuse. */
static bool no_visual_cover(xcb_connection_t *c, xcb_window_t parent,
                            xcb_window_t hit, int x, int y, unsigned *budget) {
    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(c, xcb_query_tree(c, parent), NULL);
    if (!tree) return false;
    xcb_window_t *children = xcb_query_tree_children(tree);
    bool found = false;
    int i = xcb_query_tree_children_length(tree) - 1;
    for (; i >= 0; --i) {
        if (children[i] == hit) { found = true; break; }
        if (!*budget) break;
        --*budget;
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(
            c, xcb_get_geometry(c, children[i]), NULL);
        if (!g) break;
        bool overlaps = x >= g->x - g->border_width && y >= g->y - g->border_width &&
                        x < g->x + g->width + g->border_width &&
                        y < g->y + g->height + g->border_width;
        free(g);
        if (!overlaps) continue;
        xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(
            c, xcb_get_window_attributes(c, children[i]), NULL);
        if (!a) break;
        bool covers = a->_class == XCB_WINDOW_CLASS_INPUT_OUTPUT &&
                      a->map_state == XCB_MAP_STATE_VIEWABLE;
        free(a);
        if (covers) break;
    }
    free(tree);
    return found || (!hit && i < 0);
}

static const char *window_at(xcb_connection_t *c, xcb_screen_t *screen,
                              int x, int y, MdA11yX11Window *out) {
    if (x < 0 || y < 0 || x >= screen->width_in_pixels || y >= screen->height_in_pixels ||
        x > INT16_MAX || y > INT16_MAX) return "centre outside X11 screen";
    xcb_window_t root = screen->root;
    int monitor = on_monitor(c, root, x, y);
    if (monitor <= 0) return monitor ? "X11 monitor geometry unavailable" :
                                      "centre outside active X11 monitors";

    xcb_get_property_reply_t *list = property(c, root, atom(c, "_NET_CLIENT_LIST"),
                                              XCB_ATOM_WINDOW, MAX_WINDOWS, 32);
    if (!list) return "X11 managed window list unavailable";
    xcb_window_t *clients = xcb_get_property_value(list);
    unsigned count = list->value_len, budget = MAX_WINDOWS;
    xcb_window_t parent = root, client = XCB_WINDOW_NONE;
    bool leaf = false;
    const char *reason = "X11 topmost surface is not a verified managed window";
    for (int depth = 0; depth < MAX_DEPTH; ++depth) {
        xcb_translate_coordinates_reply_t *p = translate(c, root, parent, x, y);
        if (!p) goto done;
        xcb_window_t child = p->child;
        bool clear = no_visual_cover(c, parent, child, p->dst_x, p->dst_y, &budget);
        free(p);
        if (!clear) { reason = "X11 point covered or stacking unavailable"; goto done; }
        if (!child) { leaf = true; break; }
        /* A native subwindow at the point is not verified by the toplevel's
         * accessible tree (it may be an embedded foreign surface). */
        if (client) goto done;
        for (unsigned i = 0; i < count; ++i)
            if (clients[i] == child) { client = child; break; }
        parent = child;
    }
    if (!client || !leaf) goto done;

    out->pid = owner_pid(c, client);
    if (!out->pid) { reason = "X11 client owner PID unavailable"; goto done; }
    xcb_atom_t name = atom(c, "_NET_WM_NAME"), utf8 = atom(c, "UTF8_STRING");
    xcb_get_property_reply_t *title = property(c, client, name, utf8, sizeof out->title / 4, 8);
    reason = "X11 window title missing or ambiguous";
    if (!title || !title->value_len || title->value_len >= sizeof out->title ||
        memchr(xcb_get_property_value(title), 0, title->value_len)) {
        free(title);
        goto done;
    }
    memcpy(out->title, xcb_get_property_value(title), title->value_len);
    out->title[title->value_len] = '\0';
    free(title);
    for (unsigned i = 0; i < count; ++i) {
        if (clients[i] == client) continue;
        title = property(c, clients[i], name, utf8, sizeof out->title / 4, 8);
        bool duplicate = title && title->value_len == strlen(out->title) &&
            memcmp(xcb_get_property_value(title), out->title, title->value_len) == 0;
        free(title);
        if (duplicate) {
            uint32_t pid = owner_pid(c, clients[i]);
            if (!pid || pid == out->pid) goto done;
        }
    }

    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, client), NULL);
    xcb_translate_coordinates_reply_t *origin = translate(c, client, root, 0, 0);
    xcb_get_property_reply_t *frame = property(c, client, atom(c, "_NET_FRAME_EXTENTS"),
                                               XCB_ATOM_CARDINAL, 4, 32);
    reason = "X11 client or frame geometry unavailable";
    if (g && origin && frame && frame->value_len == 4 && !g->border_width) {
        const uint32_t *e = xcb_get_property_value(frame);
        if (e[0] <= screen->width_in_pixels && e[1] <= screen->width_in_pixels &&
            e[2] <= screen->height_in_pixels && e[3] <= screen->height_in_pixels &&
            x >= origin->dst_x && y >= origin->dst_y &&
            x < origin->dst_x + g->width && y < origin->dst_y + g->height) {
            out->x = origin->dst_x - (int)e[0];
            out->y = origin->dst_y - (int)e[2];
            out->width = g->width + (int)e[0] + (int)e[1];
            out->height = g->height + (int)e[2] + (int)e[3];
            out->xid = client;
            reason = NULL;
        }
    }
    free(frame);
    free(origin);
    free(g);
done:
    free(list);
    return reason;
}

const char *md_a11y_x11_window_at(int x, int y, MdA11yX11Window *window) {
    const char *session = getenv("XDG_SESSION_TYPE"), *display = getenv("DISPLAY");
    if (!session || strcmp(session, "x11") || getenv("WAYLAND_DISPLAY") ||
        getenv("WAYLAND_SOCKET"))
        return "native X11 session not established; no compositor hit verification";
    /* Don't ask libxcb to connect to a remote DISPLAY. */
    if (!display || display[0] != ':') return "local X11 display unavailable";
    int index = 0;
    xcb_connection_t *c = xcb_connect(display, &index);
    const char *reason = "local X11 connection unavailable";
    if (!xcb_connection_has_error(c)) {
        xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
        for (; index > 0 && it.rem; --index) xcb_screen_next(&it);
        if (it.rem) reason = window_at(c, it.data, x, y, window);
    }
    xcb_disconnect(c);
    return reason;
}
