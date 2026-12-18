#include "management_ipc.h"
#include "ipc.h"
#include "md_test.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sddl.h>
#include <wchar.h>

static const char key[] = "1111111111111111111111111111111111111111111111111111111111111111";
static const char list[] = "{\"v\":1,\"method\":\"management.snapshot\"}\n";
static const DWORD access_flags = FILE_GENERIC_READ | FILE_WRITE_DATA;

static HANDLE open_raw(const char *path, DWORD sqos) {
    return CreateFileA(path,access_flags,0,NULL,OPEN_EXISTING,
                       FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | sqos,NULL);
}

static cJSON *call(const char *path, const char *text) {
    cJSON *j = cJSON_Parse(text);
    cJSON *r = md_management_call(path,j);
    cJSON_Delete(j);
    return r;
}

static bool good(const cJSON *j) {
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j,"ok"));
}

static void check_error(const char *path, const char *cmd, const char *error) {
    cJSON *r = call(path,cmd);
    const char *got = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r,"error"));
    MD_CHECK(r && !good(r) && got && !strcmp(got,error));
    cJSON_Delete(r);
}

static void check_duplicate(const char *path) {
    char exe[MAX_PATH], cmd[2*MAX_PATH+32];
    MD_CHECK(GetModuleFileNameA(NULL,exe,sizeof(exe)));
    snprintf(cmd,sizeof(cmd),"\"%s\" duplicate \"%s\"",exe,path);
    STARTUPINFOA start = {.cb = sizeof(start)};
    PROCESS_INFORMATION proc;
    if (!CreateProcessA(exe,cmd,NULL,NULL,FALSE,0,NULL,NULL,&start,&proc)) {
        MD_CHECK(false); return;
    }
    DWORD rc = 1;
    if (WaitForSingleObject(proc.hProcess,5000) != WAIT_OBJECT_0) {
        TerminateProcess(proc.hProcess,1);
        WaitForSingleObject(proc.hProcess,INFINITE);
    }
    MD_CHECK(GetExitCodeProcess(proc.hProcess,&rc) && rc == 0);
    CloseHandle(proc.hThread);
    CloseHandle(proc.hProcess);
}

/* The child reports 5 only from CreateFileA, never from logon, loader,
 * token validation or the post-open management handshake. */
static int second_user_probe(const char *path, const char *owner_sid, bool owner) {
    PSID sid = NULL;
    PTOKEN_USER user = md_ipc_process_user(GetCurrentProcess());
    bool identity_ok = user && ConvertStringSidToSidA(owner_sid,&sid) &&
        !!EqualSid(user->User.Sid,sid) == owner;
    if (sid) LocalFree(sid);
    free(user);
    if (!identity_ok) return 1;
    HANDLE pipe = open_raw(path,SECURITY_IDENTIFICATION);
    if (pipe == INVALID_HANDLE_VALUE) return (int)GetLastError();
    CloseHandle(pipe);
    return 0;
}

static bool run_second_user_probe(const wchar_t *exe, const wchar_t *path,
                                  const wchar_t *sid, const wchar_t *user,
                                  const wchar_t *password, wchar_t *env, DWORD *rc) {
    wchar_t cmd[2*MAX_PATH+MD_IPC_LOCAL_PIPE_PATH_MAX];
    int len = swprintf(cmd,sizeof(cmd)/sizeof(*cmd),L"\"%ls\" second-user-probe \"%ls\" %ls %ls",
                       exe,path,sid,user ? L"other" : L"owner");
    if (len < 0 || (size_t)len >= sizeof(cmd)/sizeof(*cmd)) return false;
    STARTUPINFOW start = {.cb = sizeof(start)};
    PROCESS_INFORMATION proc;
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    BOOL started = user ? CreateProcessWithLogonW(user,L".",password,0,exe,cmd,flags,env,NULL,&start,&proc)
                        : CreateProcessW(exe,cmd,NULL,NULL,FALSE,flags,env,NULL,&start,&proc);
    if (!started) {
        fprintf(stderr,"%s probe launch failed: Win32 error %lu\n",user ? "second-user" : "owner",GetLastError());
        return false;
    }
    DWORD wait = WaitForSingleObject(proc.hProcess,5000);
    if (wait != WAIT_OBJECT_0) {
        TerminateProcess(proc.hProcess,1);
        WaitForSingleObject(proc.hProcess,INFINITE);
        fprintf(stderr,"%s probe did not complete: wait result %lu\n",user ? "second-user" : "owner",wait);
    }
    bool ok = wait == WAIT_OBJECT_0 && GetExitCodeProcess(proc.hProcess,rc);
    CloseHandle(proc.hThread);
    CloseHandle(proc.hProcess);
    return ok;
}

