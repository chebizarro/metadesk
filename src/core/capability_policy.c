#include "capability_policy.h"

#include <jansson.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "win_private.h"
#include <ctype.h>
#else
#include "private_posix.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#define POLICY_MAX (256u * 1024u)

static bool valid_path(const char *s) {
    if (!s || strlen(s) >= MD_POLICY_PATH_MAX) return false;
#ifdef _WIN32
    /* Local drive paths only, with one canonical separator. */
    if (!(s[0] && isalpha((unsigned char)s[0]) && s[1] == ':' && s[2] == '/')) return false;
    s += 3;
#else
    if (*s++ != '/') return false;
#endif
    while (*s) {
        size_t n = strcspn(s, "/");
        if (!n || (n == 1 && s[0] == '.') || (n == 2 && !memcmp(s, "..", 2))) return false;
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = (unsigned char)s[i];
            if (c < 32 || c == 127 || c == '\\') return false;
#ifdef _WIN32
            if (c == ':') return false;
#endif
        }
#ifdef _WIN32
        if (s[n-1] == ' ' || s[n-1] == '.') return false;
#endif
        if (!s[n]) return true;
        s += n + 1;
    }
    return false;
}

static bool normalize_path(const char *path, char out[MD_POLICY_PATH_MAX]) {
    if (!path || strlen(path) >= MD_POLICY_PATH_MAX) return false;
    strcpy(out, path);
#ifdef _WIN32
    for (char *p = out; *p; ++p) if (*p == '\\') *p = '/';
#endif
    return valid_path(out);
}

static bool id_valid(const char *s) {
    return s && *s && strlen(s) <= 32 &&
        strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789_-") == strlen(s);
}

static bool features(const json_t *value, uint32_t *out) {
    if (!json_is_array(value) || json_array_size(value) > MD_FEATURE_COUNT) return false;
    size_t i;
    json_t *item;
    uint32_t mask = 0;
    json_array_foreach(value, i, item) {
        const char *name = json_string_value(item);
        uint32_t bit;
        if (md_features_from_strings(&name, 1, &bit) || (mask & bit)) return false;
        mask |= bit;
    }
    *out = mask;
    return true;
}

static bool contains(const char *a, const char *b) {
    size_t n = strlen(a);
#ifdef _WIN32
    return !_strnicmp(a, b, n) && (!b[n] || b[n] == '/');
#else
    return !strncmp(a, b, n) && (!b[n] || b[n] == '/');
#endif
}

#ifndef _WIN32
/* Path spelling alone misses aliases (including case/normalization aliases
 * on APFS). Compare existing ancestors by identity. A nonexistent suffix is
 * allowed in policy: startup, not parsing, decides whether a root can arm. */
static bool physical_contains(const char *a, const char *b) {
    struct stat needle, st;
    if (stat(a, &needle) != 0) return false;
    char candidate[MD_POLICY_PATH_MAX];
    strcpy(candidate, b);
    char *resolved = NULL;
    while (!(resolved = realpath(candidate, NULL))) {
        char *slash = strrchr(candidate, '/');
        if (!slash || slash == candidate) return false;
        *slash = 0;
    }
    bool found = false;
    for (;;) {
        if (stat(resolved, &st) == 0 && st.st_dev == needle.st_dev && st.st_ino == needle.st_ino) {
            found = true;
            break;
        }
        char *slash = strrchr(resolved, '/');
        if (!slash || (slash == resolved && !slash[1])) break;
        if (slash == resolved) slash[1] = 0;
        else *slash = 0;
    }
    free(resolved);
    return found;
}
#endif

static bool overlap(const char *a, const char *b) {
    if (contains(a, b) || contains(b, a)) return true;
#ifdef _WIN32
    return false;
#else
    return physical_contains(a, b) || physical_contains(b, a);
#endif
}

static bool overlaps_config(const char *path) {
#ifdef _WIN32
    char *config = md_win_default_directory("/metadesk");
    if (!config) return false;
    for (char *p = config; *p; ++p) if (*p == '\\') *p = '/';
    bool conflict = overlap(config, path);
    free(config);
    return conflict;
#else
    const char *base = getenv("HOME");
#ifdef __APPLE__
    const char *suffix = "/Library/Application Support/metadesk";
#else
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) base = xdg;
    const char *suffix = xdg && *xdg ? "/metadesk" : "/.config/metadesk";
#endif
    if (!base || *base != '/') return false;
    char config[MD_POLICY_PATH_MAX];
    size_t len = strlen(base);
    while (len && base[len-1] == '/') --len;
    if (len + strlen(suffix) >= sizeof(config)) return false;
    memcpy(config, base, len);
    strcpy(config + len, suffix);
    return overlap(config, path);
#endif
}

