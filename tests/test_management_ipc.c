#include "management_ipc.h"
#include "md_test.h"
#include "../src/host/host_services.h"
#include "../src/host/file_mcp.h"
#include "../src/host/host_files.h"
#include "mcp_context_fixture.h"
#include "md_mcp_fixture.h"
#include "mcp_server.h"
#include <fcntl.h>
#include <inttypes.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
/* Exercise the production dispatcher with the same compile-time probe
 * substitution as the AX adapter fixture. Never contact TCC. */
#include <ApplicationServices/ApplicationServices.h>
static bool fake_screen_recording(void) { return true; }
static Boolean fake_accessibility(void) { return false; }
#define CGPreflightScreenCaptureAccess fake_screen_recording
#define AXIsProcessTrusted fake_accessibility
#include "../src/core/management_ipc.c"
#undef AXIsProcessTrusted
#undef CGPreflightScreenCaptureAccess
#endif
static cJSON *call(const char *path,const char *method) {
    cJSON *j=cJSON_CreateObject();cJSON_AddNumberToObject(j,"v",1);cJSON_AddStringToObject(j,"method",method);
    cJSON *r=md_management_call(path,j);cJSON_Delete(j);return r;
}
static uint32_t files_ready(void *host) { (void)host; return MD_FEATURE_FILES_READ; }
static uint32_t live_files(const char *peer, uint32_t caps, void *data) {
    (void)peer; (void)caps; (void)data; return MD_FEATURE_FILES_READ;
}

static cJSON *stop(const char *path,const char *feature,const char *generation,const char *id) {
    cJSON *j=cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddStringToObject(j,"method","feature.stop");
    cJSON_AddStringToObject(j,"feature",feature);
    if (generation) cJSON_AddStringToObject(j,"generation",generation);
    if (id) cJSON_AddStringToObject(j,"operation_id",id);
    cJSON *r=md_management_call(path,j);
    cJSON_Delete(j);
    MD_CHECK(r);
    return r;
}

/* Run the headless `access features|stop` path in-process and parse stdout. */
static cJSON *features_cli(const char *path,int *rc,int argc,char **argv) {
    char name[]="/tmp/md-features-cli-XXXXXX";
    int fd=mkstemp(name);
    MD_CHECK(fd>=0 && !unlink(name));
    fflush(stdout);
    int saved=dup(STDOUT_FILENO);
    MD_CHECK(saved>=0 && dup2(fd,STDOUT_FILENO)==STDOUT_FILENO);
    *rc=md_management_features_cli(path,argc,argv);
    fflush(stdout);
    MD_CHECK(dup2(saved,STDOUT_FILENO)==STDOUT_FILENO);
    close(saved);
    char text[16384]={0};
    MD_CHECK(lseek(fd,0,SEEK_SET)==0);
    ssize_t n=read(fd,text,sizeof(text)-1);
    close(fd);
    MD_CHECK(n>=0);
    return n>0 ? cJSON_Parse(text) : NULL;
}

static const cJSON *status_row(const cJSON *rows,const char *feature) {
    const cJSON *row;
    cJSON_ArrayForEach(row,rows)
        if (!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row,"feature")),feature))
            return row;
    abort();
}

static const char *op_string(const cJSON *op,const char *key) {
    const char *v=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(op,key));
    return v ? v : "";
}

static const cJSON *feature_row(const cJSON *snapshot,const char *feature) {
    const cJSON *row;
    cJSON_ArrayForEach(row,cJSON_GetObjectItemCaseSensitive(snapshot,"feature_status"))
        if (!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row,"feature")),feature))
            return row;
    abort();
}

/* Table-driven caps formatter: canonical text for every subset, exact size
 * bound for every buffer length, no write past size, refusal of gap bits. */
static void caps_text_test(void) {
    static const char *const names[] = {"video","agent","input","monitor","clipboard"};
    for (uint32_t caps = 0; caps <= MD_HOST_ACCESS_CAPS; ++caps) {
        char expected[64] = "", out[64 + 8];
        for (unsigned i = 0; i < 5; ++i) if (caps & (1u << i)) {
            if (expected[0]) strcat(expected,",");
            strcat(expected,names[i]);
        }
        if (!caps) strcpy(expected,"none");
        size_t need = strlen(expected) + 1;
        for (size_t size = 0; size <= need + 2; ++size) {
            memset(out,'#',sizeof(out));
            bool ok = md_management_caps_text(caps,out,size);
            MD_CHECK(ok == (size >= need));
            if (ok) MD_CHECK(!strcmp(out,expected));
            for (size_t i = size; i < sizeof(out); ++i) MD_CHECK(out[i] == '#');
        }
        uint32_t parsed = 0;
        MD_CHECK(md_nostr_parse_caps(expected,&parsed) == 0 && parsed == caps);
    }
    /* Out-of-vocabulary bits, including a gap right above the table and the
     * sign bit, never format, whatever the buffer size. */
    static const uint32_t bad[] = {1u << 5, 1u << 6, 1u << 31, MD_HOST_ACCESS_CAPS | (1u << 5),
                                   MD_CAP_VIDEO | (1u << 31), UINT32_MAX};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        char out[256];
        memset(out,'#',sizeof(out));
        MD_CHECK(!md_management_caps_text(bad[i],out,sizeof(out)));
    }
}

static cJSON *decide(const char *path,const MdHostAccessSnapshot *state,const char *request_id,
                     double caps,double features,bool vocabulary) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddStringToObject(j,"method","requests.decide");
    cJSON_AddStringToObject(j,"generation",state->generation);
    cJSON_AddNumberToObject(j,"revision",(double)state->revision);
    cJSON_AddStringToObject(j,"request_id",request_id);
    cJSON_AddStringToObject(j,"decision","approve");
    cJSON_AddNumberToObject(j,"caps",caps);
    cJSON_AddBoolToObject(j,"remember",false);
    cJSON_AddNumberToObject(j,"features",features);
    if (vocabulary) MD_CHECK(!md_features_write(j,MD_FEATURE_ALL));
    cJSON *r = md_management_call(path,j);
    cJSON_Delete(j);
    MD_CHECK(r);
    return r;
}