static int second_user(const char *path) {
    const wchar_t *user = _wgetenv(L"MD_MANAGEMENT_TEST_LOCAL_USER");
    const wchar_t *password = _wgetenv(L"MD_MANAGEMENT_TEST_LOCAL_PASSWORD");
    if (!user || !*user || !password || !*password) {
        puts("SKIP: set MD_MANAGEMENT_TEST_LOCAL_USER and MD_MANAGEMENT_TEST_LOCAL_PASSWORD");
        return 77;
    }
    wchar_t exe[MAX_PATH], wide_path[MD_IPC_LOCAL_PIPE_PATH_MAX], *sid = NULL;
    DWORD len = GetModuleFileNameW(NULL,exe,MAX_PATH);
    PTOKEN_USER owner = md_ipc_process_user(GetCurrentProcess());
    bool ready = len && len < MAX_PATH &&
        MultiByteToWideChar(CP_ACP,0,path,-1,wide_path,MD_IPC_LOCAL_PIPE_PATH_MAX) &&
        owner && ConvertSidToStringSidW(owner->User.Sid,&sid);
    free(owner);
    if (!ready) return 1;

    /* Preserve DLL lookup without giving either child the credential environment. */
    wchar_t env[32768] = L"PATH=";
    const wchar_t *dll_path = _wgetenv(L"PATH");
    if (dll_path && wcslen(dll_path) >= sizeof(env)/sizeof(*env)-6) {
        LocalFree(sid);
        return 1;
    }
    if (dll_path) wcscpy(env+5,dll_path);

    MdHostAccess state;
    int rc = 1;
    if (!md_host_access_init(&state)) {
        MdManagementIpc *s = md_management_start(&state,NULL,key,path,7,NULL,NULL);
        DWORD result;
        if (s && run_second_user_probe(exe,wide_path,sid,NULL,NULL,env,&result)) {
            if (result == 0) {
                cJSON *r = call(path,list);
                bool snapshot = good(r);
                cJSON_Delete(r);
                if (snapshot) {
                    puts("PASS: owner CreateFileA and authenticated management snapshot succeeded");
                    if (run_second_user_probe(exe,wide_path,sid,user,password,env,&result)) {
                        if (result == ERROR_ACCESS_DENIED) {
                            puts("PASS: different TokenUser SID: local CreateFileA returned 5 (ERROR_ACCESS_DENIED) before SID handshake");
                            rc = 0;
                        } else if (result == 0) {
                            fputs("FAIL: different TokenUser SID opened the owner-only pipe\n",stderr);
                        } else {
                            fprintf(stderr,"FAIL: second-user probe exit %lu, expected ERROR_ACCESS_DENIED (5)\n",result);
                        }
                    }
                } else fputs("FAIL: owner management snapshot failed\n",stderr);
            } else fprintf(stderr,"FAIL: owner probe exit %lu\n",result);
        }
        md_management_stop(s);
        md_host_access_destroy(&state);
    }
    LocalFree(sid);
    return rc;
}

