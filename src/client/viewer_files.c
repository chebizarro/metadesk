#include "viewer_files.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHOOSER_UNAVAILABLE \
    "File chooser unavailable; type the local file path under Local file, or drop the file"
#define SAVE_UNAVAILABLE \
    "Save dialog unavailable; type an absolute local path under Save to"
#define TYPED_RELATIVE "Type an absolute local path; only a leading ~ is expanded"
#define UNREADABLE "Cannot read this file or it exceeds 64 MiB"

static const char *basename_of(const char *path) {
    const char *name = path;
    for (const char *ch = path; *ch; ++ch)
        if (*ch == '/' || *ch == '\\') name = ch + 1;
    return name;
}

static bool source_read(void *handle, void *data, size_t length) {
    return md_file_read(handle, data, length);
}
static void source_close(void *handle) { md_file_read_close(handle); }

bool md_viewer_file_source_open(const char *path, MdViewerFileSource *source, int64_t *size) {
    *source = (MdViewerFileSource){0};
    *size = -1;
    MdFileRead *file;
    uint64_t length;
    if (md_file_read_open(path, &file, &length) != MD_FILE_OK) return false;
    *source = (MdViewerFileSource){file, source_read, source_close};
    *size = (int64_t)length;
    return true;
}

void md_viewer_file_init(MdViewerFile *t, MdViewerFileWire wire) {
    memset(t, 0, sizeof(*t));
    t->wire = wire;
}

static void release(MdViewerFile *t, bool cancel) {
    /* Admission retires the slot itself when the host cancels. */
    if (t->op && t->id && t->op->id == t->id)
        t->wire.retire(t->wire.context, t->id, t->op->feature, cancel);
    t->op = NULL;
    t->id = 0;
}

static void reset(MdViewerFile *t, bool cancel) {
    release(t, cancel);
    if (t->source.close) t->source.close(t->source.handle);
    if (t->picker) t->wire.pick_destroy(t->wire.context, t->picker);
    md_file_stage_destroy(t->stage);
    EVP_MD_CTX_free(t->hash);
    free(t->destination);
    bool unavailable = t->chooser_unavailable;
    md_viewer_file_init(t, t->wire);
    t->chooser_unavailable = unavailable;
}

static void finish(MdViewerFile *t, MdViewerFileOutcome outcome, const char *status, bool cancel) {
    reset(t, cancel);
    t->outcome = outcome;
    t->status = status;
}

void md_viewer_file_clear(MdViewerFile *t, const char *status, bool cancel) {
    finish(t, status ? MD_VIEWER_FILE_CANCELLED : MD_VIEWER_FILE_NONE, status, cancel);
}

/* The no-replace explanation, with a free local name (probed) or the next
 * host name (the viewer cannot list host roots). */
static void exists_message(char *out, size_t size, const char *target, bool remote) {
    char name[256], suggestion[300];
    snprintf(name, sizeof(name), "%s", basename_of(target));
    bool suggested = md_file_suggest_name(target, !remote, suggestion, sizeof(suggestion));
    snprintf(out, size, remote ?
        "The host already has \"%s\". metadesk never overwrites files; send it under a new name%s%s%s." :
        "\"%s\" already exists. metadesk never overwrites files, even if you chose Replace; "
        "choose a new name%s%s%s.",
        name, suggested ? ", such as \"" : "", suggested ? suggestion : "", suggested ? "\"" : "");
}

static void finish_exists(MdViewerFile *t, const char *target, bool remote, bool cancel) {
    char message[sizeof(t->message)];
    exists_message(message, sizeof(message), target, remote);
    reset(t, cancel);
    memcpy(t->message, message, sizeof(message));
    t->outcome = MD_VIEWER_FILE_EXISTS;
    t->status = t->message;
}

bool md_viewer_file_busy(const MdViewerFile *t) { return t->op || t->picker; }
bool md_viewer_file_active(const MdViewerFile *t) { return md_viewer_file_busy(t) || t->source.read; }