static cJSON *access_set(const char *path,const MdHostAccessSnapshot *state,double caps,double features) {
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"v",1);
    cJSON_AddStringToObject(j,"method","access.set");
    cJSON_AddStringToObject(j,"generation",state->generation);
    cJSON_AddNumberToObject(j,"revision",(double)state->revision);
    cJSON_AddStringToObject(j,"peer","00000000000000000000000000000000000000000000000000000000000000aa");
    cJSON_AddNumberToObject(j,"policy_version",1);
    cJSON_AddNumberToObject(j,"caps",caps);
    cJSON_AddNumberToObject(j,"features",features);
    MD_CHECK(!md_features_write(j,MD_FEATURE_ALL));
    cJSON *r = md_management_call(path,j);
    cJSON_Delete(j);
    MD_CHECK(r);
    return r;
}

static const char *reply_error(const cJSON *r) {
    const char *e = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r,"error"));
    return e ? e : "";
}

/* Masks are subset-checked against the vocabulary, not compared numerically:
 * gap, high and non-integer bits are refused and change no state. */
static void subset_test(const char *path,MdHostAccess *a,const char *request_id) {
    static const double bad_caps[] = {1u << 5, 1u << 6, 2147483648.0, MD_HOST_ACCESS_CAPS | (1u << 5),
                                      MD_CAP_VIDEO | (1u << 7), 4294967296.0, 4294967297.0,
                                      9007199254740991.0, -1, 1.5};
    static const double bad_features[] = {1u << 6, 1u << 7, 2147483648.0, MD_FEATURE_ALL | (1u << 6),
                                          4294967296.0 + MD_FEATURE_SCREENSHOT, -1, 0.5};
    MdHostAccessSnapshot before, after;
    md_host_access_snapshot(a,time(NULL),&before);
    for (size_t i = 0; i < sizeof(bad_caps) / sizeof(*bad_caps); ++i) {
        cJSON *r = decide(path,&before,request_id,bad_caps[i],MD_FEATURE_SCREENSHOT,true);
        MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(r,"ok")) && !strcmp(reply_error(r),"invalid"));
        cJSON_Delete(r);
        r = access_set(path,&before,bad_caps[i],0);
        MD_CHECK(!strcmp(reply_error(r),"invalid"));
        cJSON_Delete(r);
    }
    for (size_t i = 0; i < sizeof(bad_features) / sizeof(*bad_features); ++i) {
        cJSON *r = decide(path,&before,request_id,MD_CAP_VIDEO,bad_features[i],true);
        MD_CHECK(!strcmp(reply_error(r),"invalid"));
        cJSON_Delete(r);
        r = access_set(path,&before,MD_CAP_VIDEO,bad_features[i]);
        MD_CHECK(!strcmp(reply_error(r),"invalid"));
        cJSON_Delete(r);
    }
    /* A well-formed edit gets past the mask check (no relay policy here). */
    cJSON *r = access_set(path,&before,MD_HOST_ACCESS_CAPS,MD_FEATURE_ALL);
    MD_CHECK(!strcmp(reply_error(r),"policy_unavailable"));
    cJSON_Delete(r);
    md_host_access_snapshot(a,time(NULL),&after);
    MD_CHECK(after.revision == before.revision && !strcmp(after.generation,before.generation));
    cJSON *v = call(path,"requests.list");
    const cJSON *pending = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(v,"requests"),0);
    MD_CHECK(pending && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pending,"state")),"pending") &&
             cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(pending,"granted")) == 0);
    cJSON_Delete(v);
}

/* An older host on a real private endpoint: canned access.list replies.
 * Records every method so the test can prove no access.set was sent. */
typedef struct {
    int listener;
    const char *replies[4];
    size_t count;
    char methods[4][32];
} OlderHost;

static void *older_host_serve(void *data) {
    OlderHost *h = data;
    for (size_t i = 0; i < h->count; ++i) {
        int fd = accept(h->listener,NULL,NULL);
        MD_CHECK(fd >= 0);
        char line[4096]; size_t used = 0; char ch = 0;
        while (used + 1 < sizeof(line) && recv(fd,&ch,1,0) == 1 && ch != '\n') line[used++] = ch;
        line[used] = 0;
        cJSON *request = cJSON_Parse(line);
        const char *method = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(request,"method"));
        snprintf(h->methods[i],sizeof(h->methods[i]),"%s",method ? method : "");
        cJSON_Delete(request);
        MD_CHECK(send(fd,h->replies[i],strlen(h->replies[i]),0) == (ssize_t)strlen(h->replies[i]));
        close(fd);
    }
    return NULL;
}

#define OLDER_PEER "00000000000000000000000000000000000000000000000000000000000000aa"
#define OLDER_REPLY(extra) "{\"v\":1,\"ok\":true,\"generation\":\"0123456789abcdef0123456789abcdef\"," \
    "\"revision\":4,\"requests\":[],\"session\":null,\"policy_available\":true,\"policy_version\":3," \
    "\"clients\":[{\"peer\":\"" OLDER_PEER "\",\"caps\":\"video\",\"features\":0," \
    "\"feature_locked\":false,\"review_required\":false}]" extra "}\n"

/* md-lyku: the CLI never edits through a host that cannot enforce the policy
 * ceiling or the feature vocabulary, and a policy-less host refuses cleanly. */