static void check_client_auth(const char *path) {
    /* Open succeeds as the owner, but an anonymous SQOS writer cannot be
     * identified by the server. This tests the post-open check, not cross-user ACLs. */
    HANDLE pipe = open_raw(path,SECURITY_ANONYMOUS);
    HANDLE io = CreateEventA(NULL,TRUE,FALSE,NULL);
    if (pipe != INVALID_HANDLE_VALUE && io) {
        MD_CHECK(md_ipc_pipe_write(pipe,io,NULL,GetTickCount64()+5000,list,sizeof(list)-1) == sizeof(list)-1);
        char c;
        MD_CHECK(md_ipc_pipe_read(pipe,io,NULL,NULL,GetTickCount64()+5000,&c,1) == -1);
    } else MD_CHECK(false);
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    if (io) CloseHandle(io);

    /* The existing Windows anonymous impersonation token must not open the pipe. */
    if (!ImpersonateAnonymousToken(GetCurrentThread())) { MD_CHECK(false); return; }
    pipe = open_raw(path,SECURITY_IDENTIFICATION);
    DWORD error = GetLastError();
    if (!RevertToSelf()) abort();
    MD_CHECK(pipe == INVALID_HANDLE_VALUE && error == ERROR_ACCESS_DENIED);
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
}

static int remote(const char *path) {
    /* Positive control: same DACL, no PIPE_REJECT_REMOTE_CLIENTS. A denied
     * UNC call is not evidence when SMB itself isn't available to this token. */
    const char *machine = getenv("MD_MANAGEMENT_TEST_SMB_HOST");
    if (!machine || !machine[0]) machine = "127.0.0.1";
    char network[512], control[512], local_control[MD_IPC_LOCAL_PIPE_PATH_MAX];
    const char *name = path + sizeof(MD_IPC_LOCAL_PIPE_PREFIX)-1;
    snprintf(network,sizeof(network),"\\\\%s\\pipe\\%s",machine,name);
    snprintf(control,sizeof(control),"%s-control",network);
    snprintf(local_control,sizeof(local_control),"%s-control",path);

    HANDLE secured = md_ipc_owner_pipe(path,1,true);
    if (secured == INVALID_HANDLE_VALUE) return 1;
    DWORD size = 0;
    GetKernelObjectSecurity(secured,DACL_SECURITY_INFORMATION,NULL,0,&size);
    PSECURITY_DESCRIPTOR sd = size ? malloc(size) : NULL;
    HANDLE allow = INVALID_HANDLE_VALUE;
    if (sd && GetKernelObjectSecurity(secured,DACL_SECURITY_INFORMATION,sd,size,&size)) {
        SECURITY_ATTRIBUTES sa = {sizeof(sa),sd,FALSE};
        allow = CreateNamedPipeA(local_control,PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_WAIT,1,4096,4096,0,&sa);
    }
    free(sd);
    int rc = 1;
    if (allow != INVALID_HANDLE_VALUE) {
        HANDLE p = open_raw(control,SECURITY_IDENTIFICATION);
        if (p == INVALID_HANDLE_VALUE) {
            printf("SKIP: same-DACL SMB positive control unavailable (Win32 error %lu)\n",GetLastError());
            rc = 77;
        } else {
            CloseHandle(p);
            p = open_raw(network,SECURITY_IDENTIFICATION);
            DWORD error = GetLastError();
            MD_CHECK(p == INVALID_HANDLE_VALUE && error == ERROR_ACCESS_DENIED);
            if (p != INVALID_HANDLE_VALUE) CloseHandle(p);
            rc = md_test_report();
        }
        CloseHandle(allow);
    }
    CloseHandle(secured);
    return rc;
}

typedef struct {
    HANDLE pipe, io, stop;
    int result;
} BlockedWrite;

static void *write_without_reader(void *data) {
    BlockedWrite *w = data;
    static char payload[1024 * 1024]; /* larger than the 4 KiB pipe quota */
    w->result = md_ipc_pipe_write(w->pipe,w->io,w->stop,UINT64_MAX,payload,sizeof(payload));
    return NULL;
}

