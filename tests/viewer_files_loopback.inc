/* The viewer's real Send file… / Receive file… state machine, and the
 * --send-file / --receive-file command line that drives it, against the real
 * host stream handler over a TCP session. The pickers are fakes the test
 * completes explicitly, and the stall clock is injected, so every
 * transition is causal and nothing sleeps. */
#include "../src/client/viewer_files.h"

#define VF_BYTES 40000u /* three DATA chunks, inside one bandwidth burst */

typedef struct {
    Pair p;
    HostCtx *host;
    MdViewerFile file;
    MdFeatureOperations ops;
    uint32_t grants, bound;
    uint64_t id, now;
    unsigned starts, sent, closes, picks, open_picks, opens;
    bool linked, tamper, pick_refuse;
    int pick_token;
    bool pick_open, pick_done;
    MdFileResult pick_result;
    char pick_name[64], pick_path[MD_POLICY_PATH_MAX];
} ViewerFileLoop;

static void vf_host_frame(ViewerFileLoop *l, const MdFeatureFrame *in) {
    MdFeatureFrame f = *in;
    char body[256];
    if (l->tamper && f.kind == MD_FEATURE_STATE && f.body_len < sizeof(body)) {
        memcpy(body, f.body, f.body_len);
        body[f.body_len] = 0;
        char *sha = strstr(body, "\"sha256\":\"");
        if (sha) {
            sha += strlen("\"sha256\":\"");
            *sha = *sha == '0' ? '1' : '0';
            f.body = (const uint8_t *)body;
            l->tamper = false;
        }
    }
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX];
    size_t bytes = md_feature_encode(&f, wire, sizeof(wire));
    if (!bytes || md_stream_send(l->p.host, MD_PKT_FEATURE, 0, wire, (uint32_t)bytes)) abort();
    MdPacketHeader hdr;
    uint8_t *payload = NULL;
    if (md_stream_recv(l->p.peer, &hdr, &payload, 1000) || hdr.type != MD_PKT_FEATURE) abort();
    MdFeatureFrame reply;
    MdFeatureOperation *op;
    cJSON *json;
    MdFeatureAdmission a = md_feature_receive(&l->ops, payload, hdr.payload_len, MD_FEATURE_HOST,
        l->bound, l->grants, &reply, &op, &json);
    MD_CHECK(a != MD_FEATURE_CLOSE);
    /* As client_handle_feature routes files frames. */
    if (a == MD_FEATURE_FLOW_ERROR) md_viewer_file_clear(&l->file, "File transfer flow-control failure", true);
    else if (a == MD_FEATURE_DISPATCH || a == MD_FEATURE_CANCELLED)
        md_viewer_file_frame(&l->file, &reply, op, json, l->now);
    cJSON_Delete(json);
    free(payload);
}

static bool vf_send(void *data, const MdFeatureFrame *f, MdFeatureSendClass cls) {
    (void)cls;
    ViewerFileLoop *l = data;
    ++l->sent;
    send_file_frame(l->p, l->host, *f);
    return true;
}
static MdFeatureOperation *vf_start(void *data, MdWireFeature feature, const cJSON *args) {
    ViewerFileLoop *l = data;
    char *json = cJSON_PrintUnformatted(args);
    if (!json) abort();
    MdFeatureFrame f = {.feature = feature, .kind = MD_FEATURE_START, .operation_id = ++l->id,
        .body = (const uint8_t *)json, .body_len = strlen(json)};
    MdFeatureOperation *op = NULL;
    bool ok = md_feature_admit(&l->ops, &f, MD_FEATURE_VIEWER, l->bound, l->grants, &op) == MD_FEATURE_DISPATCH;
    if (ok) {
        ++l->starts;
        vf_send(l, &f, MD_SEND_PROGRESS);
    } else if (op) md_feature_retire(op);
    cJSON_free(json);
    return ok ? op : NULL;
}
static void vf_retire(void *data, uint64_t id, MdWireFeature feature, bool cancel) {
    ViewerFileLoop *l = data;
    if (cancel) {
        MdFeatureFrame f = {.feature = feature, .kind = MD_FEATURE_CANCEL, .operation_id = id};
        vf_send(l, &f, MD_SEND_TERMINAL);
    }
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (l->ops.active[i].id == id) md_feature_retire(&l->ops.active[i]);
}
static MdFilePick *vf_pick(void *data, const char *name) {
    ViewerFileLoop *l = data;
    MD_CHECK(!l->pick_open);
    ++l->picks;
    l->pick_open = true;
    l->pick_done = false;
    snprintf(l->pick_name, sizeof(l->pick_name), "%s", name);
    return (MdFilePick *)&l->pick_token;
}
static bool vf_pick_poll(void *data, MdFilePick *pick, MdFileResult *result, char **path) {
    ViewerFileLoop *l = data;
    MD_CHECK(pick == (MdFilePick *)&l->pick_token && l->pick_open);
    if (!l->pick_done) return false;
    *result = l->pick_result;
    *path = l->pick_result == MD_FILE_OK ? strdup(l->pick_path) : NULL;
    return true;
}
static void vf_pick_destroy(void *data, MdFilePick *pick) {
    ViewerFileLoop *l = data;
    MD_CHECK(pick == (MdFilePick *)&l->pick_token && l->pick_open);
    l->pick_open = false;
}
static bool vf_cancelled(void *data) { return !((ViewerFileLoop *)data)->linked; }
static MdFilePick *vf_pick_open(void *data) {
    ViewerFileLoop *l = data;
    if (l->pick_refuse) return NULL;
    MD_CHECK(!l->pick_open);
    ++l->open_picks;
    l->pick_open = true;
    l->pick_done = false;
    l->pick_name[0] = 0;
    return (MdFilePick *)&l->pick_token;
}
/* The viewer's real opener, wrapped to count closes. */
typedef struct { ViewerFileLoop *loop; MdViewerFileSource inner; } VfOpened;
static bool vf_opened_read(void *handle, void *data, size_t length) {
    VfOpened *o = handle;
    return o->inner.read(o->inner.handle, data, length);
}
static void vf_opened_close(void *handle) {
    VfOpened *o = handle;
    ++o->loop->closes;
    o->inner.close(o->inner.handle);
    free(o);
}
static bool vf_open_source(void *data, const char *path, MdViewerFileSource *source, int64_t *size) {
    ViewerFileLoop *l = data;
    ++l->opens;
    MdViewerFileSource inner;
    if (!md_viewer_file_source_open(path, &inner, size)) return false;
    VfOpened *o = malloc(sizeof(*o));
    if (!o) abort();
    *o = (VfOpened){l, inner};
    *source = (MdViewerFileSource){o, vf_opened_read, vf_opened_close};
    return true;
}

