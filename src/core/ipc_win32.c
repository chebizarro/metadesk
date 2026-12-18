/*
 * metadesk — ipc_win32.c
 * Windows named pipe IPC backend.
 *
 * Endpoints are created as named pipes under \\.\pipe\metadesk-<name>.
 * The server creates a pipe instance and waits for a client to connect.
 *
 * Named pipes provide byte-stream mode matching the Unix socket API.
 */
#include "ipc.h"

#ifdef _WIN32  /* entire file is Windows-only */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "log.h"
#define MD_LOG_TAG "ipc"

/* ── Path construction ───────────────────────────────────────── */

#define MD_IPC_PIPE_PREFIX "\\\\.\\pipe\\metadesk-"
#define MD_IPC_PATH_MAX    256

static bool ipc_build_path(const char *name, char *path, size_t path_len) {
    int ret = snprintf(path, path_len, "%s%s", MD_IPC_PIPE_PREFIX, name);
    return ret >= 0 && (size_t)ret < path_len;
}

/* ── Pipe security ───────────────────────────────────────────── */

typedef struct MdIpcSecurity {
    SECURITY_ATTRIBUTES sa;
    SECURITY_DESCRIPTOR sd;
    PACL dacl;
    PTOKEN_USER token_user;
} MdIpcSecurity;

static void ipc_security_destroy(MdIpcSecurity *sec) {
    if (!sec) return;
    free(sec->dacl);
    free(sec->token_user);
    memset(sec, 0, sizeof(*sec));
}

static PTOKEN_USER token_user(HANDLE token) {
    DWORD len = 0;
    if (GetTokenInformation(token, TokenUser, NULL, 0, &len) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER || !len) return NULL;
    PTOKEN_USER user = malloc(len);
    if (user && (!GetTokenInformation(token, TokenUser, user, len, &len) ||
                 !IsValidSid(user->User.Sid))) {
        free(user);
        return NULL;
    }
    return user;
}

PTOKEN_USER md_ipc_process_user(HANDLE process) {
    HANDLE token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return NULL;
    PTOKEN_USER user = token_user(token);
    CloseHandle(token);
    return user;
}

static bool ipc_security_init(MdIpcSecurity *sec) {
    memset(sec, 0, sizeof(*sec));
    sec->token_user = md_ipc_process_user(GetCurrentProcess());
    if (!sec->token_user) return false;

    DWORD sid_len = GetLengthSid(sec->token_user->User.Sid);
    DWORD acl_size = (DWORD)(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sid_len);
    sec->dacl = (PACL)malloc(acl_size);
    if (!sec->dacl) {
        ipc_security_destroy(sec);
        return false;
    }

    if (!InitializeAcl(sec->dacl, acl_size, ACL_REVISION)) {
        ipc_security_destroy(sec);
        return false;
    }

    if (!AddAccessAllowedAce(sec->dacl, ACL_REVISION, GENERIC_ALL,
                             sec->token_user->User.Sid)) {
        ipc_security_destroy(sec);
        return false;
    }

    if (!InitializeSecurityDescriptor(&sec->sd, SECURITY_DESCRIPTOR_REVISION)) {
        ipc_security_destroy(sec);
        return false;
    }

    if (!SetSecurityDescriptorDacl(&sec->sd, TRUE, sec->dacl, FALSE)) {
        ipc_security_destroy(sec);
        return false;
    }

    sec->sa.nLength = sizeof(sec->sa);
    sec->sa.lpSecurityDescriptor = &sec->sd;
    sec->sa.bInheritHandle = FALSE;
    return true;
}

static HANDLE ipc_create_named_pipe(const char *path, DWORD open_mode) {
    MdIpcSecurity security;
    if (!ipc_security_init(&security))
        return INVALID_HANDLE_VALUE;

    HANDLE pipe = CreateNamedPipeA(
        path,
        open_mode,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        MD_IPC_MAX_MSG,    /* output buffer size */
        MD_IPC_MAX_MSG,    /* input buffer size  */
        0,                 /* default timeout    */
        &security.sa);     /* current-user DACL  */

    ipc_security_destroy(&security);
    return pipe;
}

