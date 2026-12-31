/* Clipboard jobs share HostFiles' worker, quota, and generation fence. */
static Root *clipboard_root(HostFiles *f) {
    return f->clipboard_drop[0] ? find_root(f, HOST_FILE_WRITE, f->clipboard_drop) :
        &f->roots[HOST_FILE_WRITE][0];
}

static Batch *batch_find(HostFiles *f, const HostOperationOwner *o, HostFileDirection d) {
    for (size_t i = 0; i < 2; ++i) {
        Batch *b = &f->batches[i];
        if (b->used && b->direction == d && host_operation_owner_matches(o, &b->owner))
            return b;
    }
    return NULL;
}

static Batch *batch_next(HostFiles *f) {
    Batch *next = NULL;
    for (size_t i = 0; i < 2; ++i) {
        Batch *b = &f->batches[i];
        if (b->used && b->cancelled) return b;
        if (b->used && b->job) next = b;
    }
    return next;
}

static bool batch_valid(HostFiles *f, Batch *b) {
    pthread_mutex_lock(&f->mu);
    bool valid = !f->stopping && !b->cancelled && b->lease.valid(b->lease.data);
    pthread_mutex_unlock(&f->mu);
    return valid;
}

static bool batch_token(char token[33]) {
    unsigned char data[16];
    if (RAND_bytes(data, sizeof(data)) != 1) return false;
    for (size_t i = 0; i < sizeof(data); ++i) snprintf(token + 2*i, 3, "%02x", data[i]);
    return true;
}

static bool batch_leaf(const char *name) {
    size_t n = strlen(name);
    return n <= HOST_CLIPBOARD_NAME_MAX && !strchr(name, '/') && valid_path(name, n);
}

static MdMcpCode batch_pin(Batch *b, size_t i, uint64_t *size) {
    char *path = b->local.paths[i];
#ifdef _WIN32
    for (char *p = path; *p; ++p) if (*p == '\\') *p = '/';
#endif
    char *slash = strrchr(path, '/');
    if (!slash || !batch_leaf(slash + 1)) return MD_MCP_INVALID_ARGS;
    BatchEntry *e = &b->entries[i];
    strcpy(e->name, slash + 1);
    size_t n = (size_t)(slash - path);
#ifdef _WIN32
    if (n == 2) ++n;
#endif
    if (!n) ++n;
    char parent[MD_POLICY_PATH_MAX];
    if (n >= sizeof(parent)) return MD_MCP_INVALID_ARGS;
    memcpy(parent, path, n);
    parent[n] = 0;
    e->source = file_root_pin_clipboard(parent);
    if (!e->source) return MD_MCP_DENIED;
    return file_root_open(e->source, e->name, NULL, &e->file, size);
}

static bool entry_hash(BatchEntry *e) {
    e->hash = EVP_MD_CTX_new();
    return e->hash && EVP_DigestInit_ex(e->hash, EVP_sha256(), NULL) == 1;
}

static bool entry_receipt(BatchEntry *e, HostFileResult *r) {
    r->has_receipt = EVP_DigestFinal_ex(e->hash, r->sha256, NULL) == 1;
    return r->has_receipt;
}

static bool batch_cleanup(Batch *b) {
    bool ok = true;
    for (size_t i = 0; i < b->result.count; ++i) {
        BatchEntry *e = &b->entries[i];
        ok &= file_root_dispose(e->file);
        e->file = NULL;
        file_root_close(e->source);
        e->source = NULL;
        EVP_MD_CTX_free(e->hash);
        e->hash = NULL;
        host_file_result_clear(&e->result);
    }
    md_clipboard_files_clear(&b->local);
    chunk_drop(b->input);
    b->input = NULL;
    return ok;
}