/* Hold an opened local file until the user (or the CLI) names the target. */
static void prepare(MdViewerFile *t, MdViewerFileSource source, int64_t size, const char *name) {
    reset(t, false);
    if (!source.read || size < 0 || (uint64_t)size > MD_VIEWER_FILE_MAX) {
        if (source.close) source.close(source.handle);
        t->outcome = MD_VIEWER_FILE_LOCAL_IO;
        t->status = UNREADABLE;
        return;
    }
    t->source = source;
    snprintf(t->source_name, sizeof(t->source_name), "%s", basename_of(name));
    t->size = (uint64_t)size;
    t->status = "Choose the host write root and destination, then Send";
}

void md_viewer_file_drop(MdViewerFile *t, MdViewerFileSource source, int64_t size,
                         const char *name, uint32_t grants) {
    if (md_viewer_file_busy(t) || !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))) {
        if (source.close) source.close(source.handle);
        return;
    }
    prepare(t, source, size, name);
}

void md_viewer_file_choose(MdViewerFile *t, uint32_t grants) {
    if (md_viewer_file_busy(t) || !t->wire.pick_open ||
        !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))) return;
    reset(t, false);
    t->direction = MD_WIRE_FILES_WRITE;
    t->picker = t->wire.pick_open(t->wire.context);
    if (!t->picker) {
        t->chooser_unavailable = true;
        finish(t, MD_VIEWER_FILE_LOCAL_IO, CHOOSER_UNAVAILABLE, false);
    }
    else t->status = "Choose a file to send";
}

static bool target_fits(const MdViewerFile *t, const char *root, const char *path) {
    return *root && *path && strlen(root) < sizeof(t->root) && strlen(path) < sizeof(t->path);
}

static bool begin(MdViewerFile *t, MdWireFeature direction, const char *root, const char *path,
                  uint64_t now) {
    bool write = direction == MD_WIRE_FILES_WRITE;
    if (root != t->root) snprintf(t->root, sizeof(t->root), "%s", root);
    if (path != t->path) snprintf(t->path, sizeof(t->path), "%s", path);
    cJSON *args = cJSON_CreateObject();
    bool ok = args && cJSON_AddStringToObject(args, "root", root) &&
        cJSON_AddStringToObject(args, "path", path) &&
        (!write || cJSON_AddNumberToObject(args, "size", (double)t->size));
    t->hash = ok ? EVP_MD_CTX_new() : NULL;
    ok = t->hash && EVP_DigestInit_ex(t->hash, EVP_sha256(), NULL) == 1 &&
        (t->op = t->wire.start(t->wire.context, direction, args)) != NULL;
    cJSON_Delete(args);
    if (!ok) return false;
    t->id = t->op->id;
    t->direction = direction;
    t->status = write ? "Sending file…" : "Receiving file…";
    t->deadline = md_feature_stall_deadline(direction, now);
    return true;
}

void md_viewer_file_send(MdViewerFile *t, const char *root, const char *path,
                         uint32_t grants, uint64_t now) {
    if (md_viewer_file_busy(t) || !t->source.read || !target_fits(t, root, path) ||
        !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))) return;
    if (!begin(t, MD_WIRE_FILES_WRITE, root, path, now))
        finish(t, MD_VIEWER_FILE_REFUSED, "Could not start file transfer", false);
}

void md_viewer_file_receive(MdViewerFile *t, const char *root, const char *path, uint32_t grants) {
    if (md_viewer_file_busy(t) || !target_fits(t, root, path) ||
        !(grants & md_feature_grant(MD_WIRE_FILES_READ))) return;
    reset(t, false);
    memcpy(t->root, root, strlen(root) + 1);
    memcpy(t->path, path, strlen(path) + 1);
    t->direction = MD_WIRE_FILES_READ;
    const char *name = basename_of(path);
    t->picker = t->wire.pick(t->wire.context, *name ? name : "download");
    if (!t->picker) {
        t->chooser_unavailable = true;
        finish(t, MD_VIEWER_FILE_LOCAL_IO, SAVE_UNAVAILABLE, false);
    }
    else t->status = "Choose where to save the received file";
}