static void grants_cli_test(const char *dir,const char *path) {
    cJSON *v = call(path,"access.list");
    /* The ceiling is the capability policy, not just today's viewer offer. */
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(v,"grantable_features")) ==
             (MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ));
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(v,"supported_features")) ==
             MD_FEATURE_SCREENSHOT);
    cJSON_Delete(v);
    MD_CHECK(md_management_grants_cli(path,MD_GRANTS_SHOW,OLDER_PEER,0,false) == 1);
    MD_CHECK(md_management_grants_cli(path,MD_GRANTS_GRANT,OLDER_PEER,MD_FEATURE_FILES_READ,false) == 1);
    MD_CHECK(md_management_grants_cli(path,MD_GRANTS_GRANT,"AA",MD_FEATURE_FILES_READ,false) == 2);
    MD_CHECK(md_management_grants_cli(path,MD_GRANTS_GRANT,OLDER_PEER,1u << 6,false) == 2);

    char fake[108];
    snprintf(fake,sizeof(fake),"%s/older.sock",dir);
    OlderHost older = {.listener = socket(AF_UNIX,SOCK_STREAM,0), .count = 3, .replies = {
        /* No policy ceiling (predates the check). */
        OLDER_REPLY(",\"features_v1\":[\"screenshot\",\"audio-live\",\"audio-record\","
                    "\"files-read\",\"files-write\",\"shell\"]"),
        /* No feature vocabulary at all (predates features_v1). */
        OLDER_REPLY(",\"grantable_features\":8"),
        /* A different vocabulary than this CLI knows. */
        OLDER_REPLY(",\"grantable_features\":8,\"features_v1\":[\"screenshot\"]"),
    }};
    MD_CHECK(older.listener >= 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path,fake);
    MD_CHECK(!bind(older.listener,(struct sockaddr *)&addr,sizeof(addr)) && !chmod(fake,0600));
    MD_CHECK(!listen(older.listener,4));
    pthread_t thread;
    MD_CHECK(!pthread_create(&thread,NULL,older_host_serve,&older));
    for (size_t i = 0; i < older.count; ++i)
        MD_CHECK(md_management_grants_cli(fake,MD_GRANTS_GRANT,OLDER_PEER,MD_FEATURE_FILES_READ,false) == 1);
    MD_CHECK(!pthread_join(thread,NULL));
    for (size_t i = 0; i < older.count; ++i) MD_CHECK(!strcmp(older.methods[i],"access.list"));
    close(older.listener);
    MD_CHECK(!unlink(fake));
}