typedef struct { ViewerFileLoop *loop; int fd; } VfSource;
static bool vf_read(void *handle, void *data, size_t length) {
    VfSource *s = handle;
    return read(s->fd, data, length) == (ssize_t)length;
}
static void vf_close(void *handle) {
    VfSource *s = handle;
    ++s->loop->closes;
    close(s->fd);
    free(s);
}
static void vf_drop(ViewerFileLoop *l, const char *path, int64_t size_override) {
    VfSource *s = malloc(sizeof(*s));
    if (!s) abort();
    s->loop = l;
    s->fd = open(path, O_RDONLY | FX_BINARY);
    struct stat st;
    if (s->fd < 0 || fstat(s->fd, &st)) abort();
    MdViewerFileSource source = {s, vf_read, vf_close};
    md_viewer_file_drop(&l->file, source, size_override >= 0 ? size_override : st.st_size, path, l->grants);
}

static void vf_wait(ViewerFileLoop *l) {
    HostFiles *files = host_services_files(l->host->services);
    HostOperationOwner owner = host_file_owner(l->host);
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i) {
        if (!l->host->file_ops[i].id) continue;
        MdFeatureOperation *op = &l->host->feature_ops.active[i];
        HostFileResult r = host_files_test_wait(files, &owner,
            op->feature == MD_WIRE_FILES_WRITE ? HOST_FILE_WRITE : HOST_FILE_READ, l->host->file_ops[i].handle);
        host_file_result_clear(&r);
    }
}
static void vf_drain(ViewerFileLoop *l) {
    HostWriter *w = &l->host->writer;
    MdSendPacket packet;
    uint64_t ready;
    while (md_feature_queue_take(&w->feature, false, &w->files, md_monotonic_ns(), &packet, &ready)) {
        MdFeatureFrame f;
        if (!md_feature_decode(&f, packet.data, packet.len)) abort();
        vf_host_frame(l, &f);
        free(packet.data);
    }
}
static void vf_step(ViewerFileLoop *l) {
    md_viewer_file_pump(&l->file, l->linked, l->now);
    host_file_pump(l->host);
    vf_wait(l);
    host_file_pump(l->host);
    vf_drain(l);
}
/* A whole-file upload grant need not acknowledge an intermediate offset.
 * For mid-transfer test stops, observe the DATA offset instead. */
static uint64_t vf_transfer_offset(const ViewerFileLoop *l) {
    if (l->file.op && l->file.direction == MD_WIRE_FILES_WRITE)
        return l->file.op->flow[MD_FEATURE_VIEWER].next;
    return l->file.progress;
}
static void vf_run(ViewerFileLoop *l, uint64_t stop) {
    for (int i = 0; i < 64 && md_viewer_file_busy(&l->file) && (!l->pick_open || l->pick_done) &&
         (!stop || vf_transfer_offset(l) < stop); ++i) vf_step(l);
}
/* Wait out a cancelled host slot so staging removal has finished. */
static void vf_settle(ViewerFileLoop *l, HostFileDirection d, const char *handle) {
    HostOperationOwner owner = host_file_owner(l->host);
    HostFileResult r = host_files_test_wait(host_services_files(l->host->services), &owner, d, handle);
    host_file_result_clear(&r);
    host_file_pump(l->host);
    vf_drain(l);
}
static const char *vf_handle(ViewerFileLoop *l, char out[33]) {
    out[0] = 0;
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (l->host->file_ops[i].id) memcpy(out, l->host->file_ops[i].handle, 33);
    return out;
}
static bool vf_host_idle(ViewerFileLoop *l) {
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (l->host->feature_ops.active[i].id || l->host->file_ops[i].id) return false;
    return true;
}
static size_t vf_entries(const char *path) {
    DIR *d = opendir(path);
    size_t n = 0;
    if (!d) return SIZE_MAX;
    for (struct dirent *e; (e = readdir(d));)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) ++n;
    closedir(d);
    return n;
}
static void vf_choose(ViewerFileLoop *l, MdFileResult result, const char *path) {
    l->pick_result = result;
    snprintf(l->pick_path, sizeof(l->pick_path), "%s", path ? path : "");
    fx_native(l->pick_path); /* as the platform Save As dialog returns it */
    l->pick_done = true;
}
static void vf_status(ViewerFileLoop *l, const char *want) {
    MD_CHECK(l->file.status && !strcmp(l->file.status, want));
    if (!l->file.status || strcmp(l->file.status, want))
        fprintf(stderr, "viewer files: status \"%s\", want \"%s\"\n", l->file.status ? l->file.status : "", want);
}
static void vf_status_has(ViewerFileLoop *l, const char *a, const char *b) {
    bool ok = l->file.status && strstr(l->file.status, a) && (!b || strstr(l->file.status, b));
    MD_CHECK(ok);
    if (!ok) fprintf(stderr, "viewer files: status \"%s\", want \"%s\" and \"%s\"\n",
                     l->file.status ? l->file.status : "", a, b ? b : "");
}
static void vf_outcome(ViewerFileLoop *l, MdViewerFileOutcome want, int exit_code) {
    MD_CHECK(l->file.outcome == want && md_viewer_file_exit_code(l->file.outcome) == exit_code);
    if (l->file.outcome != want)
        fprintf(stderr, "viewer files: outcome %d, want %d (%s)\n", (int)l->file.outcome, (int)want,
                l->file.status ? l->file.status : "");
}
static void vf_reset_bucket(ViewerFileLoop *l) {
    md_feature_file_bucket_init(&l->host->writer.files, md_monotonic_ns());
}

/* Typed local paths: the Files panel fallback for a desktop without a
 * portal or a failing chooser, through the same reader and state machine. */
