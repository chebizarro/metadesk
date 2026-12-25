#include "viewer_files.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *basename_of(const char *path) {
    const char *name = path;
    for (const char *ch = path; *ch; ++ch)
        if (*ch == '/' || *ch == '\\') name = ch + 1;
    return name;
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

void md_viewer_file_clear(MdViewerFile *t, const char *status, bool cancel) {
    release(t, cancel);
    if (t->source.close) t->source.close(t->source.handle);
    if (t->picker) t->wire.pick_destroy(t->wire.context, t->picker);
    md_file_stage_destroy(t->stage);
    EVP_MD_CTX_free(t->hash);
    free(t->destination);
    md_viewer_file_init(t, t->wire);
    t->status = status;
}

bool md_viewer_file_busy(const MdViewerFile *t) { return t->op || t->picker; }
bool md_viewer_file_active(const MdViewerFile *t) { return md_viewer_file_busy(t) || t->source.read; }

void md_viewer_file_drop(MdViewerFile *t, MdViewerFileSource source, int64_t size,
                         const char *name, uint32_t grants) {
    if (md_viewer_file_busy(t) || !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))) {
        if (source.close) source.close(source.handle);
        return;
    }
    md_viewer_file_clear(t, NULL, false);
    if (!source.read || size < 0 || (uint64_t)size > MD_VIEWER_FILE_MAX) {
        if (source.close) source.close(source.handle);
        t->status = "Cannot read this file or it exceeds 64 MiB";
        return;
    }
    t->source = source;
    snprintf(t->source_name, sizeof(t->source_name), "%s", basename_of(name));
    t->size = (uint64_t)size;
    t->status = "Choose the host write root and destination, then Send";
}

static bool begin(MdViewerFile *t, MdWireFeature direction, const char *root, const char *path,
                  uint64_t now) {
    bool write = direction == MD_WIRE_FILES_WRITE;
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
    if (md_viewer_file_busy(t) || !t->source.read || !*root || !*path ||
        !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))) return;
    if (!begin(t, MD_WIRE_FILES_WRITE, root, path, now))
        md_viewer_file_clear(t, "Could not start file transfer", false);
}

void md_viewer_file_receive(MdViewerFile *t, const char *root, const char *path, uint32_t grants) {
    if (md_viewer_file_busy(t) || !*root || !*path || strlen(root) >= sizeof(t->root) ||
        strlen(path) >= sizeof(t->path) || !(grants & md_feature_grant(MD_WIRE_FILES_READ))) return;
    md_viewer_file_clear(t, NULL, false);
    memcpy(t->root, root, strlen(root) + 1);
    memcpy(t->path, path, strlen(path) + 1);
    t->direction = MD_WIRE_FILES_READ;
    const char *name = basename_of(path);
    t->picker = t->wire.pick(t->wire.context, *name ? name : "download");
    if (!t->picker) md_viewer_file_clear(t, "Save dialog unavailable", false);
    else t->status = "Choose where to save the received file";
}

void md_viewer_file_grants(MdViewerFile *t, uint32_t grants) {
    if ((t->direction && !(grants & md_feature_grant(t->direction))) ||
        (t->source.read && !(grants & md_feature_grant(MD_WIRE_FILES_WRITE))))
        md_viewer_file_clear(t, "File grant removed", false);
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

static const char *save_status(MdFileResult result) {
    switch (result) {
    case MD_FILE_OK: return "File saved";
    case MD_FILE_CANCELLED: return "File save cancelled";
    case MD_FILE_EXISTS: return "File already exists; choose a new name";
    default: return "Could not save file at that location";
    }
}

void md_viewer_file_frame(MdViewerFile *t, const MdFeatureFrame *frame, MdFeatureOperation *op,
                          const cJSON *json, uint64_t now) {
    if (!t->id || frame->operation_id != t->id) return;
    if (frame->kind == MD_FEATURE_CANCEL) {
        md_viewer_file_clear(t, "File transfer cancelled", false);
        return;
    }
    if (!op || op != t->op) return;
    bool write = op->feature == MD_WIRE_FILES_WRITE;
    if (frame->kind == MD_FEATURE_STATE) {
        cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "error");
        cJSON *status = cJSON_GetObjectItemCaseSensitive(json, "status");
        if (cJSON_IsString(error)) {
            cJSON *published = cJSON_GetObjectItemCaseSensitive(json, "published");
            md_viewer_file_clear(t, cJSON_IsTrue(published) ?
                "Upload published; host could not confirm durability" :
                "Host refused or stopped the file transfer", false);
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
            if (length != t->size || !receipt(t, json)) goto invalid;
            if (write) {
                md_viewer_file_clear(t, "File sent and verified", false);
                return;
            }
            release(t, false);
            md_viewer_file_clear(t, save_status(md_file_stage_commit_to(t->stage, t->destination,
                t->wire.cancelled, t->wire.context)), false);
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
    md_viewer_file_clear(t, "File transfer failed validation or local I/O", true);
}

static void pump_picker(MdViewerFile *t, bool linked, uint64_t now) {
    MdFileResult result;
    char *path = NULL;
    if (!linked) {
        md_viewer_file_clear(t, "File receive cancelled", false);
        return;
    }
    if (!t->wire.pick_poll(t->wire.context, t->picker, &result, &path)) return;
    t->wire.pick_destroy(t->wire.context, t->picker);
    t->picker = NULL;
    if (result != MD_FILE_OK || !path) {
        free(path);
        md_viewer_file_clear(t, result == MD_FILE_UNAVAILABLE ? "Save dialog unavailable" :
                             "File receive cancelled", false);
        return;
    }
    t->destination = path;
    if (!begin(t, MD_WIRE_FILES_READ, t->root, t->path, now))
        md_viewer_file_clear(t, "Could not start file transfer", false);
}

void md_viewer_file_pump(MdViewerFile *t, bool linked, uint64_t now) {
    if (t->picker) {
        pump_picker(t, linked, now);
        return;
    }
    MdFeatureOperation *op = t->op;
    if (!op) return;
    if (now >= t->deadline) {
        md_viewer_file_clear(t, "File transfer timed out", true);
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
    md_viewer_file_clear(t, "Could not read the local upload", true);
}