static void feature_status_test(const char *path,HostServices *s) {
    const MdMcpHostProviders providers = {.ready=files_ready,.operation=host_services_mcp_operation};
    MdMcpContext *ctx = md_mcp_context_create(&(MdMcpContextConfig){
        .enabled=MD_FEATURE_FILES_READ,.stdio=MD_FEATURE_FILES_READ,.providers=&providers,
        .provider_context=s,.live_features=live_files,
    });
    MD_CHECK(ctx);
    host_services_set_mcp(s,ctx);
    host_services_status_set(s,MD_FEATURE_FILES_READ,HOST_FEATURE_READY);
    host_services_status_set(s,MD_FEATURE_SCREENSHOT,HOST_FEATURE_NEEDS_INTERACTION);
    host_services_status_arm(s,MD_FEATURE_SCREENSHOT);
    MdManagementSubscription *sub = md_management_subscribe(path);
    MD_CHECK(sub);
    cJSON *snapshot = md_management_subscription_next(sub);
    const cJSON *shot = feature_row(snapshot,"screenshot");
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(shot,"armed")));
    char generation[33];
    snprintf(generation,sizeof(generation),"%s",cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(snapshot,"generation")));
    cJSON_Delete(snapshot);

    MdMcpCaller stdio = {.context=ctx,.provenance=MD_MCP_STDIO,.connection=7,
        .caps=MD_CAP_AGENT,.required_feature=MD_FEATURE_FILES_READ};
    static const char owner_key[]="7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e7e";
    MdMcpCaller http = {.context=ctx,.provenance=MD_MCP_LIVE_NIP98,
        .caps=MD_CAP_AGENT,.required_feature=MD_FEATURE_FILES_READ};
    ContextGate a,b;
    context_gate_init(&a); context_gate_init(&b);
    md_mcp_caller_refresh(&stdio);
    MdMcpOutcome op = context_fixture_begin(&stdio,NULL,&a);
    MD_CHECK(op.code == MD_MCP_OK);
    context_gate_wait(&a,1);
    snapshot = md_management_subscription_next(sub);
    const cJSON *row = feature_row(snapshot,"files-read");
    const cJSON *entry = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(row,"operations"),0);
    char id[21];
    snprintf(id,sizeof(id),"%" PRIu64,op.operation);
    MD_CHECK(entry && cJSON_GetArraySize(entry) == 5);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry,"operation_id")),id));
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry,"transport")),"stdio"));
    /* Stdio owner: the connection instance, never a pubkey. */
    MD_CHECK(!strcmp(op_string(entry,"owner_class"),"local") &&
             !strcmp(op_string(entry,"owner_connection"),"7") &&
             !cJSON_GetObjectItemCaseSensitive(entry,"owner_pubkey"));
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row,"state")),"active"));
    cJSON_Delete(snapshot);
    md_management_subscription_close(sub);

    memcpy(http.pubkey,owner_key,sizeof(owner_key));
    md_mcp_caller_refresh(&http);
    MdMcpOutcome other = context_fixture_begin(&http,NULL,&b);
    MD_CHECK(other.code == MD_MCP_OK);
    context_gate_wait(&b,1);
    char other_id[21];
    snprintf(other_id,sizeof(other_id),"%" PRIu64,other.operation);

    /* `metadesk-host access features`: both owners, rendered like access lists. */
    int rc = -1;
    char *features_argv[] = {"features"};
    cJSON *printed = features_cli(path,&rc,1,features_argv);
    MD_CHECK(rc == 0 && cJSON_IsArray(printed) && cJSON_GetArraySize(printed) == MD_FEATURE_COUNT);
    const cJSON *cli_ops = cJSON_GetObjectItemCaseSensitive(status_row(printed,"files-read"),"operations");
    MD_CHECK(cJSON_GetArraySize(cli_ops) == 2);
    const cJSON *cli_op;
    bool saw_stdio = false, saw_http = false;
    cJSON_ArrayForEach(cli_op,cli_ops) {
        if (!strcmp(op_string(cli_op,"operation_id"),id)) {
            saw_stdio = !strcmp(op_string(cli_op,"owner_connection"),"7") &&
                !cJSON_GetObjectItemCaseSensitive(cli_op,"owner_npub");
        } else if (!strcmp(op_string(cli_op,"operation_id"),other_id)) {
            saw_http = !strcmp(op_string(cli_op,"owner_class"),"live_nip98") &&
                !strcmp(op_string(cli_op,"transport"),"http") &&
                !strcmp(op_string(cli_op,"owner_pubkey"),owner_key) &&
                !strcmp(op_string(cli_op,"owner_fingerprint"),"7e7e 7e7e 7e7e 7e7e") &&
                !strncmp(op_string(cli_op,"owner_npub"),"npub1",5);
        }
    }
    MD_CHECK(saw_stdio && saw_http);
    char *printed_text = cJSON_PrintUnformatted(printed);
    MD_CHECK(printed_text && !strstr(printed_text,op.handle) && !strstr(printed_text,other.handle) &&
             !strstr(printed_text,"worker-built"));
    free(printed_text);
    cJSON_Delete(printed);
    /* Usage errors never contact the endpoint; a dead endpoint is reported. */
    char *bad_argv[] = {"stop"}, *extra_argv[] = {"features","x"};
    MD_CHECK(md_management_features_cli(path,1,bad_argv) == 2);
    MD_CHECK(md_management_features_cli(path,2,extra_argv) == 2);
    char missing[128];
    snprintf(missing,sizeof(missing),"%s.missing",path);
    MD_CHECK(!features_cli(missing,&rc,1,features_argv) && rc == 1);
    snapshot = stop(path,"files-read","stale",id);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(snapshot,"error")),"conflict"));
    cJSON_Delete(snapshot);
    snapshot = stop(path,"files-read",generation,id);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot,"ok")));
    row = feature_row(snapshot,"files-read");
    const cJSON *ops = cJSON_GetObjectItemCaseSensitive(row,"operations");
    MD_CHECK(cJSON_GetArraySize(ops) == 1);
    entry = cJSON_GetArrayItem(ops,0);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry,"transport")),"http"));
    /* HTTP owner: the authenticated NIP-98 principal; still no payload. */
    MD_CHECK(!strcmp(op_string(entry,"owner_pubkey"),owner_key) &&
             !cJSON_GetObjectItemCaseSensitive(entry,"owner_connection"));
    char *json = cJSON_PrintUnformatted(snapshot);
    MD_CHECK(json && !strstr(json,op.handle) &&
             !strstr(json,other.handle) && !strstr(json,"worker-built"));
    free(json);
    cJSON_Delete(snapshot);

    /* `access stop FEATURE ID`: an unknown ID is refused and changes nothing;
     * the listed ID stops exactly that operation. */
    char *unknown_argv[] = {"stop","files-read","999999"};
    MD_CHECK(!features_cli(path,&rc,3,unknown_argv) && rc == 1);
    char *stop_argv[] = {"stop","files-read",other_id};
    printed = features_cli(path,&rc,3,stop_argv);
    MD_CHECK(rc == 0 && cJSON_IsArray(printed));
    MD_CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(status_row(printed,"files-read"),"operations")) == 0);
    cJSON_Delete(printed);

    snapshot = stop(path,"files-read",NULL,NULL);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot,"ok")));
    row = feature_row(snapshot,"files-read");
    MD_CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(row,"operations")) == 0);
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(row,"state")),"ready"));
    cJSON_Delete(snapshot);
    snapshot = stop(path,"screenshot",generation,NULL);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot,"ok")));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(feature_row(snapshot,"screenshot"),"armed")));
    cJSON_Delete(snapshot);
    host_services_status_arm(s,MD_FEATURE_SCREENSHOT);
    snapshot = call(path,"management.snapshot");
    MD_CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(feature_row(snapshot,"screenshot"),"state")),"disabled"));
    cJSON_Delete(snapshot);
    context_gate_release(&a); context_gate_release(&b);
    MD_CHECK(md_mcp_context_wait_idle(ctx,md_now_ms()+3000));
    MD_CHECK(atomic_load(&a.invalidated) == 1 && atomic_load(&b.invalidated) == 1);
    context_gate_destroy(&a); context_gate_destroy(&b);
    host_services_set_mcp(s,NULL);
    md_mcp_context_destroy(ctx);
}
/* Real MCP file handles (file_mcp.c -> host_files) in the local registry. */
static uint32_t real_files_ready(void *host) { return host_files_ready(host_services_files(host)); }
static uint32_t live_rw(const char *peer, uint32_t caps, void *data) {
    (void)peer; (void)caps; (void)data; return MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE;
}
static void real_files_revoke(void *host, MdMcpContext *ctx, const MdMcpCaller *owner, uint32_t features,
                              MdMcpLiveFeatures lookup, void *data) {
    host_files_mcp_revoke(host_services_files(host), ctx, owner, features, lookup, data);
}
static int discard_reply(const char *json, size_t len, void *data) {
    (void)json; (void)len; (void)data; return 0;
}
static char *file_tool(MdMcpServer *server, MdMcpCaller caller, const char *tool, const char *args,
                       const char *field) {
    char request[512], *wire = NULL;
    snprintf(request, sizeof(request), "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"metadesk_files_%s\",\"arguments\":%s}}", tool, args);
    MdMcpReply reply = {0};
    MD_CHECK(!md_mcp_server_handle_caller(server, request, strlen(request), discard_reply, NULL, caller, &reply));
    if (reply.prefix) wire = md_mcp_reply_render(&reply, NULL);
    md_mcp_reply_clear(&reply);
    cJSON *response = wire ? cJSON_Parse(wire) : NULL;
    free(wire);
    cJSON *meta = context_fixture_meta(response);
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(meta, field));
    MD_CHECK(value);
    char *copy = strdup(value ? value : "");
    cJSON_Delete(meta);
    cJSON_Delete(response);
    return copy;
}
/* Event-driven: each registry change publishes a snapshot to subscribers. */
static cJSON *await_ops(MdManagementSubscription *sub, const char *feature, int count) {
    for (;;) {
        cJSON *snapshot = md_management_subscription_next(sub);
        MD_CHECK(snapshot);
        if (!snapshot) return NULL;
        if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(feature_row(snapshot,feature),"operations")) == count)
            return snapshot;
        cJSON_Delete(snapshot);
    }
}
static const cJSON *only_op(const cJSON *snapshot, const char *feature) {
    const cJSON *ops = cJSON_GetObjectItemCaseSensitive(feature_row(snapshot,feature),"operations");
    MD_CHECK(cJSON_GetArraySize(ops) == 1);
    return cJSON_GetArrayItem(ops,0);
}