/* Management deliberately does not use the legacy MCP wait/flush path. */
bool md_ipc_local_pipe_path(const char *path) {
    size_t prefix = sizeof(MD_IPC_LOCAL_PIPE_PREFIX) - 1;
    if (!path || strncmp(path, MD_IPC_LOCAL_PIPE_PREFIX, prefix) ||
        strlen(path) >= MD_IPC_LOCAL_PIPE_PATH_MAX || !path[prefix]) return false;
    const char *name = path + prefix;
    return name[strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")] == 0 &&
        strcmp(name, ".") && strcmp(name, "..");
}

HANDLE md_ipc_owner_pipe(const char *path, DWORD instances, bool first) {
    MdIpcSecurity sec;
    if (!md_ipc_local_pipe_path(path) || !ipc_security_init(&sec)) return INVALID_HANDLE_VALUE;
    HANDLE pipe = CreateNamedPipeA(path, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
        (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        instances, 4096, 4096, 0, &sec.sa);
    DWORD error = GetLastError();
    ipc_security_destroy(&sec);
    SetLastError(error);
    return pipe;
}

static bool is_owner(const TOKEN_USER *peer) {
    PTOKEN_USER own = md_ipc_process_user(GetCurrentProcess());
    bool same = own && peer && EqualSid(own->User.Sid, peer->User.Sid);
    free(own);
    return same;
}

bool md_ipc_pipe_client_is_owner(HANDLE pipe) {
    if (!ImpersonateNamedPipeClient(pipe)) return false;
    HANDLE token;
    PTOKEN_USER user = NULL;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        user = token_user(token);
        CloseHandle(token);
    }
    /* Continuing as the pipe peer after a failed revert is not safe. */
    if (!RevertToSelf()) abort();
    bool same = is_owner(user);
    free(user);
    return same;
}

static bool pipe_server_is_owner(HANDLE pipe) {
    ULONG pid, current;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || !pid) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process) return false;
    PTOKEN_USER user = md_ipc_process_user(process);
    bool same = is_owner(user) && GetNamedPipeServerProcessId(pipe, &current) && current == pid &&
        WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    free(user);
    CloseHandle(process);
    return same;
}

static DWORD remaining_ms(uint64_t deadline) {
    if (deadline == UINT64_MAX) return INFINITE;
    uint64_t now = GetTickCount64();
    if (now >= deadline) return 0;
    uint64_t left = deadline - now;
    return left >= INFINITE ? INFINITE - 1 : (DWORD)left;
}

HANDLE md_ipc_open_owner_pipe(const char *path, uint64_t deadline) {
    if (!md_ipc_local_pipe_path(path)) return INVALID_HANDLE_VALUE;
    for (;;) {
        /* Do not request GENERIC_WRITE, which includes FILE_CREATE_PIPE_INSTANCE. */
        HANDLE pipe = CreateFileA(path, FILE_GENERIC_READ | FILE_WRITE_DATA, 0, NULL,
            OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (pipe != INVALID_HANDLE_VALUE) {
            if (pipe_server_is_owner(pipe)) return pipe;
            CloseHandle(pipe);
            return INVALID_HANDLE_VALUE;
        }
        if (GetLastError() != ERROR_PIPE_BUSY) return INVALID_HANDLE_VALUE;
        DWORD left = remaining_ms(deadline);
        if (!left || !WaitNamedPipeA(path, left)) return INVALID_HANDLE_VALUE;
    }
}

static bool stopped(HANDLE stop) { return stop && WaitForSingleObject(stop, 0) != WAIT_TIMEOUT; }

/* Caller owns the OVERLAPPED, event and buffer until this returns. Cancellation
 * can lose a race to completion: preserve the completed read (including EOF). */
static DWORD pipe_completion(HANDLE pipe, OVERLAPPED *op, HANDLE stop, HANDLE wake,
                             uint64_t deadline, DWORD *transferred) {
    HANDLE events[3] = {op->hEvent};
    DWORD count = 1;
    if (stop) events[count++] = stop;
    if (wake) events[count++] = wake;
    DWORD result = WaitForMultipleObjects(count, events, FALSE, remaining_ms(deadline));
    if (result != WAIT_OBJECT_0) (void)CancelIoEx(pipe, op);
    DWORD bytes = 0;
    BOOL ok = GetOverlappedResult(pipe, op, &bytes, TRUE);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (stopped(stop)) return ERROR_OPERATION_ABORTED;
    if (ok && transferred) *transferred = bytes;
    if (error == ERROR_OPERATION_ABORTED &&
        (result == WAIT_TIMEOUT || (wake && result == WAIT_OBJECT_0 + count - 1))) return ERROR_TIMEOUT;
    return error;
}

int md_ipc_pipe_accept(HANDLE pipe, HANDLE event, HANDLE stop) {
    if (stopped(stop) || !ResetEvent(event)) return -1;
    OVERLAPPED op = {.hEvent = event};
    if (ConnectNamedPipe(pipe, &op)) return 1;
    DWORD error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED) return 1;
    if (error == ERROR_NO_DATA) return 0;
    if (error != ERROR_IO_PENDING) return -1;
    /* The only wake besides completion is shutdown. A connecting peer may
     * close before the completion is collected; recycle the instance then. */
    error = pipe_completion(pipe,&op,stop,NULL,UINT64_MAX,NULL);
    if (error == ERROR_SUCCESS) return 1;
    return error == ERROR_NO_DATA || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_BROKEN_PIPE ? 0 : -1;
}