static void batch_run(HostFiles *f, Batch *b) {
    BatchJob job = b->job;
    HostClipboardResult result = b->result;
    size_t index = b->index;
    BatchEntry *e = &b->entries[index];
    HostFileResult entry = e->result;
    entry.chunk = NULL;
    bool cancelled = b->cancelled;
    b->running = true;
    b->deadline = md_monotonic_ns() + IDLE;
    pthread_mutex_unlock(&f->mu);
    MdMcpCode code = cancelled ? MD_MCP_CANCELLED : MD_MCP_OK;
    if (!code) switch (job) {
    case BATCH_PIN:
        for (size_t i = 0; !code && i < result.count; ++i) {
            BatchEntry *source = &b->entries[i];
            result.failed_index = i;
            if (!batch_valid(f, b)) { code = MD_MCP_CANCELLED; break; }
            code = batch_pin(b, i, &source->result.size);
            if (!code && source->result.size > HOST_FILE_STREAM_MAX - result.bytes)
                code = MD_MCP_TOO_LARGE;
            if (!code && !entry_hash(source)) code = MD_MCP_IO_ERROR;
            if (!code) {
                result.bytes += source->result.size;
                source->result.state = HOST_FILE_OPEN;
            }
        }
        break;
    case BATCH_OPEN: {
        char token[33];
        code = batch_token(token) ? file_root_open(b->root->backend, e->name, token,
                &e->file, &entry.size) : MD_MCP_IO_ERROR;
        if (!code && !entry_hash(e)) code = MD_MCP_IO_ERROR;
        if (!code && !entry.size) {
            entry.eof = true;
            if (!entry_receipt(e, &entry)) code = MD_MCP_IO_ERROR;
        }
        break;
    }
    case BATCH_READ:
    case BATCH_WRITE: {
        bool write = job == BATCH_WRITE;
        size_t n = b->length;
        if (!write && n > entry.size - b->offset) n = (size_t)(entry.size - b->offset);
        entry.chunk = write ? NULL : chunk_new(NULL, n);
        const uint8_t *data = write ? b->input->bytes : entry.chunk ? entry.chunk->bytes : NULL;
        if (!data) { code = MD_MCP_IO_ERROR; break; }
        code = write ? file_root_append(e->file, b->offset, data, n) :
            file_root_read(e->file, b->offset, entry.chunk->bytes, n);
        if (!code && n && EVP_DigestUpdate(e->hash, data, n) != 1) code = MD_MCP_IO_ERROR;
        entry.offset = b->offset;
        entry.next_offset = b->offset + n;
        entry.eof = entry.next_offset == entry.size;
        if (!code && entry.eof && !entry_receipt(e, &entry)) code = MD_MCP_IO_ERROR;
        break;
    }
    case BATCH_COMMIT:
        for (size_t i = 0; !code && i < result.count; ++i) {
            result.failed_index = i;
            if (!batch_valid(f, b)) { code = MD_MCP_CANCELLED; break; }
            code = file_root_prepare(b->entries[i].file);
            if (!code) code = file_root_preflight(b->entries[i].file);
        }
        for (size_t i = 0; !code && i < result.count; ++i) {
            result.failed_index = i;
            /* Recheck the pinned parent before each claim as well as the
             * all-entry preflight; the no-replace syscall handles the race. */
            code = file_root_preflight(b->entries[i].file);
            if (code) break;
            pthread_mutex_lock(&f->mu);
            roll_day(f);
            if (b->cancelled || f->stopping || !b->lease.valid(b->lease.data))
                code = MD_MCP_CANCELLED;
            else if (b->entries[i].result.size > DAILY_MAX - f->committed)
                code = MD_MCP_BUSY;
            pthread_mutex_unlock(&f->mu);
            if (code) break;
            code = file_root_publish(b->entries[i].file);
            if (!code) {
                ++result.published;
                pthread_mutex_lock(&f->mu);
                roll_day(f);
                f->committed += b->entries[i].result.size;
                pthread_mutex_unlock(&f->mu);
                code = file_root_sync_dir(b->entries[i].file);
            }
        }
        break;
    default:
        break;
    }
    pthread_mutex_lock(&f->mu);
    if (b->cancelled || !b->lease.valid(b->lease.data)) {
        b->cancelled = true;
        if (!code) code = MD_MCP_CANCELLED;
    }
    if (code || job == BATCH_COMMIT) {
        host_file_result_clear(&entry);
        pthread_mutex_unlock(&f->mu);
        bool clean = b->cleaned || batch_cleanup(b);
        pthread_mutex_lock(&f->mu);
        if (!b->cleaned && clean && b->direction == HOST_FILE_WRITE) f->staged -= b->result.bytes;
        b->cleaned = true;
        if (!clean && !code) code = MD_MCP_IO_ERROR;
        if (job != BATCH_COMMIT && job != BATCH_PIN) result.failed_index = index;
        result.code = code;
        result.state = code ? HOST_CLIPBOARD_FAILED : HOST_CLIPBOARD_COMPLETE;
    } else {
        if (job != BATCH_PIN) {
            host_file_result_clear(&e->result);
            entry.state = HOST_FILE_OPEN;
            e->result = entry;
        }
        chunk_drop(b->input);
        b->input = NULL;
        result.state = HOST_CLIPBOARD_READY;
    }
    b->result = result;
    b->job = BATCH_IDLE;
    b->running = false;
    b->progress = md_monotonic_ns();
    if (b->cancelled) {
        b->lease.release(b->lease.data);
        *b = (Batch){0};
    }
    pthread_cond_broadcast(&f->cv);
}