/* Refuse an existing destination before asking the host for any byte; the
 * no-replace publish still guards a name created during the transfer. */
static void begin_download(MdViewerFile *t, uint64_t now) {
    if (md_file_exists(t->destination)) finish_exists(t, t->destination, false, false);
    else if (!begin(t, MD_WIRE_FILES_READ, t->root, t->path, now))
        finish(t, MD_VIEWER_FILE_REFUSED, "Could not start file transfer", false);
}

void md_viewer_file_receive_to(MdViewerFile *t, const char *root, const char *path,
                               const char *destination, uint32_t grants, uint64_t now) {
    if (md_viewer_file_busy(t) || !target_fits(t, root, path) || !destination) return;
    if (!(grants & md_feature_grant(MD_WIRE_FILES_READ))) {
        finish(t, MD_VIEWER_FILE_REFUSED, "The host did not grant files-read to this viewer", false);
        return;
    }
    reset(t, false);
    memcpy(t->root, root, strlen(root) + 1);
    memcpy(t->path, path, strlen(path) + 1);
    if (!(t->destination = strdup(destination))) {
        finish(t, MD_VIEWER_FILE_LOCAL_IO, "Could not save file at that location", false);
        return;
    }
    begin_download(t, now);
}

void md_viewer_file_grants(MdViewerFile *t, uint32_t grants) {
    if ((t->direction && !(grants & md_feature_grant(t->direction))) ||
        (t->source.read && !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))))
        finish(t, MD_VIEWER_FILE_REFUSED, "File grant removed", false);
}

static bool receipt(MdViewerFile *t, const cJSON *json) {
    cJSON *sha = cJSON_GetObjectItemCaseSensitive(json, "sha256");
    if (!cJSON_IsString(sha) || strlen(sha->valuestring) != 64) return false;
    uint8_t digest[32];
    char hex[65];
    if (EVP_DigestFinal_ex(t->hash, digest, NULL) != 1) return false;
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(hex + i*2, 3, "%02x", digest[i]);
    return !strcmp(hex, sha->valuestring);
}

static void finish_save(MdViewerFile *t, MdFileResult result) {
    switch (result) {
    case MD_FILE_OK: finish(t, MD_VIEWER_FILE_DONE, "File saved", false); break;
    case MD_FILE_CANCELLED: finish(t, MD_VIEWER_FILE_CANCELLED, "File save cancelled", false); break;
    case MD_FILE_EXISTS: finish_exists(t, t->destination, false, false); break;
    default: finish(t, MD_VIEWER_FILE_LOCAL_IO, "Could not save file at that location", false); break;
    }
}

/* The host's error code is untrusted text: show it only if it is a plain code. */
static void finish_refused(MdViewerFile *t, const char *code) {
    reset(t, false);
    t->outcome = MD_VIEWER_FILE_REFUSED;
    size_t n = strlen(code);
    if (n && n <= 32 && strspn(code, "abcdefghijklmnopqrstuvwxyz_") == n)
        snprintf(t->message, sizeof(t->message), "Host refused or stopped the file transfer (%s)", code);
    else snprintf(t->message, sizeof(t->message), "Host refused or stopped the file transfer");
    t->status = t->message;
}

