/* Real TCP session framing and host dispatch, fake native clipboard.
 * Drive the real feature queue explicitly so every transition is causal. */
#include "../src/client/clipboard_files.h"

void host_clipboard_test_wait(HostFiles *, const HostOperationOwner *, HostFileDirection);

typedef struct {
    MdClipboardFiles files;
    uint64_t revision;
    unsigned writes;
    bool over_cap;
} FakeClipboard;

static int fake_clip_revision(void *data, uint64_t *revision) {
    *revision = ((FakeClipboard *)data)->revision;
    return 0;
}
static int fake_clip_text_read(void *data, char **text, size_t *size) {
    (void)data; (void)text; (void)size;
    return 1;
}
static int fake_clip_text_write(void *data, const uint8_t *text, size_t size) {
    (void)data; (void)text; (void)size;
    return 0;
}
static MdClipboardFilesResult fake_clip_copy(MdClipboardFiles *out, const MdClipboardFiles *files) {
    for (size_t i = 0; i < files->count; ++i) {
        char *path = strdup(files->paths[i]);
        if (!path) return MD_CLIPBOARD_FILES_ERROR;
        out->paths[out->count++] = path;
    }
    return out->count ? MD_CLIPBOARD_FILES_OK : MD_CLIPBOARD_FILES_EMPTY;
}
static MdClipboardFilesResult fake_clip_read(void *data, MdClipboardFiles *out) {
    FakeClipboard *f = data;
    return f->over_cap ? MD_CLIPBOARD_FILES_TOO_MANY : fake_clip_copy(out, &f->files);
}
static MdClipboardFilesResult fake_clip_write(void *data, const MdClipboardFiles *files) {
    FakeClipboard *f = data;
    md_clipboard_files_clear(&f->files);
    ++f->revision;
    ++f->writes;
    return fake_clip_copy(&f->files, files);
}
static const MdClipboardBackend fake_clip_backend = {fake_clip_revision, fake_clip_text_read,
    fake_clip_text_write, fake_clip_read, fake_clip_write};

typedef struct {
    Pair p;
    HostCtx *host;
    ClientClipboardFiles *viewer;
    MdClipboard *clipboard;
    MdFeatureOperations ops;
    uint32_t grants, bound;
    uint64_t id, now;
    bool old_host, saw_write_commit;
} ClipboardLoop;