MdMcpCode host_clipboard_begin(HostFiles *f, const HostOperationOwner *o, HostFileLease lease,
    HostFileDirection d, const MdClipboardFiles *local, size_t count, uint64_t bytes) {
    if (!f || !o || o->kind != HOST_OWNER_VIEWER || o->generation != f->generation ||
        !lease.valid || !lease.retain || !lease.release) return MD_MCP_DENIED;
    if (d == HOST_FILE_READ && (!local || local->count != count)) return MD_MCP_INVALID_ARGS;
    if (!count || count > MD_CLIPBOARD_MAX_FILES || bytes > HOST_FILE_STREAM_MAX) return MD_MCP_TOO_LARGE;
    char offer[33];
    if (!batch_token(offer)) return MD_MCP_IO_ERROR;
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    roll_day(f);
    Batch *b = NULL;
    for (size_t i = 0; i < 2; ++i) if (!f->batches[i].used) b = &f->batches[i];
    Root *root = d == HOST_FILE_WRITE ? clipboard_root(f) : NULL;
    MdMcpCode code = MD_MCP_OK;
    if (f->stopping) code = MD_MCP_UNAVAILABLE;
    else if (!lease.valid(lease.data) || (d == HOST_FILE_READ && !f->clipboard_read)) code = MD_MCP_DENIED;
    else if (!b || batch_find(f, o, d)) code = MD_MCP_BUSY;
    else if (d == HOST_FILE_WRITE && (!root || !file_root_eligible(root->backend))) code = MD_MCP_UNAVAILABLE;
    else if (d == HOST_FILE_WRITE && (bytes > STAGED_MAX - f->staged || bytes > DAILY_MAX - f->committed))
        code = MD_MCP_BUSY;
    if (!code) {
        b->result = (HostClipboardResult){.state = d == HOST_FILE_READ ? HOST_CLIPBOARD_PENDING : HOST_CLIPBOARD_READY,
            .count = count, .bytes = d == HOST_FILE_WRITE ? bytes : 0};
        strcpy(b->result.offer, offer);
        if (d == HOST_FILE_READ) {
            for (size_t i = 0; i < count; ++i) {
                const char *path = local->paths[i];
                if (!path || strnlen(path, MD_POLICY_PATH_MAX) == MD_POLICY_PATH_MAX ||
                    !(b->local.paths[i] = strdup(path))) { code = MD_MCP_INVALID_ARGS; break; }
            }
            if (code) {
                md_clipboard_files_clear(&b->local);
                *b = (Batch){0};
            }
        }
        if (!code) {
            b->used = true;
            b->owner = *o;
            b->lease = lease;
            b->direction = d;
            b->root = root;
            b->born = b->progress = md_monotonic_ns();
            b->job = d == HOST_FILE_READ ? BATCH_PIN : BATCH_IDLE;
            lease.retain(lease.data);
            if (d == HOST_FILE_WRITE) f->staged += bytes;
            pthread_cond_signal(&f->cv);
        }
    }
    pthread_mutex_unlock(&f->mu);
    return code;
}

