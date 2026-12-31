/* Host stream adapter, client_mu held. File jobs themselves run on HostFiles. */
static MdFeatureOperation *host_clipboard_op(HostCtx *ctx, uint64_t id) {
    if (id)
        for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
            if (ctx->feature_ops.active[i].id == id) return &ctx->feature_ops.active[i];
    return NULL;
}

static bool host_clipboard_lease_read(void *data) {
    HostFileBinding *b = data;
    return host_file_read_valid(b) && (atomic_load(&b->caps) & MD_CAP_CLIPBOARD);
}
static bool host_clipboard_lease_write(void *data) {
    HostFileBinding *b = data;
    return host_file_write_valid(b) && (atomic_load(&b->caps) & MD_CAP_CLIPBOARD);
}
static HostFileLease host_clipboard_lease(HostCtx *ctx, bool write) {
    return (HostFileLease){host_file_binding(ctx),
        write ? host_clipboard_lease_write : host_clipboard_lease_read,
        host_file_binding_retain, host_file_binding_release};
}
static bool host_clipboard_gate(HostCtx *ctx, uint8_t direction) {
    return host_policy_permit(ctx, MD_CAP_CLIPBOARD) && md_clipboard_file_direction(ctx->clipboard, direction);
}

static bool host_clipboard_json_string(const cJSON *json, const char *key, const char *value) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    return cJSON_IsString(item) && !strcmp(item->valuestring, value);
}
static bool host_clipboard_number(const cJSON *json, const char *key, uint64_t max, uint64_t *out) {
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(json, key);
    if (!cJSON_IsNumber(n) || !(n->valuedouble >= 0 && n->valuedouble <= (double)max) ||
        n->valuedouble != (uint64_t)n->valuedouble) return false;
    *out = (uint64_t)n->valuedouble;
    return true;
}
static bool host_clipboard_start_json(MdWireFeature feature, const cJSON *json) {
    return host_file_feature_kind(feature) && (cJSON_HasObjectItem(json, "clipboard_offer") ||
        host_clipboard_json_string(json, "op", "clipboard_watch") ||
        host_clipboard_json_string(json, "op", "clipboard_offer"));
}

static bool host_clipboard_state(HostCtx *ctx, MdFeatureOperation *op, const char *body,
                                 MdFeatureSendClass cls) {
    MdFeatureFrame f = {.kind = MD_FEATURE_STATE, .feature = op->feature, .operation_id = op->id,
        .body = (const uint8_t *)body, .body_len = strlen(body)};
    if (cls == MD_SEND_TERMINAL) { host_finish_feature(ctx, &f, op); return true; }
    return host_enqueue_feature(ctx, &f, ctx->control_epoch, cls);
}
static void host_clipboard_activity(HostCtx *ctx, MdFeatureOperation *op, bool start) {
    uint64_t generation = atomic_load(&ctx->services->generation);
    uint32_t feature = md_feature_grant(op->feature);
    if (start && !op->local_activity) {
        op->local_activity = ++ctx->next_feature_activity | (UINT64_C(1) << 63);
        HostFeatureOwner owner = host_feature_owner_viewer(ctx->pending_client_pk);
        owner.kind = "clipboard";
        host_services_op_started(ctx->services, feature, op->local_activity, generation,
            &owner, HOST_FEATURE_STREAM, op->feature == MD_WIRE_FILES_READ ? HOST_FEATURE_OUT : HOST_FEATURE_IN);
    } else if (!start && op->local_activity) {
        host_services_op_finished(ctx->services, feature, op->local_activity, generation);
        op->local_activity = 0;
    }
}