static void vf_typed(ViewerFileLoop *l, const char *local, const char *drop, const char *upload,
                     const uint8_t *original) {
    char out[64], path[MD_POLICY_PATH_MAX], typed[MD_POLICY_PATH_MAX], fifo[MD_POLICY_PATH_MAX];
#ifdef _WIN32
    /* Windows forms: drive paths with either separator and UNC are absolute
     * and come back native (the staged saver refuses '/'); drive-relative,
     * rooted-without-drive and POSIX paths are not absolute. */
    static const char *const home = "C:\\Users\\fixture";
    static const char *const kept[] = {"X:\\data\\up.bin", "\\\\server\\share\\up.bin",
                                       "D:\\$HOME\\%USERPROFILE%\\*.bin"}; /* no shell expansion */
    for (size_t i = 0; i < sizeof(kept) / sizeof(*kept); ++i)
        MD_CHECK(md_viewer_file_expand_path(kept[i], home, out, sizeof(out)) && !strcmp(out, kept[i]));
    MD_CHECK(md_viewer_file_expand_path("x:/data/up.bin", home, out, sizeof(out)) &&
             !strcmp(out, "x:\\data\\up.bin"));
    MD_CHECK(md_viewer_file_expand_path("~/up.bin", home, out, sizeof(out)) &&
             !strcmp(out, "C:\\Users\\fixture\\up.bin"));
    MD_CHECK(md_viewer_file_expand_path("~/up.bin", "C:/Users/fixture", out, sizeof(out)) &&
             !strcmp(out, "C:\\Users\\fixture\\up.bin"));
    MD_CHECK(md_viewer_file_expand_path("~\\up.bin", home, out, sizeof(out)) &&
             !strcmp(out, "C:\\Users\\fixture\\up.bin"));
    MD_CHECK(md_viewer_file_expand_path("~", home, out, sizeof(out)) && !strcmp(out, home));
    static const char *const refused[] = {"~fixture\\up.bin", "up.bin", ".\\up.bin", "C:up.bin", "\\up.bin",
                                          "/srv/up.bin", "%USERPROFILE%\\up.bin", ""};
    for (size_t i = 0; i < sizeof(refused) / sizeof(*refused); ++i)
        MD_CHECK(!md_viewer_file_expand_path(refused[i], home, out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("~/up.bin", NULL, out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("~/up.bin", "relative-home", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("~/a-name-longer-than-the-buffer.bin", home, out, 16));
#else
    MD_CHECK(md_viewer_file_expand_path("~/up.bin", "/home/fixture", out, sizeof(out)) &&
             !strcmp(out, "/home/fixture/up.bin"));
    MD_CHECK(md_viewer_file_expand_path("~", "/home/fixture", out, sizeof(out)) &&
             !strcmp(out, "/home/fixture"));
    MD_CHECK(md_viewer_file_expand_path("/srv/$HOME/*.bin", "/home/fixture", out, sizeof(out)) &&
             !strcmp(out, "/srv/$HOME/*.bin")); /* no shell expansion */
    MD_CHECK(!md_viewer_file_expand_path("~fixture/up.bin", "/home/fixture", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("up.bin", "/home/fixture", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("./up.bin", "/home/fixture", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("$HOME/up.bin", "/home/fixture", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("~\\up.bin", "/home/fixture", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("", "/home/fixture", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("~/up.bin", NULL, out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("~/up.bin", "relative-home", out, sizeof(out)));
    MD_CHECK(!md_viewer_file_expand_path("~/a-name-longer-than-the-buffer.bin", "/home/fixture", out, 16));
#endif
    MD_CHECK(strstr(md_viewer_file_typed_hint(true, false), "No file chooser is available") &&
             !strstr(md_viewer_file_typed_hint(true, false), "Flatpak"));
    MD_CHECK(strstr(md_viewer_file_typed_hint(true, true), "No file chooser is available") &&
             strstr(md_viewer_file_typed_hint(true, true), "reach only the sandbox's own files") &&
             strstr(md_viewer_file_typed_hint(true, true), "~/.var/app/org.metadesk.Client"));
    MD_CHECK(!strncmp(md_viewer_file_typed_hint(false, false), "Or type an absolute local path", 30) &&
             strstr(md_viewer_file_typed_hint(false, true), "sandbox's own files"));

    /* Send an absolute path; an empty destination keeps the local name. */
    vf_reset_bucket(l);
    unsigned opens = l->opens, closes = l->closes;
    md_viewer_file_send_local(&l->file, upload, NULL, "drop", "", l->grants, l->now);
    MD_CHECK(md_viewer_file_busy(&l->file) && l->opens == opens + 1);
    vf_run(l, 0);
    vf_status(l, "File sent and verified");
    vf_outcome(l, MD_VIEWER_FILE_DONE, 0);
    fx_join(path, drop, "upload.bin");
    MD_CHECK(fx_same(path, original, VF_BYTES) && !unlink(path) && l->closes == closes + 1 && vf_host_idle(l));
    /* A leading ~ is home; the typed destination name is used. */
    vf_reset_bucket(l);
    md_viewer_file_send_local(&l->file, "~/upload.bin", local, "drop", "typed.bin", l->grants, l->now);
    vf_run(l, 0);
    vf_status(l, "File sent and verified");
    fx_join(path, drop, "typed.bin");
    MD_CHECK(fx_same(path, original, VF_BYTES) && !unlink(path) && vf_host_idle(l));

    /* Refused locally, before anything reaches the host. */
    unsigned sent = l->sent;
    static const char *const relative[] = {"upload.bin", "./upload.bin", "~fixture/upload.bin", ""};
    for (size_t i = 0; i < sizeof(relative) / sizeof(*relative); ++i) {
        md_viewer_file_send_local(&l->file, relative[i], local, "drop", "x.bin", l->grants, l->now);
        vf_status(l, "Type an absolute local path; only a leading ~ is expanded");
        vf_outcome(l, MD_VIEWER_FILE_LOCAL_IO, 6);
    }
    fx_join(typed, local, "missing.bin");
#ifdef _WIN32
    /* A named pipe is the Windows non-disk file: refused, not blocked. */
    snprintf(fifo, sizeof(fifo), "\\\\.\\pipe\\md-viewer-files-%lu", GetCurrentProcessId());
    HANDLE pipe = CreateNamedPipeA(fifo, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 0, 0, NULL);
    MD_CHECK(pipe != INVALID_HANDLE_VALUE);
#else
    fx_join(fifo, local, "pipe");
    MD_CHECK(!mkfifo(fifo, 0600));
#endif
    const char *unreadable[] = {typed, local, fifo}; /* nonexistent, directory, FIFO/pipe (not blocked) */
    for (size_t i = 0; i < 3; ++i) {
        md_viewer_file_send_local(&l->file, unreadable[i], local, "drop", "x.bin", l->grants, l->now);
        vf_status(l, "Cannot read this file or it exceeds 64 MiB");
        vf_outcome(l, MD_VIEWER_FILE_LOCAL_IO, 6);
        MD_CHECK(!md_viewer_file_active(&l->file));
    }
#ifdef _WIN32
    CloseHandle(pipe);
#else
    MD_CHECK(!unlink(fifo));
#endif
    md_viewer_file_send_local(&l->file, upload, local, "drop", "x.bin", MD_FEATURE_FILES_READ, l->now);
    MD_CHECK(l->sent == sent && !md_viewer_file_active(&l->file) && vf_host_idle(l));

    /* Receive into a typed path (with ~), verified and published. */
    vf_reset_bucket(l);
    fx_join(typed, local, "typed-saved.bin");
    md_viewer_file_receive_local(&l->file, "export", "report.bin", "~/typed-saved.bin", local,
                                 l->grants, l->now);
    MD_CHECK(md_viewer_file_busy(&l->file) && l->sent > sent);
    vf_run(l, 0);
    vf_status(l, "File saved");
    MD_CHECK(fx_same(typed, original, VF_BYTES) && vf_host_idle(l));
    /* Existing typed destination: refused before START, with a free name. */
    sent = l->sent;
    md_viewer_file_receive_local(&l->file, "export", "report.bin", typed, local, l->grants, l->now);
    vf_status_has(l, "\"typed-saved.bin\" already exists. metadesk never overwrites files",
                  "\"typed-saved (1).bin\"");
    vf_outcome(l, MD_VIEWER_FILE_EXISTS, 3);
    MD_CHECK(l->sent == sent && !md_viewer_file_busy(&l->file) && vf_host_idle(l));
    MD_CHECK(fx_same(typed, original, VF_BYTES) && !unlink(typed));
    /* Relative or ~user destinations are refused, nothing sent. */
    md_viewer_file_receive_local(&l->file, "export", "report.bin", "typed.bin", local, l->grants, l->now);
    vf_status(l, "Type an absolute local path; only a leading ~ is expanded");
    md_viewer_file_receive_local(&l->file, "export", "report.bin", "~fixture/t.bin", local, l->grants, l->now);
    vf_outcome(l, MD_VIEWER_FILE_LOCAL_IO, 6);
    MD_CHECK(l->sent == sent && access(typed, F_OK) == -1);
    MD_CHECK(l->file.chooser_unavailable); /* still leading with typed paths */
}

static void vf_cli_parse(const char *upload, const char *local) {
    MdViewerFileCli cli;
    char error[256];
    MD_CHECK(md_viewer_file_cli_parse(&cli, NULL, NULL, NULL, NULL, error, sizeof(error)) && !cli.direction);
    MD_CHECK(md_viewer_file_cli_parse(&cli, upload, "drop", NULL, NULL, error, sizeof(error)) &&
             cli.direction == MD_WIRE_FILES_WRITE && !strcmp(cli.root, "drop") &&
             !strcmp(cli.path, "upload.bin") && !strcmp(cli.local, upload));
    md_viewer_file_cli_free(&cli);
    MD_CHECK(md_viewer_file_cli_parse(&cli, upload, "drop/", NULL, NULL, error, sizeof(error)) &&
             !strcmp(cli.path, "upload.bin"));
    md_viewer_file_cli_free(&cli);
    MD_CHECK(md_viewer_file_cli_parse(&cli, upload, "drop/in/renamed.bin", NULL, NULL, error, sizeof(error)) &&
             !strcmp(cli.root, "drop") && !strcmp(cli.path, "in/renamed.bin"));
    md_viewer_file_cli_free(&cli);
    MD_CHECK(md_viewer_file_cli_parse(&cli, NULL, NULL, "export/sub/report.bin", "relative.bin",
                                      error, sizeof(error)) &&
             cli.direction == MD_WIRE_FILES_READ && !strcmp(cli.root, "export") &&
             !strcmp(cli.path, "sub/report.bin"));
#ifdef _WIN32
    /* GetFullPathNameW: drive-absolute with native separators. */
    const char *leaf = "\\relative.bin";
    MD_CHECK(cli.local[1] == ':' && cli.local[2] == '\\');
#else
    const char *leaf = "/relative.bin";
    MD_CHECK(cli.local[0] == '/');
#endif
    MD_CHECK(strlen(cli.local) > strlen(leaf) && !strcmp(cli.local + strlen(cli.local) - strlen(leaf), leaf));
    md_viewer_file_cli_free(&cli);
#ifdef _WIN32
    MD_CHECK(md_viewer_file_cli_parse(&cli, "C:\\data\\up.bin", "drop", NULL, NULL, error, sizeof(error)) &&
             !strcmp(cli.path, "up.bin"));
    md_viewer_file_cli_free(&cli);
#endif
    static const char *const bad[][4] = {
        {"x", NULL, NULL, NULL}, {NULL, "drop", NULL, NULL}, {"x", "drop", "export/a", "b"},
        {"x", "drop", NULL, "b"}, {"x", "/name", NULL, NULL}, {"x", "0123456789abcdef0123456789abcdefX", NULL, NULL},
        {"dir/", "drop", NULL, NULL}, {NULL, NULL, "export", "b"}, {NULL, NULL, "export/", "b"},
        {NULL, NULL, "/report.bin", "b"}, {NULL, NULL, "export/a", NULL}, {NULL, NULL, NULL, "b"},
        {NULL, NULL, "export/a", ""},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        error[0] = 0;
        bool parsed = md_viewer_file_cli_parse(&cli, bad[i][0], bad[i][1], bad[i][2], bad[i][3],
                                               error, sizeof(error));
        MD_CHECK(!parsed && error[0] && !cli.direction && !cli.local);
        if (parsed) fprintf(stderr, "viewer files: CLI case %zu parsed\n", i);
    }
    (void)local;
}

/* metadesk-client --send-file / --receive-file over the real stream: the
 * same state machine, receipt verification and no-replace save, with the
 * outcome mapped to the process exit code. */
static void vf_cli(ViewerFileLoop *l, MdSession *session, const char *local, const char *drop,
                   const char *upload, const uint8_t *original) {
    MdViewerFileCli cli;
    char error[1024], path[MD_POLICY_PATH_MAX], saved[MD_POLICY_PATH_MAX], handle[33];
    vf_cli_parse(upload, local);
    (void)session;

    /* Upload: verified, exit 0. */
    vf_reset_bucket(l);
    MD_CHECK(md_viewer_file_cli_parse(&cli, upload, "drop/cli.bin", NULL, NULL, error, sizeof(error)));
    MD_CHECK(md_viewer_file_cli_check(&cli, error, sizeof(error)) == MD_VIEWER_FILE_NONE && !error[0]);
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    MD_CHECK(md_viewer_file_busy(&l->file));
    vf_run(l, 0);
    vf_outcome(l, MD_VIEWER_FILE_DONE, 0);
    fx_join(path, drop, "cli.bin");
    MD_CHECK(fx_same(path, original, VF_BYTES) && vf_host_idle(l));
    /* Again: the host already has the name, exit 3. */
    vf_reset_bucket(l);
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    vf_run(l, 0);
    vf_outcome(l, MD_VIEWER_FILE_EXISTS, 3);
    vf_status_has(l, "The host already has \"cli.bin\"", "\"cli (1).bin\"");
    for (int i = 0; i < 2; ++i) vf_step(l);
    MD_CHECK(fx_same(path, original, VF_BYTES) && !unlink(path) && vf_host_idle(l));
    /* Not granted: refused before anything is sent, exit 4. */
    unsigned sent = l->sent;
    md_viewer_file_cli_start(&l->file, &cli, MD_FEATURE_FILES_READ, l->now);
    vf_outcome(l, MD_VIEWER_FILE_REFUSED, 4);
    vf_status(l, "The host did not grant files-write to this viewer");
    MD_CHECK(l->sent == sent && !md_viewer_file_active(&l->file));
    /* Receipt mismatch: exit 5. The host published what it received. */
    vf_reset_bucket(l);
    md_viewer_file_cli_free(&cli);
    MD_CHECK(md_viewer_file_cli_parse(&cli, upload, "drop/cli-tampered.bin", NULL, NULL, error, sizeof(error)));
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    l->tamper = true;
    vf_run(l, 0);
    vf_outcome(l, MD_VIEWER_FILE_INVALID, 5);
    fx_join(path, drop, "cli-tampered.bin");
    MD_CHECK(!l->tamper && !unlink(path));
    for (int i = 0; i < 2; ++i) vf_step(l);
    MD_CHECK(vf_host_idle(l));
    md_viewer_file_cli_free(&cli);
    /* Unreadable upload: refused before connecting and on the session, exit 6. */
    MD_CHECK(md_viewer_file_cli_parse(&cli, local, "drop/dir.bin", NULL, NULL, error, sizeof(error)));
    MD_CHECK(md_viewer_file_cli_check(&cli, error, sizeof(error)) == MD_VIEWER_FILE_LOCAL_IO &&
             strstr(error, "at most 64 MiB"));
    sent = l->sent;
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    vf_outcome(l, MD_VIEWER_FILE_LOCAL_IO, 6);
    MD_CHECK(l->sent == sent);
    md_viewer_file_cli_free(&cli);

    /* Download: verified and saved, exit 0. */
    vf_reset_bucket(l);
    fx_join(saved, local, "cli-saved.bin");
    MD_CHECK(md_viewer_file_cli_parse(&cli, NULL, NULL, "export/report.bin", saved, error, sizeof(error)));
    MD_CHECK(md_viewer_file_cli_check(&cli, error, sizeof(error)) == MD_VIEWER_FILE_NONE);
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    MD_CHECK(md_viewer_file_busy(&l->file));
    vf_run(l, 0);
    vf_outcome(l, MD_VIEWER_FILE_DONE, 0);
    vf_status(l, "File saved");
    MD_CHECK(fx_same(saved, original, VF_BYTES) && vf_host_idle(l));
    /* The destination now exists: refused up front, before connecting and
     * again on the session before START, exit 3. */
    MD_CHECK(md_viewer_file_cli_check(&cli, error, sizeof(error)) == MD_VIEWER_FILE_EXISTS &&
             strstr(error, "\"cli-saved.bin\" already exists. metadesk never overwrites files") &&
             strstr(error, "\"cli-saved (1).bin\""));
    sent = l->sent;
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    vf_outcome(l, MD_VIEWER_FILE_EXISTS, 3);
    vf_status_has(l, "\"cli-saved.bin\" already exists", "\"cli-saved (1).bin\"");
    MD_CHECK(l->sent == sent && !md_viewer_file_busy(&l->file) && vf_host_idle(l));
    MD_CHECK(fx_same(saved, original, VF_BYTES) && !unlink(saved));
    /* Not granted: exit 4. */
    md_viewer_file_cli_start(&l->file, &cli, MD_FEATURE_FILES_WRITE, l->now);
    vf_outcome(l, MD_VIEWER_FILE_REFUSED, 4);
    vf_status(l, "The host did not grant files-read to this viewer");
    MD_CHECK(l->sent == sent);
    /* Receipt mismatch: nothing saved, exit 5. */
    vf_reset_bucket(l);
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    l->tamper = true;
    vf_run(l, 0);
    vf_outcome(l, MD_VIEWER_FILE_INVALID, 5);
    MD_CHECK(!l->tamper && access(saved, F_OK) == -1 && vf_host_idle(l));
    /* A stall times out on the injected clock and cancels the host, exit 7. */
    vf_reset_bucket(l);
    md_viewer_file_cli_start(&l->file, &cli, l->grants, l->now);
    vf_step(l);
    MD_CHECK(md_viewer_file_busy(&l->file));
    vf_handle(l, handle);
    l->now = l->file.deadline;
    md_viewer_file_pump(&l->file, true, l->now);
    vf_outcome(l, MD_VIEWER_FILE_CANCELLED, 7);
    vf_settle(l, HOST_FILE_READ, handle);
    MD_CHECK(access(saved, F_OK) == -1 && vf_host_idle(l));
    md_viewer_file_cli_free(&cli);
    MD_CHECK(md_viewer_file_exit_code(MD_VIEWER_FILE_NONE) == 7 &&
             md_viewer_file_exit_code(MD_VIEWER_FILE_UNCONFIRMED) == 8);
}

static cJSON *vf_read_status(MdHostAccess *access) {
    cJSON *snapshot = cJSON_CreateObject(), *row;
    access->feature_snapshot(access->feature_data, snapshot);
    cJSON_ArrayForEach(row, cJSON_GetObjectItemCaseSensitive(snapshot, "feature_status"))
        if (!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row, "feature")), "files-read"))
            break;
    cJSON *status = cJSON_Duplicate(row, true);
    cJSON_Delete(snapshot);
    return status;
}

static void vf_root_and_stop(ViewerFileLoop *l, MdHostAccess *mgmt, const char *upload,
                             const char *dest, const char *export_path) {
    vf_drop(l, upload, -1);
    md_viewer_file_send(&l->file, "export", "forbidden.bin", l->grants, l->now);
    vf_run(l, 0);
    vf_status(l, "The host root is not writable");
    vf_outcome(l, MD_VIEWER_FILE_REFUSED, 4);

    md_viewer_file_receive(&l->file, "export", "missing.bin", l->grants);
    vf_choose(l, MD_FILE_OK, dest);
    vf_run(l, 0);
    vf_status(l, "Host refused or stopped the file transfer (not_found)");
    vf_outcome(l, MD_VIEWER_FILE_REFUSED, 4);
    MD_CHECK(access(dest, F_OK) == -1 && vf_host_idle(l));

    vf_reset_bucket(l);
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, dest);
    vf_run(l, MD_FEATURE_DATA_MAX); /* stop a receive after data, before completion */
    MD_CHECK(md_viewer_file_busy(&l->file) && l->file.progress >= MD_FEATURE_DATA_MAX);
    cJSON *status = vf_read_status(mgmt);
    cJSON *operation = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(status, "operations"), 0);
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(operation, "operation_id"));
    MD_CHECK(id && !mgmt->feature_stop(mgmt->feature_data, MD_FEATURE_FILES_READ, strtoull(id, NULL, 10)));
    cJSON_Delete(status);
    vf_run(l, 0);
    vf_status(l, "File transfer stopped by the host owner");
    vf_outcome(l, MD_VIEWER_FILE_CANCELLED, 7);
    MD_CHECK(access(dest, F_OK) == -1 && vf_host_idle(l));

#ifndef _WIN32
    char moved[MD_POLICY_PATH_MAX + 8];
    snprintf(moved, sizeof(moved), "%s-moved", export_path);
    MD_CHECK(rename(export_path, moved) == 0);
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, dest);
    vf_run(l, 0);
    vf_status(l, "Host refused or stopped the file transfer (unavailable)");
    status = vf_read_status(mgmt);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(status, "state")), "failed"));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(status, "armed")));
    cJSON *root = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(status, "unavailable_roots"), 0);
    MD_CHECK(cJSON_IsString(root) && !strcmp(root->valuestring, "export"));
    cJSON_Delete(status);
    MD_CHECK(access(dest, F_OK) == -1 && vf_host_idle(l));
    MD_CHECK(rename(moved, export_path) == 0);
    vf_reset_bucket(l);
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, dest);
    vf_run(l, 0);
    vf_outcome(l, MD_VIEWER_FILE_DONE, 0);
    status = vf_read_status(mgmt);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(status, "state")), "ready"));
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(status, "armed")));
    MD_CHECK(!cJSON_GetObjectItemCaseSensitive(status, "unavailable_roots"));
    cJSON_Delete(status);
    MD_CHECK(!unlink(dest) && vf_host_idle(l));