static void clipboard_loop_host_frame(ClipboardLoop *l, const MdFeatureFrame *f) {
    uint8_t wire[MD_FEATURE_PAYLOAD_MAX];
    size_t bytes = md_feature_encode(f, wire, sizeof(wire));
    if (!bytes || md_stream_send(l->p.host, MD_PKT_FEATURE, 0, wire, (uint32_t)bytes)) abort();
    MdPacketHeader hdr;
    uint8_t *body = NULL;
    if (md_stream_recv(l->p.peer, &hdr, &body, 1000) || hdr.type != MD_PKT_FEATURE) abort();
    MdFeatureFrame reply;
    MdFeatureOperation *op;
    cJSON *json;
    MdFeatureAdmission a = md_feature_receive(&l->ops, body, hdr.payload_len, MD_FEATURE_HOST,
        l->bound, l->grants, &reply, &op, &json);
    MD_CHECK(a != MD_FEATURE_CLOSE);
    if (a != MD_FEATURE_CLOSE && a != MD_FEATURE_DROP)
        MD_CHECK(client_clipboard_files_receive(l->viewer, l->clipboard, &reply, a, json, l->now));
    cJSON_Delete(json);
    free(body);
}
static bool clipboard_loop_send(void *data, const MdFeatureFrame *f, MdFeatureSendClass cls) {
    (void)cls;
    ClipboardLoop *l = data;
    if (f->kind == MD_FEATURE_COMMAND) l->saw_write_commit = true;
    if (l->old_host) return true; /* caller delivers an operation-scope refusal after START returns */
    send_file_frame(l->p, l->host, *f);
    return true;
}
static MdFeatureOperation *clipboard_loop_start(void *data, MdWireFeature feature, const cJSON *args) {
    ClipboardLoop *l = data;
    char *json = cJSON_PrintUnformatted(args);
    if (!json) abort();
    MdFeatureFrame f = {.feature = feature, .kind = MD_FEATURE_START, .operation_id = ++l->id,
        .body = (const uint8_t *)json, .body_len = strlen(json)};
    MdFeatureOperation *op;
    if (md_feature_admit(&l->ops, &f, MD_FEATURE_VIEWER, l->bound, l->grants, &op) != MD_FEATURE_DISPATCH)
        abort();
    clipboard_loop_send(l, &f, MD_SEND_ORDERED);
    cJSON_free(json);
    return op;
}
static void clipboard_loop_retire(void *data, uint64_t id, MdWireFeature feature, bool cancel) {
    ClipboardLoop *l = data;
    if (cancel) {
        MdFeatureFrame f = {.feature = feature, .kind = MD_FEATURE_CANCEL, .operation_id = id};
        clipboard_loop_send(l, &f, MD_SEND_TERMINAL);
    }
    for (size_t i = 0; i < MD_FEATURE_ACTIVE_MAX; ++i)
        if (l->ops.active[i].id == id) md_feature_retire(&l->ops.active[i]);
}
static void clipboard_loop_drain(ClipboardLoop *l) {
    HostWriter *w = &l->host->writer;
    MdSendPacket packet;
    uint64_t ready;
    while (md_feature_queue_take(&w->feature, false, &w->files, md_monotonic_ns(), &packet, &ready)) {
        MdFeatureFrame f;
        if (!md_feature_decode(&f, packet.data, packet.len)) abort();
        clipboard_loop_host_frame(l, &f);
        free(packet.data);
    }
}
static void clipboard_loop_step(ClipboardLoop *l) {
    HostFiles *files = host_services_files(l->host->services);
    HostOperationOwner owner = host_file_owner(l->host);
    client_clipboard_files_pump(l->viewer, l->clipboard, l->grants, l->now);
    host_file_pump(l->host);
    host_clipboard_test_wait(files, &owner, HOST_FILE_READ);
    host_clipboard_test_wait(files, &owner, HOST_FILE_WRITE);
    host_file_pump(l->host);
    clipboard_loop_drain(l);
}
static void fake_local_copy(FakeClipboard *c, const char *first, const char *second) {
    md_clipboard_files_clear(&c->files);
    if (first) c->files.paths[c->files.count++] = strdup(first);
    if (second) c->files.paths[c->files.count++] = strdup(second);
    ++c->revision;
}
static void clipboard_fixture_file(const char *path, const char *body) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0 || write(fd, body, strlen(body)) != (ssize_t)strlen(body) || close(fd)) abort();
}
static void clipboard_assert_file(const char *path, const char *body) {
    char data[80];
    int fd = open(path, O_RDONLY);
    MD_CHECK(fd >= 0);
    if (fd >= 0) {
        ssize_t length = read(fd, data, sizeof(data));
        MD_CHECK(length == (ssize_t)strlen(body) && !memcmp(data, body, strlen(body)));
        close(fd);
    }
}