static void check_write_stop(const char *path) {
    HANDLE server = md_ipc_owner_pipe(path,1,true);
    HANDLE peer = open_raw(path,SECURITY_IDENTIFICATION);
    HANDLE io = CreateEventA(NULL,TRUE,FALSE,NULL), read = CreateEventA(NULL,TRUE,FALSE,NULL);
    HANDLE stop = CreateEventA(NULL,TRUE,FALSE,NULL);
    BlockedWrite w = {.pipe=server,.io=io,.stop=stop};
    pthread_t worker;
    if (server != INVALID_HANDLE_VALUE && peer != INVALID_HANDLE_VALUE && io && read && stop &&
        md_ipc_pipe_accept(server,io,stop) == 1 && !pthread_create(&worker,NULL,write_without_reader,&w)) {
        char byte;
        /* Seeing the first byte on the client proves the server issued the
         * write; leave the rest unconsumed and require cancellation, not success. */
        MD_CHECK(md_ipc_pipe_read(peer,read,NULL,NULL,GetTickCount64()+5000,&byte,1) == 1);
        SetEvent(stop);
        pthread_join(worker,NULL);
        MD_CHECK(w.result < 0 && WaitForSingleObject(io,0) == WAIT_OBJECT_0);
    } else MD_CHECK(false);
    if (peer != INVALID_HANDLE_VALUE) CloseHandle(peer);
    if (server != INVALID_HANDLE_VALUE) CloseHandle(server);
    if (io) CloseHandle(io);
    if (read) CloseHandle(read);
    if (stop) CloseHandle(stop);
}