static void host_clipboard_abort_batch(HostCtx *ctx, bool write) {
    HostOperationOwner owner = host_file_owner(ctx);
    HostFileDirection direction = write ? HOST_FILE_WRITE : HOST_FILE_READ;
    host_clipboard_cancel(host_services_files(ctx->services), &owner, direction);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        MdFeatureOperation *op = &ctx->feature_ops.active[i];
        if (!op->id || !ctx->file_ops[i].clipboard ||
            op->feature != (write ? MD_WIRE_FILES_WRITE : MD_WIRE_FILES_READ)) continue;
        md_feature_queue_cancel_for_replacement(&ctx->writer.feature, op->id);
        host_file_terminal(ctx, op, MD_MCP_CANCELLED, NULL);
    }
    if (!write) {
        ctx->clipboard_files.offer[0] = 0;
        ctx->clipboard_files.pinning = false;
        ctx->clipboard_files.used_indices = 0;
        ctx->clipboard_files.read_done = 0;
        MdFeatureOperation *watch = host_clipboard_op(ctx, ctx->clipboard_files.watch);
        if (watch) host_clipboard_activity(ctx, watch, false);
    }
}
static void host_clipboard_detach(HostCtx *ctx, uint64_t id) {
    if (id && id == ctx->clipboard_files.watch) {
        ctx->clipboard_files.watch = 0;
        host_clipboard_abort_batch(ctx, false);
        md_clipboard_files_clear(&ctx->clipboard_files.pending);
    } else if (id && id == ctx->clipboard_files.upload) {
        ctx->clipboard_files.upload = 0;
        ctx->clipboard_files.committing = false;
        ctx->clipboard_files.upload_start = false;
        host_clipboard_abort_batch(ctx, true);
    }
}
static void host_clipboard_cancel_entry(HostCtx *ctx, const MdFeatureFrame *f) {
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        if (ctx->file_ops[i].id != f->operation_id || !ctx->file_ops[i].clipboard) continue;
        free(ctx->file_ops[i].write_pending);
        memset(&ctx->file_ops[i], 0, sizeof(ctx->file_ops[i]));
        if (f->feature == MD_WIRE_FILES_WRITE) {
            MdFeatureOperation *upload = host_clipboard_op(ctx, ctx->clipboard_files.upload);
            if (upload) host_file_terminal(ctx, upload, MD_MCP_CANCELLED, NULL);
        } else host_clipboard_abort_batch(ctx, false);
        break;
    }
}

static void host_clipboard_entry_error(HostCtx *ctx, MdFeatureOperation *op, MdMcpCode code) {
    bool write = op->feature == MD_WIRE_FILES_WRITE;
    host_file_terminal(ctx, op, code, NULL);
    MdFeatureOperation *upload = host_clipboard_op(ctx, ctx->clipboard_files.upload);
    if (write && upload) host_file_terminal(ctx, upload, code, NULL);
    else if (!write) host_clipboard_abort_batch(ctx, false);
}

static void host_clipboard_sample(HostCtx *ctx);