int md_ipc_pipe_read(HANDLE pipe, HANDLE event, HANDLE stop, HANDLE wake,
                    uint64_t deadline, void *buf, DWORD len) {
    if (stopped(stop)) return -1;
    if (!remaining_ms(deadline)) return 0;
    if (!ResetEvent(event)) return -1;
    OVERLAPPED op = {.hEvent = event};
    DWORD bytes = 0;
    if (ReadFile(pipe, buf, len, &bytes, &op)) return bytes ? (int)bytes : -1;
    if (GetLastError() != ERROR_IO_PENDING) return -1;
    DWORD error = pipe_completion(pipe,&op,stop,wake,deadline,&bytes);
    return error == ERROR_TIMEOUT ? 0 : error == ERROR_SUCCESS && bytes ? (int)bytes : -1;
}

int md_ipc_pipe_write(HANDLE pipe, HANDLE event, HANDLE stop,
                     uint64_t deadline, const void *buf, DWORD len) {
    if (stopped(stop) || !remaining_ms(deadline) || !ResetEvent(event)) return -1;
    OVERLAPPED op = {.hEvent = event};
    DWORD bytes = 0;
    if (WriteFile(pipe, buf, len, &bytes, &op)) return (int)bytes;
    return GetLastError() == ERROR_IO_PENDING &&
        pipe_completion(pipe,&op,stop,NULL,deadline,&bytes) == ERROR_SUCCESS ? (int)bytes : -1;
}

/* ── Structures ──────────────────────────────────────────────── */

struct MdIpcServer {
    HANDLE pipe;
    char   path[MD_IPC_PATH_MAX];
};

struct MdIpcConn {
    HANDLE pipe;
    bool   connected;
    bool   is_server;   /* DisconnectNamedPipe is only valid on the
                          server end of a named pipe */
};

/* ── Server API ──────────────────────────────────────────────── */

MdIpcServer *md_ipc_listen(const char *name) {
    if (!md_ipc_name_is_valid(name)) return NULL;

    MdIpcServer *srv = calloc(1, sizeof(MdIpcServer));
    if (!srv) return NULL;
    srv->pipe = INVALID_HANDLE_VALUE;

    if (!ipc_build_path(name, srv->path, sizeof(srv->path))) {
        free(srv);
        return NULL;
    }

    /* Create a named pipe instance.
     * PIPE_TYPE_BYTE | PIPE_READMODE_BYTE: byte-stream mode
     * PIPE_WAIT: blocking operations
     * Buffer sizes: 64 KB each direction */
      srv->pipe = ipc_create_named_pipe(srv->path,
                                        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED);

    if (srv->pipe == INVALID_HANDLE_VALUE) {
        MD_LOG_I("CreateNamedPipe failed for '%s': %lu", srv->path, GetLastError());
        free(srv);
        return NULL;
    }

    return srv;
}

MdIpcConn *md_ipc_accept(MdIpcServer *srv, uint32_t timeout_ms) {
    if (!srv || srv->pipe == INVALID_HANDLE_VALUE)
        return NULL;

    /* For timeout support, use overlapped I/O */
    if (timeout_ms > 0) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
        if (!ov.hEvent) return NULL;

        BOOL connected = ConnectNamedPipe(srv->pipe, &ov);
        DWORD err = GetLastError();

        if (!connected) {
            if (err == ERROR_IO_PENDING) {
                DWORD waitResult = WaitForSingleObject(ov.hEvent, timeout_ms);
                if (waitResult != WAIT_OBJECT_0) {
                    CancelIo(srv->pipe);
                    CloseHandle(ov.hEvent);
                    return NULL; /* timeout */
                }
            } else if (err != ERROR_PIPE_CONNECTED) {
                CloseHandle(ov.hEvent);
                return NULL;
            }
        }
        CloseHandle(ov.hEvent);
    } else {
        /* Blocking: ConnectNamedPipe waits indefinitely */
        BOOL connected = ConnectNamedPipe(srv->pipe, NULL);
        if (!connected && GetLastError() != ERROR_PIPE_CONNECTED)
            return NULL;
    }

    /* Transfer pipe handle to connection object.
     * Create a new pipe instance for the server to accept again. */
    MdIpcConn *conn = calloc(1, sizeof(MdIpcConn));
    if (!conn) {
        DisconnectNamedPipe(srv->pipe);
        return NULL;
    }

    conn->pipe = srv->pipe;
    conn->connected = true;
    conn->is_server = true;

    /* Create a new pipe instance for the next accept */
    srv->pipe = ipc_create_named_pipe(
        srv->path,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED);

    return conn;
}

const char *md_ipc_server_path(const MdIpcServer *srv) {
    return srv ? srv->path : NULL;
}