static bool roots(const json_t *value, MdCapabilityRoot *out, size_t *count) {
    if (!json_is_array(value) || json_array_size(value) > MD_POLICY_ROOT_MAX) return false;
    size_t i;
    json_t *item;
    json_array_foreach(value, i, item) {
        const char *id = json_string_value(json_object_get(item, "id"));
        const char *path = json_string_value(json_object_get(item, "path"));
        if (json_object_size(item) != 2 || !id_valid(id) || !normalize_path(path, out[i].path)) return false;
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(id, out[j].id) || overlap(out[i].path, out[j].path)) return false;
        strcpy(out[i].id, id);
    }
    *count = json_array_size(value);
    return true;
}

static bool parse_policy(json_t *root, const char *path, MdCapabilityPolicy *out) {
    json_t *v = json_object_get(root, "v");
    if (!json_is_integer(v) || json_integer_value(v) != 1) return false;
    const char *key;
    json_t *value;
    bool stdio_set = false;
    json_object_foreach(root, key, value) {
        if (!strcmp(key, "v")) continue;
        if (!strcmp(key, "enabled")) {
            if (!features(value, &out->enabled)) return false;
        } else if (!strcmp(key, "stdio")) {
            if (!features(value, &out->stdio)) return false;
            stdio_set = true;
        } else if (!strcmp(key, "audio_source")) {
            const char *s = json_string_value(value);
            if (!s || !*s || strlen(s) >= sizeof(out->audio_source)) return false;
            for (const unsigned char *p = (const unsigned char *)s; *p; ++p)
                if (*p < 32 || *p == 127) return false;
            strcpy(out->audio_source, s);
        } else if (!strcmp(key, "read_roots")) {
            if (!roots(value, out->read_roots, &out->read_count)) return false;
        } else if (!strcmp(key, "write_roots")) {
            if (!roots(value, out->write_roots, &out->write_count)) return false;
        } else if (!strcmp(key, "clipboard_drop")) {
            const char *id = json_string_value(value);
            if (!id_valid(id)) return false;
            strcpy(out->clipboard_drop, id);
        } else if (!strcmp(key, "shell_executable")) {
            if (!normalize_path(json_string_value(value), out->shell_executable)) return false;
        } else if (!strcmp(key, "shell_cwd")) {
            if (!normalize_path(json_string_value(value), out->shell_cwd)) return false;
        } else return false;
    }
#ifdef _WIN32
    if ((out->enabled & (MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD)) && !out->audio_source[0])
        strcpy(out->audio_source, "default");
#endif
    if (!stdio_set) out->stdio = out->enabled;
    if ((out->stdio & ~out->enabled) ||
        ((out->enabled & (MD_FEATURE_AUDIO_LIVE | MD_FEATURE_AUDIO_RECORD)) && !out->audio_source[0]))
        return false;
    bool drop_found = !out->clipboard_drop[0];
    for (size_t i = 0; i < out->write_count; ++i) {
        const MdCapabilityRoot *w = &out->write_roots[i];
        if (overlap(path, w->path) || overlaps_config(w->path)) return false;
        for (size_t j = 0; j < out->read_count; ++j)
            if (overlap(w->path, out->read_roots[j].path)) return false;
        if (!strcmp(w->id, out->clipboard_drop)) drop_found = true;
    }
    return drop_found;
}

bool md_capability_policy_load(const char *path, MdCapabilityPolicy *out) {
    if (!out) return false;
    if (!path) { *out = (MdCapabilityPolicy){0}; return true; }
    char normalized[MD_POLICY_PATH_MAX];
    if (!normalize_path(path, normalized)) return false;
    unsigned char *bytes = NULL;
    size_t size = 0;
#ifdef _WIN32
    if (!md_win_read_path(path, &bytes, &size, POLICY_MAX)) return false;
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    bool ok = !fstat(fd, &st) && md_private_regular_file(&st, geteuid()) &&
        st.st_size > 0 && st.st_size <= POLICY_MAX;
    if (ok) bytes = malloc((size_t)st.st_size + 1);
    if (bytes) {
        while (size <= (size_t)st.st_size) {
            ssize_t n = read(fd, bytes + size, (size_t)st.st_size + 1 - size);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = n == 0 && size == (size_t)st.st_size; break; }
            size += (size_t)n;
        }
        ok = ok && size == (size_t)st.st_size;
    } else ok = false;
    close(fd);
    if (!ok) { free(bytes); return false; }
#endif
    json_t *root = json_loadb((const char *)bytes, size, JSON_REJECT_DUPLICATES, NULL);
    free(bytes);
    MdCapabilityPolicy policy = {0};
    bool valid = root && parse_policy(root, normalized, &policy);
    json_decref(root);
    if (valid) *out = policy;
    return valid;
}