int main(int argc,char **argv) {
    if (argc == 5 && !strcmp(argv[1],"second-user-probe"))
        return second_user_probe(argv[2],argv[3],!strcmp(argv[4],"owner"));
    if (argc == 3 && !strcmp(argv[1],"duplicate")) {
        MdHostAccess state;
        if (md_host_access_init(&state)) return 1;
        MdManagementIpc *s = md_management_start(&state,NULL,key,argv[2],7,NULL,NULL);
        bool denied = !s;
        md_management_stop(s);
        md_host_access_destroy(&state);
        if (denied) puts("PASS: duplicate process refused");
        return denied ? 0 : 1;
    }
    char path[MD_IPC_LOCAL_PIPE_PATH_MAX], derived[MD_IPC_LOCAL_PIPE_PATH_MAX];
    MD_CHECK(!md_management_path(key,derived,sizeof(derived)) && md_ipc_local_pipe_path(derived));
    snprintf(path,sizeof(path),MD_IPC_LOCAL_PIPE_PREFIX "metadesk-mgmt-test-%lu",GetCurrentProcessId());
    if (argc == 2 && !strcmp(argv[1],"remote")) return remote(path);
    if (argc == 2 && !strcmp(argv[1],"second-user")) return second_user(path);

    MdHostAccess state;
    if (md_host_access_init(&state)) return 1;
    MdManagementIpc *s = md_management_start(&state,NULL,key,path,7,NULL,NULL);
    if (!s) { md_host_access_destroy(&state); return 1; }
    MD_CHECK(!md_management_start(&state,NULL,key,"\\\\127.0.0.1\\pipe\\test",7,NULL,NULL));
    check_duplicate(path);
    char first_path[MD_IPC_LOCAL_PIPE_PATH_MAX];
    snprintf(first_path,sizeof(first_path),"%s-first",path);
    HANDLE first = md_ipc_owner_pipe(first_path,8,true);
    MD_CHECK(first != INVALID_HANDLE_VALUE);
    if (first != INVALID_HANDLE_VALUE) {
        check_duplicate(first_path); /* Denial even with seven free instance slots. */
        CloseHandle(first);
    }
    check_client_auth(path);
    cJSON *r = call(path,list);
    MD_CHECK(good(r) && cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(r,"locally_denied")));
    const cJSON *host = cJSON_GetObjectItemCaseSensitive(r,"host");
    const cJSON *discovery = cJSON_GetObjectItemCaseSensitive(host,"discovery_revision");
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(host,"public_announcement_status"));
    MD_CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(host,"public_announcement_enabled")));
    MD_CHECK(cJSON_IsNumber(discovery) && discovery->valuedouble == 0);
    MD_CHECK(status && !strcmp(status,"unavailable"));
    const char *generation = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r,"generation"));
    MD_CHECK(generation);
    if (generation) {
        char cmd[256];
        snprintf(cmd,sizeof(cmd),"{\"v\":1,\"method\":\"host.set_discovery\",\"generation\":\"%s\","
                 "\"discovery_revision\":0,\"public_announcement_enabled\":true}",generation);
        check_error(path,cmd,"announcement_unavailable");
    }
    cJSON_Delete(r);
    check_error(path,"{\"v\":1,\"method\":\"session.kick\",\"generation\":\"stale\",\"revision\":1,\"session_id\":\"wrong\"}","conflict");
    check_error(path,"{\"v\":1,\"method\":\"access.revoke_local\",\"generation\":\"stale\",\"revision\":1,\"peer\":\"1111111111111111111111111111111111111111111111111111111111111111\"}","policy_unavailable");
    r = call(path,"{\"v\":1,\"method\":\"access.list\"}");
    MD_CHECK(good(r) && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(r,"policy_available")));
    cJSON_Delete(r);

    for (int i=0; i<12; ++i) {
        MdManagementSubscription *sub = md_management_subscribe(path);
        r = md_management_subscription_next(sub);
        MD_CHECK(good(r)); cJSON_Delete(r);
        md_management_subscription_close(sub);
    }
    MdManagementSubscription *sub = md_management_subscribe(path);
    r = md_management_subscription_next(sub);
    MD_CHECK(good(r)); cJSON_Delete(r);
    md_host_access_lifecycle(&state,true,"waiting");
    r = md_management_subscription_next(sub);
    const char *phase = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(r,"host"),"state"));
    MD_CHECK(good(r) && phase && !strcmp(phase,"waiting")); cJSON_Delete(r);

    int64_t now = (int64_t)time(NULL);
    MdSessionRequest pending = {.expires_at=now+4, .capabilities=1};
    strcpy(pending.request_id,"0123456789abcdef0123456789abcdef");
    MD_CHECK(!md_host_access_enqueue(&state,key,&pending,now));
    r = md_management_subscription_next(sub);
    MD_CHECK(good(r) && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(r,"requests")) == 1);
    cJSON_Delete(r);
    r = md_management_subscription_next(sub);
    MD_CHECK(good(r) && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(r,"requests")) == 0);
    cJSON_Delete(r);

    HANDLE stalled = md_ipc_open_owner_pipe(path,GetTickCount64()+5000);
    HANDLE io = CreateEventA(NULL,TRUE,FALSE,NULL);
    MD_CHECK(stalled != INVALID_HANDLE_VALUE && io);
    if (stalled != INVALID_HANDLE_VALUE && io)
        MD_CHECK(md_ipc_pipe_write(stalled,io,NULL,GetTickCount64()+5000,"{",1) == 1);
    uint64_t stop = GetTickCount64();
    md_management_stop(s);
    MD_CHECK(GetTickCount64()-stop < 4000);
    r = md_management_subscription_next(sub);
    MD_CHECK(!r); cJSON_Delete(r);
    md_management_subscription_close(sub);
    if (stalled != INVALID_HANDLE_VALUE) CloseHandle(stalled);
    if (io) CloseHandle(io);
    md_host_access_destroy(&state);

    MD_CHECK(!md_host_access_init(&state));
    s = md_management_start_managed(&state,NULL,key,path,7,NULL,NULL);
    MD_CHECK(s);
    md_management_stop(s);
    md_host_access_destroy(&state);
    snprintf(first_path,sizeof(first_path),"%s-write",path);
    check_write_stop(first_path);
    return md_test_report();
}
