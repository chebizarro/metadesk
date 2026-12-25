#include "clipboard_files.h"
#include "file_actions.h"
#include "session.h"

#include <openssl/evp.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <wchar.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define CLIP_BYTES (64u * 1024 * 1024)
#define CLIP_NAME 255u

typedef struct {
#ifdef _WIN32
    HANDLE file;
#else
    int fd;
#endif
    char name[CLIP_NAME + 1];
    uint64_t size;
} Source;

typedef struct {
    uint64_t id;
    MdFeatureOperation *op;
    uint64_t deadline, size;
    EVP_MD_CTX *hash;
    MdFileStage *stage;
    uint8_t buffer[MD_FEATURE_DATA_MAX];
    size_t buffered;
} Entry;

typedef struct {
    char offer[33];
    uint64_t bytes, transferred, id, deadline;
    size_t count, index;
    MdFeatureOperation *op;
    Entry entry;
    bool commit_sent;
} Batch;

struct ClientClipboardFiles {
    ClientClipboardWire wire;
    Batch down, up;
    uint64_t watch, revision, watch_deadline;
    bool watching, seen, disabled, watch_stopped;
    char *directory;
    MdClipboardFiles paths;
    Source sources[MD_CLIPBOARD_MAX_FILES];
    const char *notice;
};

static bool equal(const cJSON *json, const char *key, const char *value) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    return cJSON_IsString(item) && !strcmp(item->valuestring, value);
}
static bool number(const cJSON *json, const char *key, uint64_t max, uint64_t *out) {
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!cJSON_IsNumber(n) || !(n->valuedouble >= 0 && n->valuedouble <= (double)max) ||
        n->valuedouble != (uint64_t)n->valuedouble) return false;
    *out = (uint64_t)n->valuedouble;
    return true;
}
static bool offer_id(const cJSON *json, char value[33]) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, "offer");
    if (!cJSON_IsString(item) || strlen(item->valuestring) != 32 ||
        strspn(item->valuestring, "0123456789abcdef") != 32) return false;
    strcpy(value, item->valuestring);
    return true;
}

static bool filename(const char *name) {
    size_t length = strlen(name);
    if (!length || length > CLIP_NAME || name[length-1] == '.' || name[length-1] == ' ' ||
        !md_clipboard_text_valid((const uint8_t *)name, length)) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned c = (unsigned char)name[i];
        if (c < 32 || c == 127 || strchr("\\/:\"<>|?*", (int)c)) return false;
    }
    /* On Windows a device leaf must not reach any filesystem operation. */
    char stem[CLIP_NAME + 1];
    size_t n = strcspn(name, ".");
    while (n && name[n-1] == ' ') --n;
    for (size_t i = 0; i < n; ++i) {
        unsigned c = (unsigned char)name[i];
        stem[i] = c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : (char)c;
    }
    stem[n] = 0;
    if (!strcmp(stem, "CON") || !strcmp(stem, "PRN") || !strcmp(stem, "NUL") ||
        !strcmp(stem, "AUX") || !strcmp(stem, "CONIN$") || !strcmp(stem, "CONOUT$")) return false;
    if ((!strncmp(stem, "COM", 3) || !strncmp(stem, "LPT", 3)) &&
        ((n == 4 && stem[3] >= '0' && stem[3] <= '9') ||
         (n == 5 && (unsigned char)stem[3] == 0xc2 &&
          strchr("\xb9\xb2\xb3", (unsigned char)stem[4])))) return false;
    return true;
}