void md_viewer_file_frame(MdViewerFile *t, const MdFeatureFrame *frame, MdFeatureOperation *op,
                          const cJSON *json, uint64_t now) {
    if (!t->id || frame->operation_id != t->id) return;
    if (frame->kind == MD_FEATURE_CANCEL) {
        finish(t, MD_VIEWER_FILE_CANCELLED, "File transfer cancelled", false);
        return;
    }
    if (!op || op != t->op) return;
    bool write = op->feature == MD_WIRE_FILES_WRITE;
    if (frame->kind == MD_FEATURE_STATE) {
        cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "error");
        cJSON *status = cJSON_GetObjectItemCaseSensitive(json, "status");
        if (cJSON_IsString(error)) {
            if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "published")))
                finish(t, MD_VIEWER_FILE_UNCONFIRMED,
                       "Upload published; host could not confirm durability", false);
            else if (write && !strcmp(error->valuestring, "name_exists"))
                finish_exists(t, t->path, true, false);
            else if (!strcmp(error->valuestring, "root_not_writable"))
                finish(t, MD_VIEWER_FILE_REFUSED, "The host root is not writable", false);
            else if (!strcmp(error->valuestring, "stopped_by_owner"))
                finish(t, MD_VIEWER_FILE_CANCELLED, "File transfer stopped by the host owner", false);
            else finish_refused(t, error->valuestring);
            return;
        }
        if (!cJSON_IsString(status)) goto invalid;
        if (!op->opened && !strcmp(status->valuestring, "open")) {
            cJSON *size = cJSON_GetObjectItemCaseSensitive(json, "size");
            if (!cJSON_IsNumber(size) || !(size->valuedouble >= 0 && size->valuedouble <= MD_VIEWER_FILE_MAX) ||
                size->valuedouble != (uint64_t)size->valuedouble) goto invalid;
            if (write && t->size != (uint64_t)size->valuedouble) goto invalid;
            t->size = (uint64_t)size->valuedouble;
            if (!write && md_file_stage_open_private(t->size, &t->stage) != MD_FILE_OK) goto invalid;
            op->opened = true;
        } else if (op->opened && !strcmp(status->valuestring, "complete")) {
            uint64_t length = op->flow[write ? MD_FEATURE_VIEWER : MD_FEATURE_HOST].next;
            if (length != t->size || !receipt(t, json)) {
                finish(t, MD_VIEWER_FILE_INVALID, write ?
                    "Upload failed verification: the host's length or SHA-256 receipt does not match the bytes sent" :
                    "Download failed verification (length or SHA-256 mismatch); nothing was saved", true);
                return;
            }
            if (write) {
                finish(t, MD_VIEWER_FILE_DONE, "File sent and verified", false);
                return;
            }
            release(t, false);
            finish_save(t, md_file_stage_commit_to(t->stage, t->destination,
                t->wire.cancelled, t->wire.context));
            return;
        } else goto invalid;
    } else if (frame->kind == MD_FEATURE_DATA && !write && op->opened) {
        if (md_file_stage_append(t->stage, frame->position, frame->body, frame->body_len) != MD_FILE_OK ||
            EVP_DigestUpdate(t->hash, frame->body, frame->body_len) != 1) goto invalid;
        t->progress = op->flow[MD_FEATURE_HOST].next;
    } else if (frame->kind == MD_FEATURE_CREDIT && write && op->opened) {
        if (op->flow[MD_FEATURE_VIEWER].cap > t->size) goto invalid;
        t->progress = frame->position;
    } else goto invalid;
    t->deadline = md_feature_stall_deadline(op->feature, now);
    return;
invalid:
    finish(t, MD_VIEWER_FILE_INVALID, "File transfer failed validation or local I/O", true);
}