static bool host_clipboard_receive(HostCtx *ctx, const MdFeatureFrame *f, MdFeatureOperation *op,
                                   const cJSON *json, MdFeatureAdmission admission) {
    size_t slot = (size_t)(op - ctx->feature_ops.active);
    bool write = f->feature == MD_WIRE_FILES_WRITE;
    HostFiles *files = host_services_files(ctx->services);
    HostOperationOwner owner = host_file_owner(ctx);
    if (f->kind == MD_FEATURE_START && host_clipboard_start_json(f->feature, json)) {
        if (!host_clipboard_gate(ctx, write ? MD_CLIPBOARD_RECEIVE : MD_CLIPBOARD_SEND)) {
            host_clipboard_state(ctx, op, "{\"refused\":\"not_granted\"}", MD_SEND_TERMINAL);
            return true;
        }
        if (!write && host_clipboard_json_string(json, "op", "clipboard_watch")) {
            if (ctx->clipboard_files.watch || cJSON_GetArraySize(json) != 1) goto invalid;
            ctx->clipboard_files.watch = op->id;
            ctx->clipboard_files.resample = true;
            op->opened = true;
            ctx->clipboard_files.watch_pending = true;
            return true;
        }
        if (write && host_clipboard_json_string(json, "op", "clipboard_offer")) {
            uint64_t count, bytes;
            if (cJSON_GetArraySize(json) != 3) goto invalid;
            if (!host_clipboard_number(json, "count", MD_CLIPBOARD_MAX_FILES, &count) || !count ||
                !host_clipboard_number(json, "bytes", HOST_FILE_STREAM_MAX, &bytes)) {
                host_clipboard_state(ctx, op, "{\"refused\":\"too_large\"}", MD_SEND_TERMINAL);
                return true;
            }
            host_clipboard_sample(ctx); /* Baseline before admitting the incoming batch. */
            MdFeatureOperation *previous = host_clipboard_op(ctx, ctx->clipboard_files.upload);
            if (previous) host_file_terminal(ctx, previous, MD_MCP_CANCELLED, NULL);
            ctx->clipboard_files.upload = op->id;
            ctx->clipboard_files.upload_count = (size_t)count;
            ctx->clipboard_files.upload_bytes = bytes;
            ctx->clipboard_files.upload_start = true;
            return true;
        }
        uint64_t index;
        if (!host_clipboard_number(json, "index", MD_CLIPBOARD_MAX_FILES - 1, &index)) goto invalid;
        if (write) {
            uint64_t size;
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(json, "name");
            MdFeatureOperation *parent = host_clipboard_op(ctx, ctx->clipboard_files.upload);
            if (!parent || !parent->opened || ctx->clipboard_files.committing ||
                !host_clipboard_json_string(json, "clipboard_offer", ctx->clipboard_files.upload_offer) ||
                cJSON_GetArraySize(json) != 4 || !cJSON_IsString(name) ||
                !host_clipboard_number(json, "size", HOST_FILE_STREAM_MAX, &size)) goto invalid;
            for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
                if (ctx->file_ops[i].clipboard && ctx->feature_ops.active[i].feature == MD_WIRE_FILES_WRITE)
                    goto invalid;
            MdMcpCode code = host_clipboard_open_write(files, &owner, index, name->valuestring, size);
            if (code) { host_clipboard_entry_error(ctx, op, code); return true; }
        } else {
            uint64_t bit = UINT64_C(1) << index;
            if (!ctx->clipboard_files.offer[0] || (ctx->clipboard_files.used_indices & bit) ||
                cJSON_GetArraySize(json) != 2 ||
                !host_clipboard_json_string(json, "clipboard_offer", ctx->clipboard_files.offer)) goto invalid;
            /* Enforce one outstanding entry. */
            for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
                if (ctx->file_ops[i].clipboard && ctx->feature_ops.active[i].feature == MD_WIRE_FILES_READ)
                    goto invalid;
            ctx->clipboard_files.used_indices |= bit;
        }
        ctx->file_ops[slot].id = op->id;
        ctx->file_ops[slot].clipboard = true;
        ctx->file_ops[slot].index = (size_t)index;
        return true;
    }
    if (op->id == ctx->clipboard_files.upload) {
        if (f->kind != MD_FEATURE_COMMAND || !op->opened || ctx->clipboard_files.committing ||
            cJSON_GetArraySize(json) != 1 || !host_clipboard_json_string(json, "op", "commit")) goto invalid;
        for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
            if (ctx->file_ops[i].clipboard && ctx->feature_ops.active[i].feature == MD_WIRE_FILES_WRITE)
                goto invalid;
        uint64_t revision;
        MdMcpCode code = ctx->clipboard_files.seen && md_clipboard_revision(ctx->clipboard, &revision) &&
            revision == ctx->clipboard_files.revision ? host_clipboard_commit(files, &owner) : MD_MCP_CANCELLED;
        if (code) host_file_terminal(ctx, op, code, NULL);
        else ctx->clipboard_files.committing = true;
        return true;
    }
    if (op->id == ctx->clipboard_files.watch || ctx->file_ops[slot].clipboard) {
        if (admission == MD_FEATURE_FLOW_ERROR || f->kind == MD_FEATURE_COMMAND) goto invalid;
        if (ctx->file_ops[slot].clipboard && write && f->kind == MD_FEATURE_DATA && !op->service_error) {
            if (ctx->file_credit_window) {
                if (!host_file_stage_data(ctx, slot, f)) host_clipboard_entry_error(ctx, op, MD_MCP_IO_ERROR);
            } else {
                HostFileResult r = host_clipboard_write(files, &owner, ctx->file_ops[slot].index,
                    f->position, f->body, f->body_len);
                if (r.code) host_clipboard_entry_error(ctx, op, r.code);
                host_file_result_clear(&r);
            }
        }
        return true;
    }
    return false;
invalid:
    if (ctx->file_ops[slot].clipboard) host_clipboard_entry_error(ctx, op, MD_MCP_INVALID_ARGS);
    else host_file_terminal(ctx, op, MD_MCP_INVALID_ARGS, NULL);
    return true;
}