#else
    (void)export_path;
#endif

    /* A write-only viewer must not be able to enumerate export IDs. */
    l->host->session->features = l->grants = MD_FEATURE_FILES_WRITE;
    host_file_binding_project(l->host->file_binding, l->grants, MD_CAP_VIDEO);
    const char *targets[] = {"export", "unknown"};
    for (size_t i = 0; i < sizeof(targets) / sizeof(*targets); ++i) {
        vf_drop(l, upload, -1);
        md_viewer_file_send(&l->file, targets[i], "forbidden.bin", l->grants, l->now);
        vf_run(l, 0);
        vf_status(l, "The host root is not writable");
        vf_outcome(l, MD_VIEWER_FILE_REFUSED, 4);
    }
}

static void test_viewer_files_loopback(void) {
    char dir[MD_POLICY_PATH_MAX], path[MD_POLICY_PATH_MAX];
    char local[MD_POLICY_PATH_MAX], drop[MD_POLICY_PATH_MAX], saved[MD_POLICY_PATH_MAX];
    char upload[MD_POLICY_PATH_MAX], handle[33];
    fx_tempdir(dir, "viewer-files");
    MdCapabilityPolicy policy = {.enabled = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE,
        .read_count = 1, .write_count = 1, .read_roots = {{.id = "export"}}, .write_roots = {{.id = "drop"}}};
    fx_join(policy.read_roots[0].path, dir, "export");
    fx_join(policy.write_roots[0].path, dir, "drop");
    memcpy(drop, policy.write_roots[0].path, sizeof(drop));
    fx_join(local, dir, "local");
    fx_mkdir(policy.read_roots[0].path);
    fx_mkdir(drop);
    fx_mkdir(local);
    uint8_t *original = malloc(VF_BYTES);
    if (!original) abort();
    for (size_t i = 0; i < VF_BYTES; ++i) original[i] = (uint8_t)(i * 131u + (i >> 8));
    fx_join(path, dir, "export/report.bin");
    fx_write(path, original, VF_BYTES);
    fx_join(upload, local, "upload.bin");
    fx_write(upload, original, VF_BYTES);
    HostInstanceLock lock;
    fx_lock(&lock, dir);
    HostServices services;
    if (!host_services_init(&services, &policy)) abort();
    host_services_start_files(&services, &lock);
    MD_CHECK(host_files_viewer_ready(host_services_files(&services), true) == policy.enabled);

    Pair p = pair();
    MdSession session;
    MdSessionAccept acc = reserve_features(&session, MD_CAP_VIDEO, policy.enabled);
    send_proof(p, &acc);
    if (md_stream_accept_binding(p.host, &session)) abort();
    ack_features(p, MD_CAP_VIDEO, policy.enabled);
    HostCtx host = {.session = &session, .client = p.host, .services = &services,
        .pending_client_pk = "authenticated-client"};
    if (pthread_mutex_init(&host.client_mu, NULL) || pthread_cond_init(&host.writer.ready, NULL)) abort();
    host.writer.feature = (MdSendQueue){.slots = host.writer.feature_slots, .capacity = MD_FEATURE_QUEUE_SLOTS};
    host.writer.started = true;
    ViewerFileLoop *l = calloc(1, sizeof(*l));
    if (!l) abort();
    *l = (ViewerFileLoop){.p = p, .host = &host, .grants = policy.enabled, .bound = policy.enabled,
        .now = md_monotonic_ns(), .linked = true};
    md_viewer_file_init(&l->file, (MdViewerFileWire){l, vf_start, vf_send, vf_retire,
        vf_pick, vf_pick_poll, vf_pick_destroy, vf_cancelled, vf_pick_open, vf_open_source});
    MD_CHECK(!l->file.chooser_unavailable);

    /* Drop admission: over-cap and ungranted sources are closed, not held. */
    vf_drop(l, upload, (int64_t)MD_VIEWER_FILE_MAX + 1);
    MD_CHECK(l->closes == 1 && !md_viewer_file_active(&l->file));
    l->grants = MD_FEATURE_FILES_READ;
    vf_drop(l, upload, -1);
    MD_CHECK(l->closes == 2 && !md_viewer_file_active(&l->file));
    l->grants = l->bound;

    /* Upload: CREDIT → DATA at exact offsets → auto-commit → verified receipt. */
    vf_reset_bucket(l);
    vf_drop(l, upload, -1);
    MD_CHECK(md_viewer_file_active(&l->file) && !md_viewer_file_busy(&l->file) &&
             !strcmp(l->file.source_name, "upload.bin") && l->file.size == VF_BYTES && !l->sent);
    md_viewer_file_send(&l->file, "drop", "in/../sent.bin", l->grants, l->now);
    vf_run(l, 0);
    vf_status(l, "Host refused or stopped the file transfer (invalid_args)"); /* traversal */
    vf_outcome(l, MD_VIEWER_FILE_REFUSED, 4);
    MD_CHECK(l->closes == 3 && vf_entries(drop) == 0);
    vf_drop(l, upload, -1);
    md_viewer_file_send(&l->file, "drop", "sent.bin", l->grants, l->now);
    MD_CHECK(l->starts == 2 && md_viewer_file_busy(&l->file));
    vf_run(l, 0);
    vf_status(l, "File sent and verified");
    vf_outcome(l, MD_VIEWER_FILE_DONE, 0);
    fx_join(path, drop, "sent.bin");
    MD_CHECK(fx_same(path, original, VF_BYTES) && vf_entries(drop) == 1 && l->closes == 4);
    MD_CHECK(vf_host_idle(l));

    /* The same host name again: the host never replaces, and says so. */
    vf_reset_bucket(l);
    vf_drop(l, upload, -1);
    md_viewer_file_send(&l->file, "drop", "sent.bin", l->grants, l->now);
    vf_run(l, 0);
    vf_status_has(l, "The host already has \"sent.bin\". metadesk never overwrites files",
                  "such as \"sent (1).bin\"");
    vf_outcome(l, MD_VIEWER_FILE_EXISTS, 3);
    MD_CHECK(fx_same(path, original, VF_BYTES) && vf_entries(drop) == 1 && l->closes == 5);
    for (int i = 0; i < 2; ++i) vf_step(l);
    MD_CHECK(vf_host_idle(l));

    /* The preceding upload used legacy credit. Exercise multi-frame grants
     * for the rest of the uploads, including cancellation and revocation. */
    l->host->file_credit_window = true;
    /* Send file…: the open picker prepares the upload exactly like a drop. */
    vf_reset_bucket(l);
    unsigned before = l->sent, closes = l->closes;
    md_viewer_file_choose(&l->file, l->grants);
    MD_CHECK(l->open_picks == 1 && l->pick_open && md_viewer_file_busy(&l->file) && l->sent == before);
    vf_status(l, "Choose a file to send");
    for (int i = 0; i < 3; ++i) vf_step(l); /* chooser still open: nothing opened or sent */
    MD_CHECK(l->pick_open && l->opens == 0 && l->sent == before);
    vf_choose(l, MD_FILE_OK, upload);
    vf_step(l);
    MD_CHECK(!l->pick_open && l->opens == 1 && !md_viewer_file_busy(&l->file) &&
             md_viewer_file_active(&l->file) && !strcmp(l->file.source_name, "upload.bin") &&
             l->file.size == VF_BYTES && l->sent == before);
    vf_status(l, "Choose the host write root and destination, then Send");
    md_viewer_file_send(&l->file, "drop", "picked.bin", l->grants, l->now);
    vf_run(l, 0);
    vf_status(l, "File sent and verified");
    fx_join(path, drop, "picked.bin");
    MD_CHECK(fx_same(path, original, VF_BYTES) && l->closes == closes + 1 && !unlink(path));
    MD_CHECK(vf_host_idle(l));

    /* Chooser cancelled, unavailable, an unreadable choice, a disconnect or
     * a revoked grant while choosing: nothing reaches the host. */
    before = l->sent;
    md_viewer_file_choose(&l->file, l->grants);
    vf_choose(l, MD_FILE_CANCELLED, NULL);
    vf_step(l);
    vf_status(l, "No file chosen");
    MD_CHECK(!md_viewer_file_active(&l->file) && !l->pick_open);
    l->pick_refuse = true;
    md_viewer_file_choose(&l->file, l->grants);
    vf_status(l, "File chooser unavailable; type the local file path under Local file, or drop the file");
    l->pick_refuse = false;
    MD_CHECK(l->file.chooser_unavailable); /* sticky: the typed paths now lead */
    md_viewer_file_choose(&l->file, l->grants);
    vf_choose(l, MD_FILE_UNAVAILABLE, NULL);
    vf_step(l);
    vf_status(l, "File chooser unavailable; type the local file path under Local file, or drop the file");
    md_viewer_file_choose(&l->file, l->grants);
    vf_choose(l, MD_FILE_OK, local); /* a directory */
    vf_step(l);
    vf_status(l, "Cannot read this file or it exceeds 64 MiB");
    MD_CHECK(!md_viewer_file_active(&l->file) && l->opens == 2);
    md_viewer_file_choose(&l->file, l->grants);
    l->linked = false;
    vf_step(l);
    vf_status(l, "File selection cancelled");
    l->linked = true;
    md_viewer_file_choose(&l->file, l->grants);
    md_viewer_file_grants(&l->file, MD_FEATURE_FILES_READ);
    vf_status(l, "File grant removed");
    md_viewer_file_choose(&l->file, MD_FEATURE_FILES_READ); /* ungranted: no chooser */
    MD_CHECK(!l->pick_open && l->open_picks == 6 && l->sent == before && vf_host_idle(l));

    /* Receive: the Save As picker opens first; cancelling it sends nothing. */
    unsigned sent = l->sent;
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    MD_CHECK(l->picks == 1 && l->pick_open && !strcmp(l->pick_name, "report.bin") &&
             l->sent == sent && md_viewer_file_busy(&l->file));
    for (int i = 0; i < 3; ++i) vf_step(l); /* picker still open: no START */
    MD_CHECK(l->sent == sent && l->pick_open);
    vf_choose(l, MD_FILE_CANCELLED, NULL);
    vf_step(l);
    vf_status(l, "File receive cancelled");
    MD_CHECK(l->sent == sent && !l->pick_open && !md_viewer_file_busy(&l->file) && vf_host_idle(l));

    /* Disconnect, quit or a revoked grant while picking also sends nothing. */
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    l->linked = false;
    vf_step(l);
    vf_status(l, "File receive cancelled");
    l->linked = true;
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    md_viewer_file_grants(&l->file, MD_FEATURE_FILES_WRITE);
    vf_status(l, "File grant removed");
    MD_CHECK(l->sent == sent && !l->pick_open && l->picks == 3);

    /* Download into the chosen destination: staged, verified, no-replace publish. */
    vf_reset_bucket(l);
    fx_join(saved, local, "saved.bin");
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, saved);
    vf_step(l);
    MD_CHECK(l->sent > sent && !l->pick_open && access(saved, F_OK) == -1);
    vf_run(l, 0);
    vf_status(l, "File saved");
    MD_CHECK(fx_same(saved, original, VF_BYTES) && vf_entries(local) == 2 && vf_host_idle(l));

    /* An existing destination (Replace chosen in the dialog) is refused
     * before the host is asked for any byte, and explained. */
    vf_reset_bucket(l);
    sent = l->sent;
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, upload);
    vf_step(l);
    vf_status_has(l, "\"upload.bin\" already exists. metadesk never overwrites files, even if you chose Replace",
                  "such as \"upload (1).bin\"");
    vf_outcome(l, MD_VIEWER_FILE_EXISTS, 3);
    MD_CHECK(l->sent == sent && !md_viewer_file_busy(&l->file) && vf_host_idle(l));
    MD_CHECK(fx_same(upload, original, VF_BYTES) && vf_entries(local) == 2);

    /* A name created during the transfer is still never replaced. */
    vf_reset_bucket(l);
    fx_join(saved, local, "race.bin");
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, saved);
    vf_step(l);
    MD_CHECK(l->sent > sent && md_viewer_file_busy(&l->file));
    fx_write(saved, (const uint8_t *)"old", 3);
    vf_run(l, 0);
    vf_status_has(l, "\"race.bin\" already exists. metadesk never overwrites files", "\"race (1).bin\"");
    vf_outcome(l, MD_VIEWER_FILE_EXISTS, 3);
    MD_CHECK(fx_same(saved, (const uint8_t *)"old", 3) && vf_entries(local) == 3 && !unlink(saved));

    /* Receipt mismatch: download discards its stage; upload reports failure. */
    vf_reset_bucket(l);
    fx_join(saved, local, "tampered.bin");
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, saved);
    l->tamper = true;
    vf_step(l);
    vf_run(l, 0);
    vf_status(l, "Download failed verification (length or SHA-256 mismatch); nothing was saved");
    vf_outcome(l, MD_VIEWER_FILE_INVALID, 5);
    MD_CHECK(!l->tamper && access(saved, F_OK) == -1 && vf_entries(local) == 2);
    vf_reset_bucket(l);
    vf_drop(l, upload, -1);
    md_viewer_file_send(&l->file, "drop", "tampered.bin", l->grants, l->now);
    l->tamper = true;
    vf_run(l, 0);
    vf_status(l, "Upload failed verification: the host's length or SHA-256 receipt does not match the bytes sent");
    vf_outcome(l, MD_VIEWER_FILE_INVALID, 5);
    MD_CHECK(!l->tamper);
    fx_join(path, drop, "tampered.bin");
    MD_CHECK(!unlink(path));
    for (int i = 0; i < 2; ++i) vf_step(l); /* the CANCEL after completion is dropped by the host */
    MD_CHECK(vf_host_idle(l));

    /* Cancel mid-upload: the host removes staging and publishes nothing. */
    vf_reset_bucket(l);
    vf_drop(l, upload, -1);
    md_viewer_file_send(&l->file, "drop", "cancel.bin", l->grants, l->now);
    vf_run(l, 1);
    MD_CHECK(vf_transfer_offset(l) > 0 && vf_transfer_offset(l) < VF_BYTES && vf_entries(drop) == 2);
    vf_handle(l, handle);
    md_viewer_file_clear(&l->file, "File transfer cancelled", true);
    vf_settle(l, HOST_FILE_WRITE, handle);
    fx_join(path, drop, "cancel.bin");
    MD_CHECK(access(path, F_OK) == -1 && vf_entries(drop) == 1 && vf_host_idle(l));

    /* Cancel mid-download: nothing is written at the chosen destination. */
    vf_reset_bucket(l);
    fx_join(saved, local, "cancelled.bin");
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, saved);
    vf_step(l);
    vf_run(l, 1);
    MD_CHECK(vf_transfer_offset(l) > 0 && vf_transfer_offset(l) < VF_BYTES);
    vf_handle(l, handle);
    md_viewer_file_clear(&l->file, "File transfer cancelled", true);
    vf_settle(l, HOST_FILE_READ, handle);
    MD_CHECK(access(saved, F_OK) == -1 && vf_entries(local) == 2 && vf_host_idle(l));

    /* Revoke mid-upload: both sides drop the operation and staging. */
    vf_reset_bucket(l);
    vf_drop(l, upload, -1);
    md_viewer_file_send(&l->file, "drop", "revoked.bin", l->grants, l->now);
    vf_run(l, 1);
    MD_CHECK(vf_transfer_offset(l) > 0 && vf_transfer_offset(l) < VF_BYTES);
    vf_handle(l, handle);
    session.features &= ~MD_FEATURE_FILES_WRITE;
    l->grants = session.features;
    md_viewer_file_grants(&l->file, l->grants);
    vf_status(l, "File grant removed");
    host_file_pump(&host);
    vf_settle(l, HOST_FILE_WRITE, handle);
    fx_join(path, drop, "revoked.bin");
    MD_CHECK(access(path, F_OK) == -1 && vf_entries(drop) == 1 && vf_host_idle(l));
    session.features = l->grants = l->bound;

    /* Disconnect mid-download: viewer and host teardown leave nothing behind. */
    vf_reset_bucket(l);
    fx_join(saved, local, "disconnected.bin");
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, saved);
    vf_step(l);
    vf_run(l, 1);
    MD_CHECK(vf_transfer_offset(l) > 0 && vf_transfer_offset(l) < VF_BYTES);
    vf_handle(l, handle);
    md_viewer_file_clear(&l->file, NULL, false);  /* client_stop_writer */
    pthread_mutex_lock(&host.client_mu);
    host_clear_features(&host);                   /* host session teardown */
    pthread_mutex_unlock(&host.client_mu);
    md_send_queue_clear(&host.writer.feature);
    host.writer.feature = (MdSendQueue){.slots = host.writer.feature_slots, .capacity = MD_FEATURE_QUEUE_SLOTS};
    md_feature_operations_clear(&l->ops);
    vf_settle(l, HOST_FILE_READ, handle);
    MD_CHECK(access(saved, F_OK) == -1 && vf_entries(local) == 2 && vf_host_idle(l));

    /* A link lost at the publish point leaves the verified bytes unpublished. */
    vf_reset_bucket(l);
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, saved);
    vf_step(l);
    vf_run(l, VF_BYTES);
    MD_CHECK(l->file.progress == VF_BYTES && md_viewer_file_busy(&l->file));
    l->linked = false;
    vf_run(l, 0);
    vf_status(l, "File save cancelled");
    MD_CHECK(access(saved, F_OK) == -1 && vf_entries(local) == 2);
    l->linked = true;

    /* A stalled transfer times out on the injected clock and cancels the host. */
    vf_reset_bucket(l);
    md_viewer_file_receive(&l->file, "export", "report.bin", l->grants);
    vf_choose(l, MD_FILE_OK, saved);
    vf_step(l);
    MD_CHECK(md_viewer_file_busy(&l->file));
    vf_handle(l, handle);
    l->now = l->file.deadline;
    md_viewer_file_pump(&l->file, true, l->now);
    vf_status(l, "File transfer timed out");
    vf_settle(l, HOST_FILE_READ, handle);
    MD_CHECK(access(saved, F_OK) == -1 && vf_host_idle(l));

    vf_typed(l, local, drop, upload, original);
    vf_cli(l, &session, local, drop, upload, original);

    MdHostAccess mgmt;
    MD_CHECK(!md_host_access_init(&mgmt));
    host_services_bind_status(&services, &mgmt);
    host_services_status_arm(&services, MD_FEATURE_FILES_READ);
    services.stream_data = &host;
    services.stream_stop = host_stop_stream_feature;
    fx_join(saved, local, "root-stop.bin");
    vf_root_and_stop(l, &mgmt, upload, saved, policy.read_roots[0].path);

    md_viewer_file_clear(&l->file, NULL, false);
    md_feature_operations_clear(&l->ops);
    host_clear_features(&host);
    md_send_queue_clear(&host.writer.feature);
    pthread_cond_destroy(&host.writer.ready);
    pthread_mutex_destroy(&host.client_mu);
    destroy_pair(p);
    host_services_destroy(&services);
    md_host_access_destroy(&mgmt);
    fx_unlock(&lock, dir);
    fx_join(path, drop, "sent.bin"); unlink(path);
    fx_join(path, local, "saved.bin"); unlink(path);
    fx_join(path, dir, "export/report.bin"); unlink(path);
    unlink(upload);
    MD_CHECK(!rmdir(drop) && !rmdir(local) && !rmdir(policy.read_roots[0].path) && !rmdir(dir));
    free(original);
    free(l);
}