static void pump_picker(MdViewerFile *t, bool linked, uint64_t now) {
    bool upload = t->direction == MD_WIRE_FILES_WRITE;
    MdFileResult result;
    char *path = NULL;
    if (!linked) {
        finish(t, MD_VIEWER_FILE_CANCELLED, upload ? "File selection cancelled" : "File receive cancelled",
               false);
        return;
    }
    if (!t->wire.pick_poll(t->wire.context, t->picker, &result, &path)) return;
    t->wire.pick_destroy(t->wire.context, t->picker);
    t->picker = NULL;
    if (result != MD_FILE_OK || !path) {
        free(path);
        if (result == MD_FILE_UNAVAILABLE) {
            t->chooser_unavailable = true;
            finish(t, MD_VIEWER_FILE_LOCAL_IO, upload ? CHOOSER_UNAVAILABLE : SAVE_UNAVAILABLE, false);
        }
        else finish(t, MD_VIEWER_FILE_CANCELLED, upload ? "No file chosen" : "File receive cancelled", false);
        return;
    }
    if (upload) {
        char name[256];
        snprintf(name, sizeof(name), "%s", basename_of(path));
        MdViewerFileSource source;
        int64_t size = -1;
        if (!t->wire.open_source(t->wire.context, path, &source, &size)) source = (MdViewerFileSource){0};
        free(path);
        prepare(t, source, size, name);
        return;
    }
    t->destination = path;
    begin_download(t, now);
}

void md_viewer_file_pump(MdViewerFile *t, bool linked, uint64_t now) {
    if (t->picker) {
        pump_picker(t, linked, now);
        return;
    }
    MdFeatureOperation *op = t->op;
    if (!op) return;
    if (now >= t->deadline) {
        finish(t, MD_VIEWER_FILE_CANCELLED, "File transfer timed out", true);
        return;
    }
    if (!op->opened) return;
    MdFeatureFrame f = {.feature = op->feature, .operation_id = op->id};
    if (op->feature == MD_WIRE_FILES_WRITE) {
        MdFeatureFlow *flow = &op->flow[MD_FEATURE_VIEWER];
        if (flow->next == flow->cap) return;
        size_t n = (size_t)(flow->cap - flow->next);
        if (n > sizeof(t->buffer)) goto fail;
        if (!t->buffered) {
            if (!t->source.read(t->source.handle, t->buffer, n) ||
                EVP_DigestUpdate(t->hash, t->buffer, n) != 1) goto fail;
            t->buffered = n;
        }
        f.kind = MD_FEATURE_DATA;
        f.position = flow->next;
        f.body = t->buffer;
        f.body_len = t->buffered;
        if (t->wire.send(t->wire.context, &f, MD_SEND_PROGRESS)) {
            flow->next += f.body_len;
            t->buffered = 0;
        }
    } else {
        MdFeatureFlow *flow = &op->flow[MD_FEATURE_HOST];
        if (flow->next != flow->cap) return;
        uint64_t remaining = t->size - flow->next;
        uint32_t n = remaining < MD_FEATURE_DATA_MAX ? (uint32_t)remaining : MD_FEATURE_DATA_MAX;
        if (!n && flow->next == flow->consumed) return;
        f.kind = MD_FEATURE_CREDIT;
        f.position = flow->next;
        f.value = n;
        if (t->wire.send(t->wire.context, &f, MD_SEND_PROGRESS))
            md_feature_credit(flow, false, f.position, n);
    }
    return;
fail:
    finish(t, MD_VIEWER_FILE_LOCAL_IO, "Could not read the local upload", true);
}

/* ── Typed local paths ───────────────────────────────────────── */

static bool is_separator(char ch) {
#ifdef _WIN32
    return ch == '/' || ch == '\\';
#else
    return ch == '/';
#endif
}

static bool is_absolute(const char *path) {
#ifdef _WIN32
    return (((path[0] | 0x20) >= 'a' && (path[0] | 0x20) <= 'z') && path[1] == ':' &&
            is_separator(path[2])) || (path[0] == '\\' && path[1] == '\\');
#else
    return path[0] == '/';
#endif
}

bool md_viewer_file_expand_path(const char *typed, const char *home, char *out, size_t size) {
    if (!typed || !*typed || !size) return false;
    int written;
    if (typed[0] == '~' && (!typed[1] || is_separator(typed[1]))) {
        if (!home || !*home) return false;
        written = snprintf(out, size, "%s%s", home, typed + 1);
    } else {
        written = snprintf(out, size, "%s", typed); /* "~user" stays literal: refused below */
    }
    if (written <= 0 || (size_t)written >= size) return false;
#ifdef _WIN32
    /* Either separator may be typed (~/name, C:/dir); the staged saver takes
     * only native paths, so the expansion is native for both directions. */
    for (char *ch = out; *ch; ++ch)
        if (*ch == '/') *ch = '\\';
#endif
    return is_absolute(out);
}