static void host_clipboard_sample(HostCtx *ctx) {
    uint64_t revision;
    if (!host_policy_permit(ctx, MD_CAP_CLIPBOARD) ||
        !md_clipboard_revision(ctx->clipboard, &revision) ||
        (ctx->clipboard_files.seen && ctx->clipboard_files.revision == revision &&
         !ctx->clipboard_files.resample)) return;
    MdClipboardFiles files;
    MdClipboardFilesResult result = md_clipboard_read_files(ctx->clipboard, &files);
    uint64_t after;
    if (!md_clipboard_revision(ctx->clipboard, &after) || revision != after) {
        md_clipboard_files_clear(&files);
        return;
    }
    bool changed = ctx->clipboard_files.seen && ctx->clipboard_files.revision != revision;
    ctx->clipboard_files.resample = false;
    ctx->clipboard_files.seen = true;
    ctx->clipboard_files.revision = revision;
    if (result == MD_CLIPBOARD_FILES_OK && md_clipboard_files_echo(ctx->clipboard, &files)) {
        md_clipboard_files_clear(&files);
        result = MD_CLIPBOARD_FILES_EMPTY;
    }
    MdFeatureOperation *upload = host_clipboard_op(ctx, ctx->clipboard_files.upload);
    if (changed && upload) host_file_terminal(ctx, upload, MD_MCP_CANCELLED, NULL);
    bool had_offer = ctx->clipboard_files.pinning || ctx->clipboard_files.offer[0] ||
        ctx->clipboard_files.pending.count;
    if (had_offer) {
        host_clipboard_abort_batch(ctx, false);
        MdFeatureOperation *watch = host_clipboard_op(ctx, ctx->clipboard_files.watch);
        if (watch && !ctx->clipboard_files.watch_pending)
            host_clipboard_state(ctx, watch, "{\"status\":\"cleared\"}", MD_SEND_PROGRESS);
    }
    md_clipboard_files_clear(&ctx->clipboard_files.pending);
    ctx->clipboard_files.notice = NULL;
    if (result == MD_CLIPBOARD_FILES_OK && ctx->clipboard_files.watch) ctx->clipboard_files.pending = files;
    else {
        if (result == MD_CLIPBOARD_FILES_TOO_MANY)
            ctx->clipboard_files.notice = "{\"refused\":\"too_large\"}";
        else if (result == MD_CLIPBOARD_FILES_OK)
            ctx->clipboard_files.notice = "{\"refused\":\"not_granted\"}";
        else if (had_offer) ctx->clipboard_files.notice = "{\"status\":\"cleared\"}";
        md_clipboard_files_clear(&files);
        if (!ctx->clipboard_files.watch && (result == MD_CLIPBOARD_FILES_OK ||
            result == MD_CLIPBOARD_FILES_TOO_MANY))
            fprintf(stderr, "host: clipboard files not sent (%s); use Send/Receive\n",
                    result == MD_CLIPBOARD_FILES_OK ? "files-read not granted or unsupported peer" : "too many files");
    }
}