#ifdef _WIN32
#define PATH_SEP '\\'
static wchar_t *wide(const char *path) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *w = n ? malloc((size_t)n * sizeof(*w)) : NULL;
    if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, w, n) == n) return w;
    free(w);
    return NULL;
}
static bool private_directory(const wchar_t *path) {
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;OICI;FA;;;OW)", SDDL_REVISION_1, &sd, NULL)) return false;
    SECURITY_ATTRIBUTES attributes = {sizeof(attributes), sd, FALSE};
    bool ok = CreateDirectoryW(path, &attributes);
    LocalFree(sd);
    return ok;
}
static char *spool_create(void) {
    wchar_t path[MAX_PATH + 50];
    DWORD n = GetTempPathW(MAX_PATH, path);
    GUID guid;
    if (!n || n >= MAX_PATH || FAILED(CoCreateGuid(&guid)) ||
        !StringFromGUID2(&guid, path + n, 42) || !private_directory(path)) return NULL;
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, NULL, 0, NULL, NULL);
    char *s = bytes ? malloc((size_t)bytes) : NULL;
    if (s && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, s, bytes, NULL, NULL) == bytes)
        return s;
    RemoveDirectoryW(path);
    free(s);
    return NULL;
}
static bool make_dir(const char *path) {
    wchar_t *w = wide(path);
    bool ok = w && private_directory(w);
    free(w);
    return ok;
}
static void remove_path(const char *path, bool directory) {
    wchar_t *w = wide(path);
    if (w) { if (directory) RemoveDirectoryW(w); else DeleteFileW(w); }
    free(w);
}
static bool source_open(Source *s, const char *path) {
    wchar_t *w = wide(path);
    s->file = w ? CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, NULL) : INVALID_HANDLE_VALUE;
    free(w);
    BY_HANDLE_FILE_INFORMATION id;
    LARGE_INTEGER size;
    return s->file != INVALID_HANDLE_VALUE && GetFileType(s->file) == FILE_TYPE_DISK &&
        GetFileInformationByHandle(s->file, &id) && id.nNumberOfLinks == 1 &&
        !(id.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        GetFileSizeEx(s->file, &size) && size.QuadPart >= 0 && (s->size = (uint64_t)size.QuadPart, true);
}
static void source_close(Source *s) { if (s->file != INVALID_HANDLE_VALUE) CloseHandle(s->file); }
static bool source_read(Source *s, void *data, size_t size) {
    DWORD n;
    return ReadFile(s->file, data, (DWORD)size, &n, NULL) && n == size;
}
#else
#define PATH_SEP '/'
static char *spool_create(void) {
    const char *root = getenv("TMPDIR");
    if (!root || *root != '/') root = "/tmp";
    size_t len = strlen(root) + sizeof("/.metadesk-clipboard-XXXXXX");
    char *path = malloc(len);
    if (!path) return NULL;
    snprintf(path, len, "%s%s.metadesk-clipboard-XXXXXX", root, root[strlen(root)-1] == '/' ? "" : "/");
    if (mkdtemp(path)) return path;
    free(path);
    return NULL;
}
static bool make_dir(const char *path) { return !mkdir(path, 0700); }
static void remove_path(const char *path, bool directory) {
    if (directory) rmdir(path);
    else unlink(path);
}
static bool source_open(Source *s, const char *path) {
    s->fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    return s->fd >= 0 && !fstat(s->fd, &st) && S_ISREG(st.st_mode) &&
        st.st_nlink == 1 && st.st_size >= 0 && (s->size = (uint64_t)st.st_size, true);
}
static void source_close(Source *s) { if (s->fd >= 0) close(s->fd); }
static bool source_read(Source *s, void *data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        ssize_t n = read(s->fd, (uint8_t *)data + offset, size - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        offset += (size_t)n;
    }
    return true;
}
#endif

static bool spool_leaf(ClientClipboardFiles *c, const char *name) {
    size_t index = c->paths.count;
    if (index >= MD_CLIPBOARD_MAX_FILES || !filename(name)) return false;
    size_t capacity = strlen(c->directory) + strlen(name) + 8;
    char *full = malloc(capacity);
    if (!full) return false;
    int dir_len = snprintf(full, capacity, "%s%c%zu", c->directory, PATH_SEP, index);
    if (!make_dir(full)) { free(full); return false; }
    snprintf(full + dir_len, capacity - (size_t)dir_len, "%c%s", PATH_SEP, name);
    c->paths.paths[c->paths.count++] = full;
    return true;
}

static void spool_clear(ClientClipboardFiles *c) {
    for (size_t i = 0; i < c->paths.count; ++i) {
        char *path = c->paths.paths[i];
        remove_path(path, false);
        *strrchr(path, PATH_SEP) = 0;
        remove_path(path, true);
    }
    md_clipboard_files_clear(&c->paths);
    if (c->directory) remove_path(c->directory, true);
    free(c->directory);
    c->directory = NULL;
}