void md_ipc_server_destroy(MdIpcServer *srv) {
    if (!srv) return;
    if (srv->pipe != INVALID_HANDLE_VALUE)
        CloseHandle(srv->pipe);
    free(srv);
}

/* ── Client API ──────────────────────────────────────────────── */

MdIpcConn *md_ipc_connect(const char *name, uint32_t timeout_ms) {
    if (!md_ipc_name_is_valid(name)) return NULL;

    char path[MD_IPC_PATH_MAX];
    if (!ipc_build_path(name, path, sizeof(path))) return NULL;

    /* Wait for the pipe to become available */
    DWORD wait_ms = (timeout_ms > 0) ? timeout_ms : NMPWAIT_WAIT_FOREVER;
    if (!WaitNamedPipeA(path, wait_ms)) {
        MD_LOG_I("pipe '%s' not available: %lu", path, GetLastError());
        return NULL;
    }

    /* Open the pipe */
    HANDLE pipe = CreateFileA(
        path,
        GENERIC_READ | GENERIC_WRITE,
        0,              /* no sharing */
        NULL,           /* default security */
        OPEN_EXISTING,
        0,              /* default attributes */
        NULL);

    if (pipe == INVALID_HANDLE_VALUE)
        return NULL;

    /* Set pipe to byte mode (should already be, but be explicit) */
    DWORD mode = PIPE_READMODE_BYTE;
    SetNamedPipeHandleState(pipe, &mode, NULL, NULL);

    MdIpcConn *conn = calloc(1, sizeof(MdIpcConn));
    if (!conn) {
        CloseHandle(pipe);
        return NULL;
    }

    conn->pipe = pipe;
    conn->connected = true;
    return conn;
}

/* ── Connection I/O ──────────────────────────────────────────── */

int md_ipc_send(MdIpcConn *conn, const void *data, size_t len) {
    if (!conn || !conn->connected || !data) return -1;
    if (len > MD_IPC_MAX_MSG) return -1; /* protocol limit */

    const uint8_t *p = (const uint8_t *)data;
    size_t remaining = len;

    while (remaining > 0) {
        DWORD written = 0;
        DWORD to_write = (DWORD)(remaining > MAXDWORD ? MAXDWORD : remaining);
        if (!WriteFile(conn->pipe, p, to_write, &written, NULL)) {
            conn->connected = false;
            return -1;
        }
        p += written;
        remaining -= written;
    }

    return 0;
}

int md_ipc_recv(MdIpcConn *conn, void *buf, size_t buf_len,
                uint32_t timeout_ms) {
    if (!conn || !conn->connected || !buf || buf_len == 0) return -1;

    /* Timeout handling via overlapped read */
    if (timeout_ms > 0) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
        if (!ov.hEvent) return -1;

        DWORD bytesRead = 0;
        DWORD to_read = (DWORD)(buf_len > MAXDWORD ? MAXDWORD : buf_len);
        BOOL success = ReadFile(conn->pipe, buf, to_read, &bytesRead, &ov);

        if (!success) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                DWORD waitResult = WaitForSingleObject(ov.hEvent, timeout_ms);
                if (waitResult != WAIT_OBJECT_0) {
                    CancelIo(conn->pipe);
                    CloseHandle(ov.hEvent);
                    return -1; /* timeout */
                }
                if (!GetOverlappedResult(conn->pipe, &ov, &bytesRead, FALSE)) {
                    CancelIo(conn->pipe);
                    CloseHandle(ov.hEvent);
                    conn->connected = false;
                    return -1;
                }
            } else if (err == ERROR_BROKEN_PIPE) {
                CloseHandle(ov.hEvent);
                conn->connected = false;
                return 0; /* peer disconnected */
            } else {
                CloseHandle(ov.hEvent);
                conn->connected = false;
                return -1;
            }
        }

        CloseHandle(ov.hEvent);
        return (int)bytesRead;
    }

    /* Blocking read */
    DWORD bytesRead = 0;
    DWORD to_read = (DWORD)(buf_len > MAXDWORD ? MAXDWORD : buf_len);
    if (!ReadFile(conn->pipe, buf, to_read, &bytesRead, NULL)) {
        DWORD err = GetLastError();
        if (err == ERROR_BROKEN_PIPE) {
            conn->connected = false;
            return 0;
        }
        conn->connected = false;
        return -1;
    }

    return (int)bytesRead;
}

bool md_ipc_is_connected(const MdIpcConn *conn) {
    return conn ? conn->connected : false;
}

void md_ipc_close(MdIpcConn *conn) {
    if (!conn) return;
    if (conn->pipe != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(conn->pipe);
        if (conn->is_server)
            DisconnectNamedPipe(conn->pipe);
        CloseHandle(conn->pipe);
    }
    free(conn);
}

#endif /* _WIN32 */