static void host_clipboard_entry_pump(HostCtx *ctx, HostFiles *files, const HostOperationOwner *owner,
                                     size_t i) {
    MdFeatureOperation *op = &ctx->feature_ops.active[i];
    bool write = op->feature == MD_WIRE_FILES_WRITE;
    size_t index = ctx->file_ops[i].index;
    char name[HOST_CLIPBOARD_NAME_MAX + 1];
    HostFileResult r = host_clipboard_entry(files, owner, write ? HOST_FILE_WRITE : HOST_FILE_READ,
                                            index, name);
    if (r.code) host_clipboard_entry_error(ctx, op, r.code);
    else if (r.state == HOST_FILE_OPEN && !op->opened) {
        cJSON *json = cJSON_CreateObject();
        bool ok = json && cJSON_AddStringToObject(json, "status", "open") &&
            cJSON_AddNumberToObject(json, "size", (double)r.size) &&
            (write || cJSON_AddStringToObject(json, "name", name));
        char *body = ok ? cJSON_PrintUnformatted(json) : NULL;
        if (body) op->opened = host_clipboard_state(ctx, op, body, MD_SEND_ORDERED);
        cJSON_free(body);
        cJSON_Delete(json);
    } else if (r.state == HOST_FILE_OPEN && write) {
        if (r.eof) host_file_terminal(ctx, op, MD_MCP_OK, &r);
        else {
            host_file_upload_credit(ctx, op, &r);
            if (ctx->file_ops[i].write_pending_len) {
                HostFileResult part = host_clipboard_write(files, owner, index, r.next_offset,
                    ctx->file_ops[i].write_pending, ctx->file_ops[i].write_pending_len);
                ctx->file_ops[i].write_pending_len = 0;
                if (part.code) host_clipboard_entry_error(ctx, op, part.code);
                host_file_result_clear(&part);
            }
        }
    } else if (r.state == HOST_FILE_OPEN) {
        MdFeatureFlow *flow = &op->flow[MD_FEATURE_HOST];
        size_t *want = &ctx->file_ops[i].read_request;
        if (r.eof && flow->consumed == r.size && !*want) {
            host_file_terminal(ctx, op, MD_MCP_OK, &r);
            ++ctx->clipboard_files.read_done;
        } else if (*want || (!r.eof && (flow->next < flow->cap || !r.size))) {
            if (!*want) {
                uint64_t window = flow->cap - flow->next;
                size_t chunk_limit = host_download_chunk_limit(ctx);
                *want = !r.size ? 1 : window < chunk_limit ? (size_t)window : chunk_limit;
            }
            HostFileResult chunk = host_clipboard_read(files, owner, index, flow->next, *want);
            if (chunk.code) host_clipboard_entry_error(ctx, op, chunk.code);
            else if (chunk.chunk) {
                size_t len;
                const uint8_t *bytes = host_file_chunk_data(chunk.chunk, &len);
                MdFeatureFrame data = {.feature = op->feature, .kind = MD_FEATURE_DATA,
                    .operation_id = op->id, .position = flow->next, .body = bytes, .body_len = len};
                if (!len || host_enqueue_feature(ctx, &data, ctx->control_epoch, MD_SEND_PROGRESS)) {
                    flow->next += len;
                    *want = 0;
                }
            }
            host_file_result_clear(&chunk);
        }
    }
    host_file_result_clear(&r);
}