static void file_handle_status_test(const char *dir) {
    char path[160], sock[108], root[160];
    snprintf(root,sizeof(root),"%s/files",dir);
    MD_CHECK(!mkdir(root,0700));
    MdCapabilityPolicy policy = {.enabled=MD_FEATURE_FILES_READ|MD_FEATURE_FILES_WRITE,
        .stdio=MD_FEATURE_FILES_READ|MD_FEATURE_FILES_WRITE,.read_count=1,.write_count=1,
        .read_roots={{.id="export"}},.write_roots={{.id="drop"}}};
    snprintf(policy.read_roots[0].path,MD_POLICY_PATH_MAX,"%s/export",root);
    snprintf(policy.write_roots[0].path,MD_POLICY_PATH_MAX,"%s/drop",root);
    MD_CHECK(!mkdir(policy.read_roots[0].path,0700) && !mkdir(policy.write_roots[0].path,0700));
    snprintf(path,sizeof(path),"%s/export/fixture",root);
    int fd=open(path,O_CREAT|O_EXCL|O_WRONLY,0600);
    MD_CHECK(fd>=0 && write(fd,"abc",3)==3 && !close(fd));
    snprintf(path,sizeof(path),"%s/lock",root);
    HostInstanceLock lock={.dir_fd=open(root,O_RDONLY|O_DIRECTORY),.fd=open(path,O_CREAT|O_EXCL|O_RDWR,0600)};
    MD_CHECK(lock.dir_fd>=0 && lock.fd>=0 && !flock(lock.fd,LOCK_EX|LOCK_NB));

    /* Started file service: ready per usable direction, failed otherwise. */
    MdCapabilityPolicy no_drop = policy;
    no_drop.write_count = 0;
    HostServices partial; MD_CHECK(host_services_init(&partial,&no_drop));
    host_services_start_files(&partial,&lock);
    MD_CHECK(partial.status[__builtin_ctz(MD_FEATURE_FILES_READ)] == HOST_FEATURE_READY &&
             partial.status[__builtin_ctz(MD_FEATURE_FILES_WRITE)] == HOST_FEATURE_FAILED);
    host_services_destroy(&partial);

    MdHostAccess access; MD_CHECK(!md_host_access_init(&access));
    HostServices s; MD_CHECK(host_services_init(&s,&policy));
    host_services_bind_status(&s,&access);
    host_services_start_files(&s,&lock);
    MD_CHECK(host_files_ready(host_services_files(&s)) == policy.enabled);
    snprintf(sock,sizeof(sock),"%s/files.sock",dir);
    MdManagementIpc *server=md_management_start(&access,NULL,NULL,sock,7,NULL,NULL);
    MD_CHECK(server);
    const MdMcpHostProviders providers={.ready=real_files_ready,.revoke=real_files_revoke,
                                        .operation=host_services_mcp_operation};
    const MdMcpContextConfig config={.enabled=policy.enabled,.stdio=policy.enabled,.providers=&providers,
        .provider_context=&s,.live_features=live_rw};
    MdMcpServer *mcp=md_mcp_server_create(&(MdMcpServerConfig){.contextual=&config,.write_fn=context_fixture_discard});
    MD_CHECK(mcp && !host_files_register_tools(mcp,&s));
    md_test_mcp_handshake(mcp);
    host_services_set_mcp(&s,md_mcp_server_context(mcp));
    static const char owner_key[]="5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a";
    MdMcpCaller stdio={.provenance=MD_MCP_STDIO,.caps=MD_CAP_AGENT,.connection=11};
    MdMcpCaller http={.provenance=MD_MCP_LIVE_NIP98,.caps=MD_CAP_AGENT};
    memcpy(http.pubkey,owner_key,sizeof(owner_key));
    static const char read_args[]="{\"root\":\"export\",\"path\":\"fixture\"}";

    MdManagementSubscription *sub=md_management_subscribe(sock);
    MD_CHECK(sub);
    cJSON *initial=md_management_subscription_next(sub);
    MD_CHECK(!strcmp(op_string(feature_row(initial,"files-read"),"state"),"ready") &&
             !strcmp(op_string(feature_row(initial,"files-write"),"state"),"ready"));
    cJSON_Delete(initial);
    char *download=file_tool(mcp,stdio,"open_read",read_args,"handle");
    char *upload=file_tool(mcp,http,"open_write","{\"root\":\"drop\",\"path\":\"up\",\"size\":3}","handle");
    cJSON *snapshot=await_ops(sub,"files-write",1);
    const cJSON *op=only_op(snapshot,"files-read");
    char read_id[21],write_id[21];
    snprintf(read_id,sizeof(read_id),"%s",op_string(op,"operation_id"));
    MD_CHECK(!strcmp(op_string(op,"owner_class"),"local") && !strcmp(op_string(op,"owner_connection"),"11") &&
             !cJSON_GetObjectItemCaseSensitive(op,"owner_pubkey") && !strcmp(op_string(op,"transport"),"stdio") &&
             !strcmp(op_string(op,"direction"),"outbound"));
    MD_CHECK(!strcmp(op_string(feature_row(snapshot,"files-read"),"state"),"active"));
    op=only_op(snapshot,"files-write");
    snprintf(write_id,sizeof(write_id),"%s",op_string(op,"operation_id"));
    MD_CHECK(!strcmp(op_string(op,"owner_class"),"live_nip98") && !strcmp(op_string(op,"owner_pubkey"),owner_key) &&
             !cJSON_GetObjectItemCaseSensitive(op,"owner_connection") && !strcmp(op_string(op,"transport"),"http") &&
             !strcmp(op_string(op,"direction"),"inbound"));
    char *json=cJSON_PrintUnformatted(snapshot);
    MD_CHECK(json && !strstr(json,download) && !strstr(json,upload));
    free(json);
    cJSON_Delete(snapshot);

    /* `access features` lists both; `access stop files-read ID` stops only it. */
    int rc=-1;
    char *features_argv[]={"features"};
    cJSON *printed=features_cli(sock,&rc,1,features_argv);
    MD_CHECK(rc==0 && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(status_row(printed,"files-read"),"operations"))==1);
    op=cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(status_row(printed,"files-write"),"operations"),0);
    MD_CHECK(!strcmp(op_string(op,"operation_id"),write_id) && !strncmp(op_string(op,"owner_npub"),"npub1",5));
    cJSON_Delete(printed);
    char *wrong_argv[]={"stop","files-write",read_id};
    MD_CHECK(!features_cli(sock,&rc,3,wrong_argv) && rc==1);
    char *stop_argv[]={"stop","files-read",read_id};
    cJSON_Delete(features_cli(sock,&rc,3,stop_argv));
    MD_CHECK(rc==0);
    snapshot=await_ops(sub,"files-read",0);
    MD_CHECK(!strcmp(op_string(only_op(snapshot,"files-write"),"operation_id"),write_id));
    cJSON_Delete(snapshot);
    char args[64];
    snprintf(args,sizeof(args),"{\"handle\":\"%s\"}",download);
    char *code=file_tool(mcp,stdio,"read_status",args,"code");
    MD_CHECK(!strcmp(code,"not_found"));
    free(code);

    /* Owner cancel retires; the whole-feature Stop revokes every owner's handles. */
    char *cancelled=file_tool(mcp,http,"open_read",read_args,"handle");
    snapshot=await_ops(sub,"files-read",1);
    cJSON_Delete(snapshot);
    snprintf(args,sizeof(args),"{\"handle\":\"%s\"}",cancelled);
    free(file_tool(mcp,http,"cancel_read",args,"state"));
    cJSON_Delete(await_ops(sub,"files-read",0));
    char *second=file_tool(mcp,stdio,"open_write","{\"root\":\"drop\",\"path\":\"up2\",\"size\":1}","handle");
    cJSON_Delete(await_ops(sub,"files-write",2));
    snapshot=stop(sock,"files-write",NULL,NULL);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot,"ok")));
    cJSON_Delete(snapshot);
    snapshot=await_ops(sub,"files-write",0);
    MD_CHECK(!strcmp(op_string(feature_row(snapshot,"files-write"),"state"),"ready"));
    cJSON_Delete(snapshot);
    snprintf(args,sizeof(args),"{\"handle\":\"%s\"}",upload);
    code=file_tool(mcp,http,"write_status",args,"code");
    MD_CHECK(!strcmp(code,"not_found"));
    free(code);
    snprintf(args,sizeof(args),"{\"handle\":\"%s\"}",second);
    code=file_tool(mcp,stdio,"write_status",args,"code");
    MD_CHECK(!strcmp(code,"not_found"));
    free(code);

    /* The generation fence clears the registry synchronously. */
    char *fenced=file_tool(mcp,stdio,"open_read",read_args,"handle");
    cJSON_Delete(await_ops(sub,"files-read",1));
    host_services_fence(&s);
    host_services_invalidate(&s);
    cJSON_Delete(await_ops(sub,"files-read",0));
    md_management_subscription_close(sub);
    md_management_stop(server);
    md_mcp_context_stop(md_mcp_server_context(mcp));
    host_services_stop(&s);
    host_services_set_mcp(&s,NULL);
    md_mcp_server_destroy(mcp);
    host_services_destroy(&s);
    md_host_access_destroy(&access);
    free(download); free(upload); free(cancelled); free(second); free(fenced);
    close(lock.fd); close(lock.dir_fd);
    snprintf(path,sizeof(path),"%s/export/fixture",root); MD_CHECK(!unlink(path));
    snprintf(path,sizeof(path),"%s/lock",root); MD_CHECK(!unlink(path));
    snprintf(path,sizeof(path),"%s.lock",sock); MD_CHECK(!unlink(path));
    MD_CHECK(!rmdir(policy.read_roots[0].path) && !rmdir(policy.write_roots[0].path) && !rmdir(root));
}