static void test_clipboard_files_loopback(void) {
    char cwd[MD_POLICY_PATH_MAX], dir[MD_POLICY_PATH_MAX], a_path[MD_POLICY_PATH_MAX];
    char b_path[MD_POLICY_PATH_MAX], upload[MD_POLICY_PATH_MAX], dropped[MD_POLICY_PATH_MAX], lock_path[MD_POLICY_PATH_MAX];
    char revoke_path[MD_POLICY_PATH_MAX], revoke_final[MD_POLICY_PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) abort();
    snprintf(dir, sizeof(dir), "%s/clipboard-loop.XXXXXX", cwd);
    if (!mkdtemp(dir)) abort();
    snprintf(a_path, sizeof(a_path), "%s/a.txt", dir);
    snprintf(b_path, sizeof(b_path), "%s/b.txt", dir);
    snprintf(upload, sizeof(upload), "%s/up.txt", dir);
    snprintf(dropped, sizeof(dropped), "%s/drop/up.txt", dir);
    snprintf(lock_path, sizeof(lock_path), "%s/instance.lock", dir);
    clipboard_fixture_file(a_path, "host alpha");
    clipboard_fixture_file(b_path, "");
    clipboard_fixture_file(upload, "viewer upload");
    snprintf(revoke_path, sizeof(revoke_path), "%s/revoke.txt", dir);
    snprintf(revoke_final, sizeof(revoke_final), "%s/drop/revoke.txt", dir);
    clipboard_fixture_file(revoke_path, "do not publish");
    MdCapabilityPolicy policy = {.enabled = MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE,
        .write_count = 1, .write_roots = {{.id = "drop"}}};
    snprintf(policy.write_roots[0].path, MD_POLICY_PATH_MAX, "%s/drop", dir);
    if (mkdir(policy.write_roots[0].path, 0700)) abort();
    HostInstanceLock lock = {.dir_fd = open(dir, O_RDONLY|O_DIRECTORY),
        .fd = open(lock_path, O_CREAT|O_EXCL|O_RDWR, 0600)};
    if (lock.fd < 0 || lock.dir_fd < 0 || flock(lock.fd, LOCK_EX | LOCK_NB)) abort();
    HostServices services;
    if (!host_services_init(&services, &policy)) abort();
    host_services_start_files(&services, &lock);
    MD_CHECK(host_files_ready(host_services_files(&services)) == MD_FEATURE_FILES_WRITE);
    MD_CHECK(host_files_viewer_ready(host_services_files(&services), true) == policy.enabled);

    Pair p = pair();
    MdSession session;
    MdSessionAccept acc = reserve_features(&session, MD_CAP_CLIPBOARD, policy.enabled);
    send_proof(p, &acc);
    if (md_stream_accept_binding(p.host, &session)) abort();
    ack_features(p, MD_CAP_CLIPBOARD, policy.enabled);
    FakeClipboard host_clip = {0}, peer_clip = {0};
    HostCtx host = {.session = &session, .client = p.host, .services = &services,
        .pending_client_pk = "authenticated-client"};
    host.clipboard = md_clipboard_create_with_backend(MD_CAP_CLIPBOARD, MD_CLIPBOARD_BOTH,
        &fake_clip_backend, &host_clip);
    if (pthread_mutex_init(&host.client_mu, NULL) || pthread_cond_init(&host.writer.ready, NULL)) abort();
    host.writer.feature = (MdSendQueue){.slots = host.writer.feature_slots, .capacity = MD_FEATURE_QUEUE_SLOTS};
    host.writer.started = true;
    md_feature_file_bucket_init(&host.writer.files, md_monotonic_ns());
    ClipboardLoop loop = {.p = p, .host = &host, .grants = policy.enabled, .bound = policy.enabled,
        .now = md_monotonic_ns()};
    loop.clipboard = md_clipboard_create_with_backend(MD_CAP_CLIPBOARD, MD_CLIPBOARD_BOTH,
        &fake_clip_backend, &peer_clip);
    ClientClipboardWire wire = {&loop, clipboard_loop_start, clipboard_loop_send, clipboard_loop_retire};
    loop.viewer = client_clipboard_files_create(wire);
    if (!host.clipboard || !loop.clipboard || !loop.viewer) abort();

    fake_local_copy(&host_clip, a_path, NULL);
    clipboard_loop_step(&loop); /* first offer announced */
    clipboard_loop_step(&loop); /* open STATE creates staging, before CREDIT/DATA */
    MD_CHECK(client_clipboard_files_busy(loop.viewer) && !peer_clip.writes);
    fake_local_copy(&host_clip, a_path, b_path);
    for (int i = 0; i < 32 && !peer_clip.writes; ++i) clipboard_loop_step(&loop);
    MD_CHECK(peer_clip.writes == 1 && peer_clip.files.count == 2);
    if (peer_clip.files.count != 2) abort();
    clipboard_assert_file(peer_clip.files.paths[0], "host alpha");
    clipboard_assert_file(peer_clip.files.paths[1], "");
    char *spool_file = strdup(peer_clip.files.paths[0]);
    char *spool_dir = strdup(spool_file);
    *strrchr(spool_dir, '/') = 0;
    *strrchr(spool_dir, '/') = 0;
    struct stat st;
    MD_CHECK(!stat(spool_dir, &st) && (st.st_mode & 0777) == 0700);

    fake_local_copy(&peer_clip, upload, NULL);
    for (int i = 0; i < 32 && !host_clip.writes; ++i) clipboard_loop_step(&loop);
    MD_CHECK(loop.saw_write_commit && host_clip.writes == 1 && host_clip.files.count == 1);
    if (host_clip.files.count) MD_CHECK(!strcmp(host_clip.files.paths[0], dropped));
    clipboard_assert_file(dropped, "viewer upload");
    MD_CHECK(access(spool_file, F_OK) && access(spool_dir, F_OK));
    free(spool_file); free(spool_dir);

    host_clip.over_cap = true;
    ++host_clip.revision;
    for (int i = 0; i < 3; ++i) clipboard_loop_step(&loop);
    const char *notice = client_clipboard_files_notice(loop.viewer);
    MD_CHECK(notice && strstr(notice, "exceeds"));
    host_clip.over_cap = false;
    loop.grants = MD_FEATURE_FILES_READ;
    fake_local_copy(&peer_clip, upload, NULL);
    clipboard_loop_step(&loop);
    notice = client_clipboard_files_notice(loop.viewer);
    MD_CHECK(notice && strstr(notice, "not granted"));

    loop.grants = loop.bound;
    fake_local_copy(&peer_clip, revoke_path, NULL);
    clipboard_loop_step(&loop); /* upload offer accepted */
    clipboard_loop_step(&loop); /* staged and credited; no DATA sent yet */
    MD_CHECK(host.clipboard_files.upload && client_clipboard_files_busy(loop.viewer));
    session.features &= ~MD_FEATURE_FILES_WRITE;
    loop.grants = session.features;
    clipboard_loop_step(&loop);
    MD_CHECK(!host.clipboard_files.upload && !client_clipboard_files_busy(loop.viewer) &&
             access(revoke_final, F_OK) && host_clip.writes == 1);

    fake_local_copy(&host_clip, a_path, NULL);
    for (int i = 0; i < 24 && peer_clip.writes < 2; ++i) clipboard_loop_step(&loop);
    MD_CHECK(peer_clip.writes == 2 && peer_clip.files.count == 1);
    char *cleanup = peer_clip.files.count ? strdup(peer_clip.files.paths[0]) : NULL;
    client_clipboard_files_destroy(loop.viewer);
    MD_CHECK(cleanup && access(cleanup, F_OK));
    free(cleanup);
    host_clear_features(&host);
    md_send_queue_clear(&host.writer.feature);
    md_feature_operations_clear(&loop.ops);

    loop.old_host = true;
    loop.grants = loop.bound;
    loop.viewer = client_clipboard_files_create(wire);
    fake_local_copy(&peer_clip, NULL, NULL);
    client_clipboard_files_pump(loop.viewer, loop.clipboard, loop.grants, loop.now);
    const char refusal[] = "{\"error\":\"invalid_args\"}";
    MdFeatureFrame f = {.kind = MD_FEATURE_STATE, .feature = MD_WIRE_FILES_READ, .operation_id = loop.id,
        .body = (const uint8_t *)refusal, .body_len = sizeof(refusal)-1};
    clipboard_loop_host_frame(&loop, &f);
    uint64_t rejected_id = loop.id;
    client_clipboard_files_pump(loop.viewer, loop.clipboard, loop.grants, loop.now);
    MD_CHECK(loop.id == rejected_id && !client_clipboard_files_notice(loop.viewer) && md_stream_is_connected(p.peer));

    client_clipboard_files_destroy(loop.viewer);
    md_feature_operations_clear(&loop.ops);
    md_clipboard_destroy(loop.clipboard);
    md_clipboard_destroy(host.clipboard);
    md_clipboard_files_clear(&peer_clip.files);
    md_clipboard_files_clear(&host_clip.files);
    pthread_cond_destroy(&host.writer.ready);
    pthread_mutex_destroy(&host.client_mu);
    destroy_pair(p);
    host_services_destroy(&services);
    close(lock.fd); close(lock.dir_fd);
    unlink(dropped); unlink(revoke_path); unlink(upload); unlink(a_path); unlink(b_path); unlink(lock_path);
    MD_CHECK(!rmdir(policy.write_roots[0].path));
    MD_CHECK(!rmdir(dir));
}