static void host_clipboard_pump(HostCtx *ctx) {
    HostFiles *files = host_services_files(ctx->services);
    HostOperationOwner owner = host_file_owner(ctx);
    if (host_clipboard_op(ctx, ctx->clipboard_files.watch) &&
        !host_clipboard_gate(ctx, MD_CLIPBOARD_SEND))
        host_file_terminal(ctx, host_clipboard_op(ctx, ctx->clipboard_files.watch), MD_MCP_DENIED, NULL);
    if (host_clipboard_op(ctx, ctx->clipboard_files.upload) &&
        !host_clipboard_gate(ctx, MD_CLIPBOARD_RECEIVE))
        host_file_terminal(ctx, host_clipboard_op(ctx, ctx->clipboard_files.upload), MD_MCP_DENIED, NULL);
    if (host_clipboard_gate(ctx, MD_CLIPBOARD_SEND) || ctx->clipboard_files.upload)
        host_clipboard_sample(ctx);

    MdFeatureOperation *watch = host_clipboard_op(ctx, ctx->clipboard_files.watch);
    if (watch) {
        if (ctx->clipboard_files.watch_pending &&
            host_clipboard_state(ctx, watch, "{\"status\":\"watching\"}", MD_SEND_ORDERED))
            ctx->clipboard_files.watch_pending = false;
        if (!ctx->clipboard_files.watch_pending && ctx->clipboard_files.pending.count) {
            HostFileLease lease = host_clipboard_lease(ctx, false);
            MdClipboardFiles *pending = &ctx->clipboard_files.pending;
            MdMcpCode code = lease.data ? host_clipboard_begin(files, &owner, lease, HOST_FILE_READ,
                pending, pending->count, 0) : MD_MCP_UNAVAILABLE;
            if (code != MD_MCP_BUSY) {
                md_clipboard_files_clear(pending);
                if (!code) { ctx->clipboard_files.pinning = true; host_clipboard_activity(ctx, watch, true); }
                else ctx->clipboard_files.notice = "{\"refused\":\"not_granted\"}";
            }
        }
        HostClipboardResult r = host_clipboard_take(files, &owner, HOST_FILE_READ);
        if (ctx->clipboard_files.pinning && r.state == HOST_CLIPBOARD_READY) {
            char body[150];
            snprintf(body, sizeof(body), "{\"offer\":\"%s\",\"count\":%zu,\"bytes\":%llu}",
                r.offer, r.count, (unsigned long long)r.bytes);
            if (host_clipboard_state(ctx, watch, body, MD_SEND_PROGRESS)) {
                strcpy(ctx->clipboard_files.offer, r.offer);
                ctx->clipboard_files.pinning = false;
            }
        } else if (ctx->clipboard_files.pinning && r.state == HOST_CLIPBOARD_FAILED) {
            host_clipboard_abort_batch(ctx, false);
            ctx->clipboard_files.notice = r.code == MD_MCP_TOO_LARGE ?
                "{\"refused\":\"too_large\"}" : "{\"refused\":\"unavailable\"}";
        } else if (ctx->clipboard_files.offer[0] && ctx->clipboard_files.read_done == r.count)
            host_clipboard_abort_batch(ctx, false);
        if (ctx->clipboard_files.notice && !ctx->clipboard_files.watch_pending &&
            host_clipboard_state(ctx, watch, ctx->clipboard_files.notice, MD_SEND_PROGRESS))
            ctx->clipboard_files.notice = NULL;
    }
    MdFeatureOperation *upload = host_clipboard_op(ctx, ctx->clipboard_files.upload);
    if (upload && ctx->clipboard_files.upload_start) {
        HostFileLease lease = host_clipboard_lease(ctx, true);
        MdMcpCode code = lease.data ? host_clipboard_begin(files, &owner, lease, HOST_FILE_WRITE,
            NULL, ctx->clipboard_files.upload_count, ctx->clipboard_files.upload_bytes) : MD_MCP_UNAVAILABLE;
        if (code == MD_MCP_OK) {
            HostClipboardResult r = host_clipboard_take(files, &owner, HOST_FILE_WRITE);
            strcpy(ctx->clipboard_files.upload_offer, r.offer);
            ctx->clipboard_files.upload_start = false;
            host_clipboard_activity(ctx, upload, true);
        } else if (code != MD_MCP_BUSY) {
            host_file_terminal(ctx, upload, code, NULL);
            upload = NULL;
        }
    }
    if (upload && !ctx->clipboard_files.upload_start) {
        HostClipboardResult r = host_clipboard_take(files, &owner, HOST_FILE_WRITE);
        if (!upload->opened && r.state == HOST_CLIPBOARD_READY) {
            char body[100];
            snprintf(body, sizeof(body), "{\"status\":\"accepted\",\"offer\":\"%s\"}", r.offer);
            upload->opened = host_clipboard_state(ctx, upload, body, MD_SEND_ORDERED);
        } else if (r.state == HOST_CLIPBOARD_FAILED) {
            char body[180];
            snprintf(body, sizeof(body), "{\"error\":\"%s\",\"published_count\":%zu,\"failed_index\":%zu}",
                md_mcp_code_name(r.code), r.published, r.failed_index);
            host_clipboard_state(ctx, upload, body, MD_SEND_TERMINAL);
        } else if (r.state == HOST_CLIPBOARD_COMPLETE) {
            MdClipboardFiles paths;
            uint64_t revision;
            bool ok = host_clipboard_gate(ctx, MD_CLIPBOARD_RECEIVE) &&
                md_clipboard_revision(ctx->clipboard, &revision) && revision == ctx->clipboard_files.revision &&
                host_clipboard_paths(files, &owner, &paths);
            if (ok) {
                ok = md_clipboard_write_files(ctx->clipboard, &paths) == MD_CLIPBOARD_FILES_OK;
                md_clipboard_files_clear(&paths);
            }
            host_clipboard_state(ctx, upload, ok ? "{\"status\":\"complete\"}" :
                "{\"error\":\"clipboard_unavailable\",\"published\":true}", MD_SEND_TERMINAL);
        }
    }
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (ctx->file_ops[i].clipboard && ctx->feature_ops.active[i].id == ctx->file_ops[i].id)
            host_clipboard_entry_pump(ctx, files, &owner, i);
}