const char *md_viewer_file_home(void) {
#ifdef _WIN32
    return getenv("USERPROFILE");
#else
    return getenv("HOME");
#endif
}

void md_viewer_file_send_local(MdViewerFile *t, const char *typed, const char *home,
                               const char *root, const char *path, uint32_t grants, uint64_t now) {
    if (md_viewer_file_busy(t) || !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))) return;
    char local[4096];
    if (!md_viewer_file_expand_path(typed, home, local, sizeof(local))) {
        finish(t, MD_VIEWER_FILE_LOCAL_IO, TYPED_RELATIVE, false);
        return;
    }
    MdViewerFileSource source;
    int64_t size = -1;
    if (!t->wire.open_source(t->wire.context, local, &source, &size)) source = (MdViewerFileSource){0};
    prepare(t, source, size, local);
    if (!t->source.read) return;
    /* An empty destination keeps the local name, as for a drop or a pick. */
    char name[sizeof(t->source_name)];
    memcpy(name, t->source_name, sizeof(name));
    md_viewer_file_send(t, root, path && *path ? path : name, grants, now);
}

void md_viewer_file_receive_local(MdViewerFile *t, const char *root, const char *path,
                                  const char *typed, const char *home, uint32_t grants, uint64_t now) {
    if (md_viewer_file_busy(t) || !(grants & md_feature_grant(MD_WIRE_FILES_READ))) return;
    char local[4096];
    if (!md_viewer_file_expand_path(typed, home, local, sizeof(local))) {
        finish(t, MD_VIEWER_FILE_LOCAL_IO, TYPED_RELATIVE, false);
        return;
    }
    md_viewer_file_receive_to(t, root, path, local, grants, now);
}

const char *md_viewer_file_typed_hint(bool chooser_unavailable, bool flatpak) {
    if (flatpak)
        return chooser_unavailable ?
            "No file chooser is available. Type an absolute local path (a leading ~ is expanded). "
            "In the Flatpak, typed paths reach only the sandbox's own files, such as "
            "~/.var/app/org.metadesk.Client." :
            "Or type an absolute local path (a leading ~ is expanded). In the Flatpak, typed paths "
            "reach only the sandbox's own files, such as ~/.var/app/org.metadesk.Client.";
    return chooser_unavailable ?
        "No file chooser is available. Type an absolute local path (a leading ~ is expanded)." :
        "Or type an absolute local path (a leading ~ is expanded).";
}

/* ── Command line ────────────────────────────────────────────── */

static bool cli_fail(MdViewerFileCli *cli, char *error, size_t size, const char *message) {
    md_viewer_file_cli_free(cli);
    snprintf(error, size, "%s", message);
    return false;
}

/* ROOT/PATH (path required) or ROOT[/NAME] (fallback leaf). */
static bool cli_target(MdViewerFileCli *cli, const char *value, const char *fallback) {
    const char *slash = strchr(value, '/');
    size_t root = slash ? (size_t)(slash - value) : strlen(value);
    const char *path = slash && slash[1] ? slash + 1 : fallback;
    if (!root || root >= sizeof(cli->root) || !path || !*path || strlen(path) >= sizeof(cli->path))
        return false;
    memcpy(cli->root, value, root);
    cli->root[root] = 0;
    memcpy(cli->path, path, strlen(path) + 1);
    return true;
}