static void entry_clear(ClientClipboardFiles *c, Batch *b, MdWireFeature feature, bool cancel) {
    Entry *e = &b->entry;
    if (e->id) c->wire.retire(c->wire.context, e->id, feature, cancel);
    md_file_stage_destroy(e->stage);
    EVP_MD_CTX_free(e->hash);
    *e = (Entry){0};
}
static void clear_down(ClientClipboardFiles *c, bool cancel, bool preserve_spool) {
    entry_clear(c, &c->down, MD_WIRE_FILES_READ, cancel);
    c->down = (Batch){0};
    if (!preserve_spool) spool_clear(c);
}
static void clear_up(ClientClipboardFiles *c, bool cancel) {
    entry_clear(c, &c->up, MD_WIRE_FILES_WRITE, cancel);
    if (c->up.id) c->wire.retire(c->wire.context, c->up.id, MD_WIRE_FILES_WRITE, cancel);
    for (size_t i = 0; i < c->up.count; ++i) source_close(&c->sources[i]);
    c->up = (Batch){0};
}

ClientClipboardFiles *client_clipboard_files_create(ClientClipboardWire wire) {
    ClientClipboardFiles *c = calloc(1, sizeof(*c));
    if (c) c->wire = wire;
    return c;
}

void client_clipboard_files_destroy(ClientClipboardFiles *c) {
    if (!c) return;
    clear_down(c, false, false);
    clear_up(c, false);
    if (c->watch) c->wire.retire(c->wire.context, c->watch, MD_WIRE_FILES_READ, false);
    free(c);
}

void client_clipboard_files_cancel(ClientClipboardFiles *c) {
    if (!c) return;
    clear_down(c, true, false);
    clear_up(c, true);
    c->notice = "Clipboard file transfer cancelled";
}
bool client_clipboard_files_busy(const ClientClipboardFiles *c) {
    return c && (c->up.count || c->down.count);
}
const char *client_clipboard_files_notice(const ClientClipboardFiles *c) { return c ? c->notice : NULL; }

static void old_host(ClientClipboardFiles *c) {
    clear_down(c, true, false);
    clear_up(c, true);
    if (c->watch) c->wire.retire(c->wire.context, c->watch, MD_WIRE_FILES_READ, true);
    c->watch = 0;
    c->disabled = true;
    c->notice = NULL;
}

static bool entry_start(ClientClipboardFiles *c, Batch *b, bool write, uint64_t now) {
    cJSON *args = cJSON_CreateObject();
    Source *source = &c->sources[b->index];
    bool ok = args && cJSON_AddStringToObject(args, "clipboard_offer", b->offer) &&
        cJSON_AddNumberToObject(args, "index", (double)b->index) &&
        (!write || (cJSON_AddStringToObject(args, "name", source->name) &&
                    cJSON_AddNumberToObject(args, "size", (double)source->size)));
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    MdWireFeature feature = write ? MD_WIRE_FILES_WRITE : MD_WIRE_FILES_READ;
    MdFeatureOperation *op = ok && hash && EVP_DigestInit_ex(hash, EVP_sha256(), NULL) == 1 ?
        c->wire.start(c->wire.context, feature, args) : NULL;
    cJSON_Delete(args);
    if (!op) { EVP_MD_CTX_free(hash); return false; }
    b->entry = (Entry){.op = op, .id = op->id, .hash = hash, .size = write ? source->size : 0,
        .deadline = md_feature_stall_deadline(feature, now)};
    return true;
}

static bool receipt(Entry *e, const cJSON *json) {
    unsigned char digest[32];
    char hex[65];
    if (EVP_DigestFinal_ex(e->hash, digest, NULL) != 1) return false;
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(hex + 2*i, 3, "%02x", digest[i]);
    return equal(json, "sha256", hex);
}