HostClipboardResult host_clipboard_take(HostFiles *f, const HostOperationOwner *o, HostFileDirection d) {
    HostClipboardResult r = {.state = HOST_CLIPBOARD_FAILED, .code = MD_MCP_NOT_FOUND};
    if (!f) return r;
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    Batch *b = batch_find(f, o, d);
    if (b && !b->cancelled) {
        r = b->result;
        if (b->job) r.state = HOST_CLIPBOARD_PENDING;
    }
    pthread_mutex_unlock(&f->mu);
    return r;
}

MdMcpCode host_clipboard_open_write(HostFiles *f, const HostOperationOwner *o, size_t index,
    const char *name, uint64_t bytes) {
    if (!f || !name || !batch_leaf(name)) return MD_MCP_INVALID_ARGS;
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    Batch *b = batch_find(f, o, HOST_FILE_WRITE);
    MdMcpCode code = MD_MCP_INVALID_ARGS;
    if (b && !b->cancelled && !b->job && b->result.state == HOST_CLIPBOARD_READY &&
        index < b->result.count && !b->entries[index].name[0] && bytes <= b->result.bytes - b->declared) {
        code = MD_MCP_OK;
        for (size_t i = 0; i < b->result.count; ++i)
            if (!strcmp(name, b->entries[i].name)) { code = MD_MCP_NAME_EXISTS; break; }
        if (!code) {
            BatchEntry *e = &b->entries[index];
            strcpy(e->name, name);
            e->result = (HostFileResult){.state = HOST_FILE_PENDING, .size = bytes};
            b->declared += bytes;
            b->index = index;
            b->job = BATCH_OPEN;
            pthread_cond_signal(&f->cv);
        }
    }
    pthread_mutex_unlock(&f->mu);
    return code;
}

static HostFileResult batch_entry_request(HostFiles *f, const HostOperationOwner *o,
    HostFileDirection d, size_t index, char *name, BatchJob job, uint64_t offset,
    const void *data, size_t length) {
    HostFileResult r = failure(MD_MCP_NOT_FOUND);
    if (!f) return r;
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    Batch *b = batch_find(f, o, d);
    if (!b || b->cancelled || index >= b->result.count) goto done;
    if (b->result.state == HOST_CLIPBOARD_FAILED) { r = failure(b->result.code); goto done; }
    if (b->job) { r = (HostFileResult){.state = HOST_FILE_PENDING}; goto done; }
    BatchEntry *e = &b->entries[index];
    if (!e->file || e->result.state != HOST_FILE_OPEN) goto done;
    r = e->result;
    r.chunk = NULL;
    if (name) strcpy(name, e->name);
    if (job == BATCH_READ && e->result.chunk && offset == r.offset) {
        r.chunk = e->result.chunk;
        atomic_fetch_add(&r.chunk->refs, 1);
    } else if (job) {
        if (r.eof || offset != r.next_offset || (job == BATCH_WRITE && length > r.size - offset)) {
            r = failure(MD_MCP_OFFSET_CONFLICT);
            goto done;
        }
        if (job == BATCH_WRITE && !(b->input = chunk_new(data, length))) {
            r = failure(MD_MCP_IO_ERROR);
            goto done;
        }
        b->job = job;
        b->index = index;
        b->offset = offset;
        b->length = length;
        r.state = HOST_FILE_PENDING;
        pthread_cond_signal(&f->cv);
    }
done:
    pthread_mutex_unlock(&f->mu);
    return r;
}