static void subscription_framing_test(const char *dir) {
    char path[108];
    snprintf(path,sizeof(path),"%s/framing.sock",dir);
    int listener = socket(AF_UNIX,SOCK_STREAM,0);
    MD_CHECK(listener >= 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path,path);
    MD_CHECK(!bind(listener,(struct sockaddr *)&addr,sizeof(addr)) && !chmod(path,0600));
    MD_CHECK(!listen(listener,1));
    MdManagementSubscription *sub = md_management_subscribe(path);
    MD_CHECK(sub);
    int peer = accept(listener,NULL,NULL);
    MD_CHECK(peer >= 0);

    /* A frame larger than the read buffer, followed by two short frames
     * in the same write. Leave the socket open while consuming all three. */
    char prefix[4096];
    memcpy(prefix,"{\"value\":1,\"pad\":\"",18);
    memset(prefix+18,'x',sizeof(prefix)-18);
    const char tail[] = "\"}\n{\"value\":2}\n{\"value\":3}\n";
    MD_CHECK(send(peer,prefix,sizeof(prefix),0) == (ssize_t)sizeof(prefix));
    MD_CHECK(send(peer,tail,sizeof(tail)-1,0) == (ssize_t)sizeof(tail)-1);
    for (int i=1; i<=3; ++i) {
        cJSON *frame = md_management_subscription_next(sub);
        MD_CHECK(frame && cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(frame,"value")) == i);
        cJSON_Delete(frame);
    }
    /* A NUL before the delimiter is not a valid frame. */
    const char invalid[] = "{}\0\n{}\n";
    MD_CHECK(send(peer,invalid,sizeof(invalid)-1,0) == (ssize_t)sizeof(invalid)-1);
    MD_CHECK(!md_management_subscription_next(sub));
    MD_CHECK(!md_management_subscription_next(sub));
    md_management_subscription_close(sub);
    close(peer);
    close(listener);
    MD_CHECK(!unlink(path));
}