static void source_sample(ClientClipboardFiles *c, MdClipboard *clipboard, uint32_t grants) {
    uint64_t revision, after;
    if (!md_clipboard_revision(clipboard, &revision) || (c->seen && c->revision == revision)) return;
    MdClipboardFiles files;
    MdClipboardFilesResult result = md_clipboard_read_files(clipboard, &files);
    if (!md_clipboard_revision(clipboard, &after) || revision != after) {
        md_clipboard_files_clear(&files);
        return;
    }
    c->revision = revision;
    c->seen = true;
    if (result == MD_CLIPBOARD_FILES_OK && md_clipboard_files_echo(clipboard, &files)) {
        md_clipboard_files_clear(&files);
        return;
    }
    clear_up(c, true);
    clear_down(c, true, false);
    if (result == MD_CLIPBOARD_FILES_TOO_MANY)
        c->notice = "Clipboard offer exceeds 64 files; use Send/Receive";
    if (result != MD_CLIPBOARD_FILES_OK) return;
    if (!(grants & MD_FEATURE_FILES_WRITE)) {
        md_clipboard_files_clear(&files);
        c->notice = "Clipboard files not sent: files-write not granted";
        return;
    }
    for (size_t i = 0; i < files.count; ++i) {
        const char *name = files.paths[i];
        for (const char *p = name; *p; ++p) if (*p == '/' || *p == '\\') name = p + 1;
        if (!filename(name)) { c->notice = "Clipboard contains an unsupported filename"; goto fail; }
        Source *source = &c->sources[c->up.count++];
        if (!source_open(source, files.paths[i])) { c->notice = "Cannot read a clipboard file"; goto fail; }
        if (source->size > CLIP_BYTES - c->up.bytes) {
            c->notice = "Clipboard offer exceeds 64 MiB; use Send/Receive";
            goto fail;
        }
        strcpy(source->name, name);
        c->up.bytes += source->size;
    }
    md_clipboard_files_clear(&files);
    c->notice = "Sending clipboard files…";
    return;
fail:
    md_clipboard_files_clear(&files);
    clear_up(c, false);
}

static void entry_progress(ClientClipboardFiles *c, Batch *b, bool write, uint64_t now) {
    Entry *e = &b->entry;
    MdFeatureOperation *op = e->op;
    if (!op || !op->opened) return;
    MdFeatureFlow *flow = &op->flow[write ? MD_FEATURE_VIEWER : MD_FEATURE_HOST];
    MdFeatureFrame f = {.feature = op->feature, .operation_id = op->id, .position = flow->next};
    if (write && flow->next < flow->cap) {
        size_t length = (size_t)(flow->cap - flow->next);
        if (length > sizeof(e->buffer)) goto fail;
        if (!e->buffered) {
            if (!source_read(&c->sources[b->index], e->buffer, length) ||
                EVP_DigestUpdate(e->hash, e->buffer, length) != 1) goto fail;
            e->buffered = length;
        }
        f.kind = MD_FEATURE_DATA;
        f.body = e->buffer;
        f.body_len = e->buffered;
        if (c->wire.send(c->wire.context, &f, MD_SEND_PROGRESS)) {
            flow->next += e->buffered;
            e->buffered = 0;
            e->deadline = md_feature_stall_deadline(op->feature, now);
        }
    } else if (!write && flow->next == flow->cap) {
        uint64_t left = e->size - flow->next;
        f.kind = MD_FEATURE_CREDIT;
        f.value = left < MD_FEATURE_DATA_MAX ? (uint32_t)left : MD_FEATURE_DATA_MAX;
        if ((f.value || flow->next != flow->consumed) && c->wire.send(c->wire.context, &f, MD_SEND_PROGRESS))
            md_feature_credit(flow, false, f.position, f.value);
    }
    return;
fail:
    clear_up(c, true);
    c->notice = "Clipboard source could not be read";
}