bool md_viewer_file_cli_parse(MdViewerFileCli *cli, const char *send, const char *to,
                              const char *receive, const char *save_as,
                              char *error, size_t error_size) {
    memset(cli, 0, sizeof(*cli));
    if (!send && !to && !receive && !save_as) return true;
    if ((send || to) && (receive || save_as))
        return cli_fail(cli, error, error_size,
                        "use either --send-file/--to or --receive-file/--save-as, not both");
    if (send || to) {
        if (!send || !to || !*send)
            return cli_fail(cli, error, error_size, "--send-file LOCAL and --to ROOT_ID[/NAME] go together");
        if (!cli_target(cli, to, basename_of(send)))
            return cli_fail(cli, error, error_size,
                            "--to needs a write root ID (1-32 characters) and an optional /NAME up to 1024");
        cli->direction = MD_WIRE_FILES_WRITE;
        cli->local = strdup(send);
    } else {
        if (!receive || !save_as || !*save_as)
            return cli_fail(cli, error, error_size, "--receive-file ROOT_ID/PATH and --save-as LOCAL go together");
        if (!strchr(receive, '/') || !cli_target(cli, receive, NULL))
            return cli_fail(cli, error, error_size,
                            "--receive-file needs ROOT_ID/PATH: a read root ID (1-32 characters) and a path");
        cli->direction = MD_WIRE_FILES_READ;
        cli->local = md_file_absolute(save_as);
    }
    if (!cli->local) return cli_fail(cli, error, error_size, "cannot resolve the local file path");
    return true;
}

void md_viewer_file_cli_free(MdViewerFileCli *cli) {
    free(cli->local);
    memset(cli, 0, sizeof(*cli));
}

MdViewerFileOutcome md_viewer_file_cli_check(const MdViewerFileCli *cli, char *message, size_t size) {
    message[0] = 0;
    if (cli->direction == MD_WIRE_FILES_WRITE) {
        MdFileRead *file;
        uint64_t length = 0;
        MdFileResult opened = md_file_read_open(cli->local, &file, &length);
        if (opened == MD_FILE_OK) md_file_read_close(file);
        if (opened != MD_FILE_OK || length > MD_VIEWER_FILE_MAX) {
            snprintf(message, size, "cannot read %s as a regular file of at most 64 MiB", cli->local);
            return MD_VIEWER_FILE_LOCAL_IO;
        }
    } else if (cli->direction == MD_WIRE_FILES_READ && md_file_exists(cli->local)) {
        exists_message(message, size, cli->local, false);
        return MD_VIEWER_FILE_EXISTS;
    }
    return MD_VIEWER_FILE_NONE;
}

void md_viewer_file_cli_start(MdViewerFile *t, const MdViewerFileCli *cli, uint32_t grants, uint64_t now) {
    if (md_viewer_file_busy(t)) return;
    if (cli->direction == MD_WIRE_FILES_READ) {
        md_viewer_file_receive_to(t, cli->root, cli->path, cli->local, grants, now);
        return;
    }
    if (cli->direction != MD_WIRE_FILES_WRITE) return;
    if (!(grants & md_feature_grant(MD_WIRE_FILES_WRITE))) {
        finish(t, MD_VIEWER_FILE_REFUSED, "The host did not grant files-write to this viewer", false);
        return;
    }
    MdViewerFileSource source;
    int64_t size = -1;
    if (!t->wire.open_source(t->wire.context, cli->local, &source, &size)) source = (MdViewerFileSource){0};
    prepare(t, source, size, cli->local);
    if (t->source.read) md_viewer_file_send(t, cli->root, cli->path, grants, now);
}

int md_viewer_file_exit_code(MdViewerFileOutcome outcome) {
    switch (outcome) {
    case MD_VIEWER_FILE_DONE: return 0;
    case MD_VIEWER_FILE_EXISTS: return 3;
    case MD_VIEWER_FILE_REFUSED: return 4;
    case MD_VIEWER_FILE_INVALID: return 5;
    case MD_VIEWER_FILE_LOCAL_IO: return 6;
    case MD_VIEWER_FILE_UNCONFIRMED: return 8;
    default: return 7; /* cancelled, timed out, disconnected or never finished */
    }
}