int main(void) {
    int pair[2];MD_CHECK(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    MD_CHECK(md_management_peer_is_user(pair[0],(uint64_t)geteuid()));
    MD_CHECK(!md_management_peer_is_user(pair[0],(uint64_t)geteuid()+1));
    MD_CHECK(!md_management_peer_is_user(-1,(uint64_t)geteuid()));close(pair[0]);close(pair[1]);
    char dir[]="/private/tmp/md-w13-ipc-XXXXXX";
#ifdef __linux__
    strcpy(dir,"/tmp/md-w13-ipc-XXXXXX");
#endif
    MD_CHECK(mkdtemp(dir));char path[108];snprintf(path,sizeof(path),"%s/host.sock",dir);
    subscription_framing_test(dir);
    MdHostAccess a;MD_CHECK(!md_host_access_init(&a));
    md_host_access_set_features(&a, MD_FEATURE_SCREENSHOT);
    HostServices services;
    const MdCapabilityPolicy policy = {.enabled=MD_FEATURE_SCREENSHOT|MD_FEATURE_FILES_READ};
    MD_CHECK(host_services_init(&services,&policy));
    host_services_bind_status(&services,&a);
    MdManagementIpc *server=md_management_start(&a,NULL,NULL,path,7,NULL,NULL);MD_CHECK(server);
    MD_CHECK(!md_management_start(&a,NULL,NULL,path,7,NULL,NULL)); // cannot replace live endpoint
    cJSON *v=call(path,"management.snapshot");MD_CHECK(v&&cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v,"ok")));cJSON_Delete(v);
    caps_text_test();
    feature_status_test(path,&services);
    file_handle_status_test(dir);
    md_host_access_lifecycle(&a,true,"waiting");
    v=call(path,"management.snapshot");
    cJSON *host=cJSON_GetObjectItemCaseSensitive(v,"host");
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(host,"managed")));
    MD_CHECK(!strcmp(cJSON_GetObjectItemCaseSensitive(host,"state")->valuestring,"waiting"));
    MD_CHECK(!cJSON_GetObjectItemCaseSensitive(v,"permissions"));
    double revision=cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(v,"revision"));
    MD_CHECK(revision > 0);
    uint32_t vocabulary;
    MD_CHECK(!md_features_read(v,&vocabulary) && vocabulary==MD_FEATURE_ALL);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(v,"supported_features"))==MD_FEATURE_SCREENSHOT);
    cJSON_Delete(v);
    cJSON *extra=cJSON_Parse("{\"v\":1,\"method\":\"host.permissions\",\"x\":1}");
    MD_CHECK(extra);
    v=md_management_call(path,extra); cJSON_Delete(extra);
    MD_CHECK(v && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(v,"ok")) &&
             cJSON_IsString(cJSON_GetObjectItemCaseSensitive(v,"error")) &&
             !strcmp(cJSON_GetObjectItemCaseSensitive(v,"error")->valuestring,"invalid") &&
             !cJSON_GetObjectItemCaseSensitive(v,"permissions"));
    cJSON_Delete(v);
    v=call(path,"host.permissions");
    MD_CHECK(v && cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(v,"revision")) == revision);
#ifdef __APPLE__
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v,"ok")));
    cJSON *permissions=cJSON_GetObjectItemCaseSensitive(v,"permissions");
    MD_CHECK(cJSON_IsObject(permissions) && cJSON_GetArraySize(permissions) == 2);
    MD_CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(permissions,"screen_recording")));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(permissions,"accessibility")));
#else
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(v,"ok")) &&
             cJSON_IsString(cJSON_GetObjectItemCaseSensitive(v,"error")) &&
             !strcmp(cJSON_GetObjectItemCaseSensitive(v,"error")->valuestring,"invalid") &&
             !cJSON_GetObjectItemCaseSensitive(v,"permissions"));