void client_clipboard_files_pump(ClientClipboardFiles *c, MdClipboard *clipboard, uint32_t grants, uint64_t now) {
    if (!c || c->disabled) return;
#ifdef __linux__
    if (getenv("FLATPAK_ID")) return;
#endif
    bool receive = md_clipboard_file_direction(clipboard, MD_CLIPBOARD_RECEIVE);
    bool send = md_clipboard_file_direction(clipboard, MD_CLIPBOARD_SEND);
    if (!receive || !(grants & MD_FEATURE_FILES_READ)) {
        if (c->watch) c->wire.retire(c->wire.context, c->watch, MD_WIRE_FILES_READ, false);
        c->watch = 0;
        c->watching = false;
        clear_down(c, false, false);
    } else if (!c->watch && !c->watch_stopped) {
        cJSON *args = cJSON_CreateObject();
        MdFeatureOperation *op = args && cJSON_AddStringToObject(args, "op", "clipboard_watch") ?
            c->wire.start(c->wire.context, MD_WIRE_FILES_READ, args) : NULL;
        cJSON_Delete(args);
        if (op) {
            c->watch = op->id;
            c->watch_deadline = md_feature_stall_deadline(MD_WIRE_FILES_READ, now);
        }
    } else if (c->watch && !c->watching && now >= c->watch_deadline) {
        old_host(c);
        return;
    }
    if (!send || !(grants & MD_FEATURE_FILES_WRITE)) {
        if (c->up.count) c->notice = "Clipboard files not sent: files-write not granted";
        clear_up(c, false);
    }
    if (send || (receive && (grants & MD_FEATURE_FILES_READ))) source_sample(c, clipboard, grants);

    Batch *up = &c->up;
    if (up->count && !up->id) {
        cJSON *args = cJSON_CreateObject();
        MdFeatureOperation *op = args && cJSON_AddStringToObject(args, "op", "clipboard_offer") &&
            cJSON_AddNumberToObject(args, "count", (double)up->count) &&
            cJSON_AddNumberToObject(args, "bytes", (double)up->bytes) ?
            c->wire.start(c->wire.context, MD_WIRE_FILES_WRITE, args) : NULL;
        cJSON_Delete(args);
        if (op) { up->op = op; up->id = op->id; up->deadline = md_feature_stall_deadline(op->feature, now); }
    }
    if (up->id && up->op->opened && !up->entry.id) {
        if (up->index < up->count) entry_start(c, up, true, now);
        else if (!up->commit_sent) {
            static const char commit[] = "{\"op\":\"commit\"}";
            MdFeatureFrame f = {.feature = MD_WIRE_FILES_WRITE, .kind = MD_FEATURE_COMMAND,
                .operation_id = up->id, .body = (const uint8_t *)commit, .body_len = sizeof(commit)-1};
            up->commit_sent = c->wire.send(c->wire.context, &f, MD_SEND_ORDERED);
            if (up->commit_sent) up->deadline = md_feature_stall_deadline(f.feature, now);
        }
    }
    Batch *down = &c->down;
    if (down->count && down->index < down->count && !down->entry.id) entry_start(c, down, false, now);
    if ((up->id && !up->entry.id && now >= up->deadline) ||
        (up->entry.id && now >= up->entry.deadline)) {
        clear_up(c, true);
        c->notice = "Clipboard upload timed out";
    }
    if ((down->entry.id && now >= down->entry.deadline) ||
        (down->count && !down->entry.id && now >= down->deadline)) {
        clear_down(c, true, false);
        c->notice = "Clipboard download timed out";
    }
    entry_progress(c, up, true, now);
    entry_progress(c, down, false, now);
}

static bool watch_state(ClientClipboardFiles *c, const MdFeatureFrame *f, const cJSON *json, uint64_t now) {
    if (f->kind == MD_FEATURE_STATE && equal(json, "status", "watching")) {
        c->watching = true;
        return true;
    }
    if (f->kind != MD_FEATURE_STATE || cJSON_HasObjectItem(json, "error")) {
        if (!c->watching && (equal(json, "error", "invalid_args") || equal(json, "error", "unsupported"))) {
            c->wire.retire(c->wire.context, c->watch, MD_WIRE_FILES_READ, false);
            c->watch = 0;
            old_host(c);
        } else {
            c->wire.retire(c->wire.context, c->watch, MD_WIRE_FILES_READ, false);
            c->watch = 0;
            clear_down(c, false, false);
            c->watch_stopped = true;
            c->notice = "Clipboard file watch ended";
        }
        return true;
    }
    clear_down(c, true, false);
    if (equal(json, "status", "cleared")) return true;
    if (cJSON_HasObjectItem(json, "refused")) {
        c->notice = equal(json, "refused", "too_large") ?
            "Clipboard offer exceeds 64 files or 64 MiB; use Send/Receive" :
            "Host refused clipboard file offer";
        if (!c->watching) {
            c->wire.retire(c->wire.context, c->watch, MD_WIRE_FILES_READ, false);
            c->watch = 0;
            c->watching = false;
            c->watch_stopped = true;
        }
        return true;
    }
    uint64_t count, bytes;
    if (offer_id(json, c->down.offer) && number(json, "count", MD_CLIPBOARD_MAX_FILES, &count) &&
        count && number(json, "bytes", CLIP_BYTES, &bytes) && (c->directory = spool_create())) {
        c->down.count = (size_t)count;
        c->down.bytes = bytes;
        c->down.deadline = md_feature_stall_deadline(MD_WIRE_FILES_READ, now);
        c->notice = "Receiving clipboard files…";
    } else c->notice = "Invalid or unavailable clipboard file offer";
    return true;
}