HostFileResult host_clipboard_entry(HostFiles *f, const HostOperationOwner *o,
    HostFileDirection d, size_t i, char name[HOST_CLIPBOARD_NAME_MAX + 1]) {
    return batch_entry_request(f, o, d, i, name, BATCH_IDLE, 0, NULL, 0);
}
HostFileResult host_clipboard_read(HostFiles *f, const HostOperationOwner *o, size_t i,
    uint64_t offset, size_t length) {
    if (!length || length > MD_MCP_FILE_CHUNK_MAX) return failure(MD_MCP_INVALID_ARGS);
    return batch_entry_request(f, o, HOST_FILE_READ, i, NULL, BATCH_READ, offset, NULL, length);
}
HostFileResult host_clipboard_write(HostFiles *f, const HostOperationOwner *o, size_t i,
    uint64_t offset, const void *data, size_t length) {
    if (!data || !length || length > MD_MCP_FILE_CHUNK_MAX) return failure(MD_MCP_INVALID_ARGS);
    return batch_entry_request(f, o, HOST_FILE_WRITE, i, NULL, BATCH_WRITE, offset, data, length);
}

MdMcpCode host_clipboard_commit(HostFiles *f, const HostOperationOwner *o) {
    if (!f) return MD_MCP_UNAVAILABLE;
    pthread_mutex_lock(&f->mu);
    expire_locked(f, md_monotonic_ns());
    Batch *b = batch_find(f, o, HOST_FILE_WRITE);
    MdMcpCode code = MD_MCP_OFFSET_CONFLICT;
    if (b && !b->cancelled && !b->job && b->result.state == HOST_CLIPBOARD_READY &&
        b->declared == b->result.bytes) {
        code = MD_MCP_OK;
        for (size_t i = 0; i < b->result.count; ++i) {
            BatchEntry *e = &b->entries[i];
            if (!e->file || e->result.next_offset != e->result.size) { code = MD_MCP_OFFSET_CONFLICT; break; }
        }
        if (!code) {
            b->job = BATCH_COMMIT;
            pthread_cond_signal(&f->cv);
        }
    }
    pthread_mutex_unlock(&f->mu);
    return code;
}

bool host_clipboard_paths(HostFiles *f, const HostOperationOwner *o, MdClipboardFiles *out) {
    *out = (MdClipboardFiles){0};
    if (!f) return false;
    pthread_mutex_lock(&f->mu);
    Batch *b = batch_find(f, o, HOST_FILE_WRITE);
    bool ok = b && !b->cancelled && !b->job && b->lease.valid(b->lease.data) &&
        b->result.state == HOST_CLIPBOARD_COMPLETE;
    for (size_t i = 0; ok && i < b->result.count; ++i) {
        const char *path = b->root->path;
        const char *name = b->entries[i].name;
        size_t length = strlen(path) + strlen(name) + 2;
        char *full = malloc(length);
        if (!full) { ok = false; break; }
        snprintf(full, length, "%s/%s", path, name);
#ifdef _WIN32
        for (char *p = full; *p; ++p) if (*p == '/') *p = '\\';
#endif
        out->paths[out->count++] = full;
    }
    pthread_mutex_unlock(&f->mu);
    if (!ok) md_clipboard_files_clear(out);
    return ok;
}

void host_clipboard_cancel(HostFiles *f, const HostOperationOwner *o, HostFileDirection d) {
    if (!f) return;
    pthread_mutex_lock(&f->mu);
    Batch *b = batch_find(f, o, d);
    if (b) {
        b->cancelled = true;
        if (b->running && b->deadline > md_monotonic_ns() + DRAIN)
            b->deadline = md_monotonic_ns() + DRAIN;
        pthread_cond_signal(&f->cv);
    }
    pthread_mutex_unlock(&f->mu);
}