#endif
    cJSON_Delete(v);
    v=call(path,"management.snapshot");
    MD_CHECK(v && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v,"ok")) &&
             !cJSON_GetObjectItemCaseSensitive(v,"permissions") &&
             cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(v,"revision")) == revision);
    cJSON_Delete(v);
    v=call(path,"arbitrary.signer");MD_CHECK(v&&cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(v,"ok")));cJSON_Delete(v);
    v=call(path,"access.list");
    MD_CHECK(v && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(v,"policy_available")));
    MD_CHECK(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(v,"clients"))); cJSON_Delete(v);
    grants_cli_test(dir,path);
    // Unknown policy fields and unsupported versions never become commands.
    cJSON *bad=cJSON_Parse("{\"v\":2,\"method\":\"access.remove\"}");
    v=md_management_call(path,bad); MD_CHECK(v && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(v,"ok"))); cJSON_Delete(v); cJSON_Delete(bad);
    struct stat st;MD_CHECK(!lstat(path,&st));MD_CHECK((st.st_mode&0777)==0600);
    // A half-close is a semantic EOF barrier: idle subscribers must release
    // their worker without requiring another state mutation (no sleeps).
    for (unsigned i=0; i<16; ++i) {
        int fd=socket(AF_UNIX,SOCK_STREAM,0);MD_CHECK(fd>=0);
        struct timeval timeout={.tv_sec=5};
        MD_CHECK(!setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout)));
        struct sockaddr_un addr={.sun_family=AF_UNIX};strcpy(addr.sun_path,path);
        MD_CHECK(!connect(fd,(struct sockaddr *)&addr,sizeof(addr)));
        const char *line="{\"v\":1,\"method\":\"management.subscribe\"}\n";
        MD_CHECK(send(fd,line,strlen(line),0)==(ssize_t)strlen(line));
        char ch=0, response[4096]; size_t used=0;
        while (used+1<sizeof(response) && recv(fd,&ch,1,0)==1 && ch!='\n')
            response[used++]=ch;
        MD_CHECK(ch=='\n');
        response[used]=0;
        v=cJSON_Parse(response);
        MD_CHECK(v && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v,"ok")) &&
                 !cJSON_GetObjectItemCaseSensitive(v,"permissions") &&
                 cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(v,"revision")) == revision);
        cJSON_Delete(v);
        MD_CHECK(!shutdown(fd,SHUT_WR));MD_CHECK(recv(fd,&ch,1,0)==0);close(fd);
    }
    MdSessionRequest request = {.capabilities=MD_CAP_VIDEO, .live_grants=true, .features=MD_FEATURE_SCREENSHOT};
    const char *peer = "0000000000000000000000000000000000000000000000000000000000000001";
    MD_CHECK(!md_session_request_prepare(&request,time(NULL),30));
    MD_CHECK(!md_host_access_enqueue(&a,peer,&request,time(NULL)));
    subset_test(path,&a,request.request_id);
    MdHostAccessSnapshot state;
    md_host_access_snapshot(&a,time(NULL),&state);
    cJSON *command=cJSON_CreateObject();
    cJSON_AddNumberToObject(command,"v",1);
    cJSON_AddStringToObject(command,"method","requests.decide");
    cJSON_AddStringToObject(command,"generation",state.generation);
    cJSON_AddNumberToObject(command,"revision",(double)state.revision);
    cJSON_AddStringToObject(command,"request_id",request.request_id);
    cJSON_AddStringToObject(command,"decision","approve");
    cJSON_AddNumberToObject(command,"caps",MD_CAP_VIDEO);
    cJSON_AddBoolToObject(command,"remember",false);
    cJSON_AddNumberToObject(command,"features",MD_FEATURE_SCREENSHOT);
    v=md_management_call(path,command);
    MD_CHECK(v && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v,"ok")));
    cJSON_Delete(v);
    MD_CHECK(!md_features_write(command,MD_FEATURE_ALL));
    v=md_management_call(path,command); cJSON_Delete(command);
    MD_CHECK(v && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v,"ok")));
    cJSON *approved=cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(v,"requests"),0);
    MD_CHECK(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(approved,"features"))==MD_FEATURE_SCREENSHOT);
    cJSON_Delete(v);
    /* A viewer publishes a reserved slot before session binding.
     * That projection and the subsequent release use the same stream. */
    MdManagementSubscription *reservation = md_management_subscribe(path);
    MD_CHECK(reservation);
    v = md_management_subscription_next(reservation);
    MD_CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(v,"session")));
    cJSON_Delete(v);
    MdHostRequest viewer;
    MD_CHECK(md_host_access_take(&a,time(NULL),NULL,&viewer));
    v = md_management_subscription_next(reservation);
    const cJSON *reserved = cJSON_GetObjectItemCaseSensitive(v,"session");
    const char *sid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reserved,"session_id"));
    MD_CHECK(sid && !*sid && !strcmp(op_string(reserved,"request_id"),request.request_id));
    cJSON_Delete(v);
    md_host_access_release(&a,request.request_id);
    v = md_management_subscription_next(reservation);
    MD_CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(v,"session")));
    cJSON_Delete(v);
    md_management_subscription_close(reservation);
    // Symlink and unsafe parent rejection, also on client.
    char link[108];snprintf(link,sizeof(link),"%s/link",dir);MD_CHECK(!symlink(path,link));
    MD_CHECK(!call(link,"management.snapshot"));unlink(link);
    MD_CHECK(!chmod(dir,0755));MD_CHECK(!call(path,"management.snapshot"));MD_CHECK(!chmod(dir,0700));
    md_management_stop(server);
    host_services_destroy(&services);
    MD_CHECK(lstat(path,&st)<0);md_host_access_destroy(&a);
    MD_CHECK(!md_host_access_init(&a));
    FILE *regular=fopen(path,"wx");MD_CHECK(regular);fclose(regular);
    MD_CHECK(!md_management_start(&a,NULL,NULL,path,7,NULL,NULL));
    MD_CHECK(!lstat(path,&st)&&S_ISREG(st.st_mode));MD_CHECK(!unlink(path));
    MD_CHECK(!symlink("missing",path));
    MD_CHECK(!md_management_start(&a,NULL,NULL,path,7,NULL,NULL));
    MD_CHECK(!lstat(path,&st)&&S_ISLNK(st.st_mode));MD_CHECK(!unlink(path));
    int stale=socket(AF_UNIX,SOCK_STREAM,0);MD_CHECK(stale>=0);
    struct sockaddr_un addr={.sun_family=AF_UNIX};strcpy(addr.sun_path,path);
    MD_CHECK(!bind(stale,(struct sockaddr *)&addr,sizeof(addr))); MD_CHECK(!listen(stale,1));
    MD_CHECK(!chmod(path,0600));
    MD_CHECK(!md_management_start(&a,NULL,NULL,path,7,NULL,NULL));
    MD_CHECK(!lstat(path,&st) && S_ISSOCK(st.st_mode));
    close(stale);
    MD_CHECK(!chmod(path,0660));
    MD_CHECK(!md_management_start(&a,NULL,NULL,path,7,NULL,NULL));
    MD_CHECK(!lstat(path,&st) && (st.st_mode&0777)==0660);
    MD_CHECK(!chmod(path,0600));
    server=md_management_start(&a,NULL,NULL,path,7,NULL,NULL);MD_CHECK(server);
    MD_CHECK(!md_management_start(&a,NULL,NULL,path,7,NULL,NULL));
    MD_CHECK(!md_management_start_managed(&a,NULL,NULL,path,7,NULL,NULL));
    md_management_stop(server);MD_CHECK(lstat(path,&st)<0);
    char lock[120];snprintf(lock,sizeof(lock),"%s.lock",path);MD_CHECK(!unlink(lock));
    md_host_access_destroy(&a);MD_CHECK(!rmdir(dir));
    puts("PASS: real kernel peer UID accepted/rejected, invalid fd rejected, private endpoint, live-path/symlink/unsafe-parent refusal, cleanup");
    return md_test_report();
}