static bool entry_receive(ClientClipboardFiles *c, Batch *b, bool write, MdClipboard *clipboard,
                          const MdFeatureFrame *f, MdFeatureAdmission admission, const cJSON *json, uint64_t now) {
    Entry *e = &b->entry;
    if (admission != MD_FEATURE_DISPATCH) goto fail;
    MdFeatureOperation *op = e->op;
    MdFeatureFlow *flow = &op->flow[write ? MD_FEATURE_VIEWER : MD_FEATURE_HOST];
    if (f->kind == MD_FEATURE_STATE && !op->opened && equal(json, "status", "open")) {
        uint64_t length;
        if (!number(json, "size", b->bytes - b->transferred, &length) || (write && length != e->size))
            goto fail;
        e->size = length;
        if (!write) {
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(json, "name");
            if (!cJSON_IsString(name) || !spool_leaf(c, name->valuestring) ||
                md_file_stage_open(c->paths.paths[b->index], length, &e->stage) != MD_FILE_OK) goto fail;
        }
        op->opened = true;
    } else if (f->kind == MD_FEATURE_STATE && op->opened && equal(json, "status", "complete")) {
        if (flow->next != e->size || !receipt(e, json)) goto fail;
        if (!write && md_file_stage_commit(e->stage, NULL, NULL) != MD_FILE_OK) goto fail;
        b->transferred += e->size;
        entry_clear(c, b, f->feature, false);
        ++b->index;
        b->deadline = md_feature_stall_deadline(f->feature, now);
        if (!write && b->index == b->count) {
            uint64_t revision;
            if (b->transferred != b->bytes || !c->seen ||
                !md_clipboard_revision(clipboard, &revision) || revision != c->revision ||
                md_clipboard_write_files(clipboard, &c->paths) != MD_CLIPBOARD_FILES_OK) goto fail;
            if (!md_clipboard_file_direction(clipboard, MD_CLIPBOARD_SEND))
                md_clipboard_revision(clipboard, &c->revision);
            clear_down(c, false, true);
            c->notice = "Clipboard files ready to paste";
        }
        return true;
    } else if (f->kind == MD_FEATURE_DATA && !write && op->opened) {
        if (md_file_stage_append(e->stage, f->position, f->body, f->body_len) != MD_FILE_OK ||
            EVP_DigestUpdate(e->hash, f->body, f->body_len) != 1) goto fail;
    } else if (f->kind != MD_FEATURE_CREDIT || !write || !op->opened || flow->cap > e->size) goto fail;
    e->deadline = md_feature_stall_deadline(f->feature, now);
    return true;
fail:
    if (write) clear_up(c, true);
    else clear_down(c, true, false);
    c->notice = "Clipboard file transfer refused, cancelled or invalid";
    return true;
}

bool client_clipboard_files_receive(ClientClipboardFiles *c, MdClipboard *clipboard, const MdFeatureFrame *f,
    MdFeatureAdmission admission, const cJSON *json, uint64_t now) {
    if (!c || !f->operation_id) return false;
    if (f->operation_id == c->watch) return watch_state(c, f, json, now);
    if (f->operation_id == c->up.id) {
        Batch *up = &c->up;
        if (f->kind == MD_FEATURE_STATE && !up->op->opened &&
            equal(json, "status", "accepted") && offer_id(json, up->offer)) {
            up->op->opened = true;
            up->deadline = md_feature_stall_deadline(f->feature, now);
            return true;
        }
        bool old = !up->op->opened &&
            (equal(json, "error", "invalid_args") || equal(json, "error", "unsupported"));
        uint64_t published;
        c->notice = equal(json, "status", "complete") && up->commit_sent ? "Clipboard files sent" :
            equal(json, "refused", "too_large") ? "Clipboard offer too large; use Send/Receive" :
            (number(json, "published_count", MD_CLIPBOARD_MAX_FILES, &published) && published) ||
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "published")) ?
                "Some clipboard files were published, but the host clipboard was not set" :
                "Host refused or stopped the clipboard upload";
        clear_up(c, false);
        if (old) old_host(c);
        return true;
    }
    if (f->operation_id == c->up.entry.id) return entry_receive(c, &c->up, true, clipboard, f, admission, json, now);
    if (f->operation_id == c->down.entry.id) return entry_receive(c, &c->down, false, clipboard, f, admission, json, now);
    return false;
}
