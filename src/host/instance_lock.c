#include "instance_lock.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#include <aclapi.h>

static bool private_file(HANDLE file, PSID user) {
    PSID owner = NULL;
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION |
        DACL_SECURITY_INFORMATION, &owner, NULL, &acl, NULL, &sd) != ERROR_SUCCESS)
        return false;
    void *entry = NULL;
    bool ok = owner && EqualSid(owner, user) && acl && acl->AceCount == 1 && GetAce(acl, 0, &entry);
    if (ok) {
        ACCESS_ALLOWED_ACE *ace = entry;
        ok = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
            EqualSid(&ace->SidStart, user);
    }
    LocalFree(sd);
    return ok;
}

static bool lock_acquire(HostInstanceLock *lock, bool *busy, bool recovery) {
    wchar_t path[32768], suffix[64];
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", path, 32768);
    if (len < 3 || len > 32680 || path[1] != L':' || path[2] != L'\\') return false;
    DWORD session;
    if (!recovery && !ProcessIdToSessionId(GetCurrentProcessId(), &session)) return false;

    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, NULL, 0, &bytes);
    TOKEN_USER *user = bytes ? malloc(bytes) : NULL;
    wchar_t *sid = NULL;
    bool ok = user && GetTokenInformation(token, TokenUser, user, bytes, &bytes)
        && ConvertSidToStringSidW(user->User.Sid, &sid);
    CloseHandle(token);
    if (!ok) { free(user); return false; }
    wchar_t acl[256];
    swprintf(acl, 256, L"O:%lsD:P(A;;GA;;;%ls)", sid, sid);
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl, SDDL_REVISION_1, &sd, NULL)) {
        free(user);
        return false;
    }
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};

    wcscat(path, L"\\metadesk");
    if (CreateDirectoryW(path, &sa) || GetLastError() == ERROR_ALREADY_EXISTS) {
        HANDLE dir = INVALID_HANDLE_VALUE;
        if (recovery) {
            dir = CreateFileW(path, FILE_READ_ATTRIBUTES | READ_CONTROL,
                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        }
        DWORD attrs = GetFileAttributesW(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
            !(attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
            (!recovery || (dir != INVALID_HANDLE_VALUE && private_file(dir, user->User.Sid)))) {
            if (recovery) wcscpy(suffix, L"\\host-files.lock");
            else swprintf(suffix, 64, L"\\host-%lu.lock", (unsigned long)session);
            wcscat(path, suffix);
            HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, &sa,
                OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
            if (file == INVALID_HANDLE_VALUE) {
                *busy = GetLastError() == ERROR_SHARING_VIOLATION;
            } else {
                BY_HANDLE_FILE_INFORMATION info;
                if (GetFileInformationByHandle(file, &info) &&
                    !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
                    info.nNumberOfLinks == 1 && private_file(file, user->User.Sid))
                    lock->handle = file;
                else
                    CloseHandle(file);
            }
        }
        if (dir != INVALID_HANDLE_VALUE) CloseHandle(dir);
    }
    LocalFree(sd);
    free(user);
    return lock->handle != NULL;
}

void *host_instance_lock_files(void) {
    HostInstanceLock lock = {0};
    bool busy = false;
    return lock_acquire(&lock, &busy, true) ? lock.handle : NULL;
}

void host_instance_unlock(HostInstanceLock *lock) {
    if (lock->handle) CloseHandle(lock->handle);
    lock->handle = NULL;
}
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <Security/AuthSession.h>
#endif

static bool private_entry(int fd, bool directory) {
    struct stat st;
    return fstat(fd, &st) == 0 && st.st_uid == geteuid() &&
        !(st.st_mode & 077) &&
        (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) && st.st_nlink == 1);
}

#ifdef MD_TEST_INSTANCE_LOCK
/* Walk from / so O_NOFOLLOW applies to ancestors as well as the leaf. */
static int open_test_runtime(const char *path, int flags) {
    if (path[0] != '/') return -1;
    char *copy = strdup(path);
    if (!copy) return -1;
    int fd = open("/", flags);
    char *save = NULL;
    for (char *part = strtok_r(copy, "/", &save); fd >= 0 && part;
         part = strtok_r(NULL, "/", &save)) {
        int next = strcmp(part, ".") && strcmp(part, "..") ? openat(fd, part, flags) : -1;
        close(fd);
        fd = next;
    }
    free(copy);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) != 0 || st.st_uid != geteuid() ||
                    (st.st_mode & 07777) != 0700)) {
        close(fd);
        fd = -1;
    }
    return fd;
}
#endif

static bool lock_acquire(HostInstanceLock *lock, bool *busy) {
    char name[128] = "host-default.lock";
#ifdef __APPLE__
    char runtime[4096];
    size_t len = confstr(_CS_DARWIN_USER_TEMP_DIR, runtime, sizeof(runtime));
    if (!len || len > sizeof(runtime)) return false;
    SecuritySessionId session;
    SessionAttributeBits attrs;
    if (SessionGetInfo(callerSecuritySession, &session, &attrs) == 0)
        snprintf(name, sizeof(name), "host-%lu.lock", (unsigned long)session);
    const char *dir = runtime;
#else
    const char *dir = getenv("XDG_RUNTIME_DIR");
    const char *session = getenv("XDG_SESSION_ID");
    /* Without a desktop session ID, conservatively share one user lock. */
    if (session && *session) {
        if (strlen(session) > 100 || strspn(session,
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(session))
            return false;
        snprintf(name, sizeof(name), "host-session-%s.lock", session);
    }
#endif
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int parent, child = -1, fd = -1;
#ifdef MD_TEST_INSTANCE_LOCK
    const char *test_dir = getenv("MD_TEST_INSTANCE_LOCK_DIR");
    if (test_dir)
        parent = open_test_runtime(test_dir, flags);
    else
#endif
    {
        if (!dir || dir[0] != '/') return false;
        parent = open(dir, flags);
    }
    if (parent < 0 || !private_entry(parent, true)) goto done;
    if (mkdirat(parent, "metadesk", 0700) != 0 && errno != EEXIST) goto done;
    child = openat(parent, "metadesk", flags);
    if (child < 0 || !private_entry(child, true)) goto done;
    fd = openat(child, name, O_CREAT | O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd < 0 || !private_entry(fd, false)) goto done;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        lock->fd = fd;
        lock->dir_fd = child;
        fd = child = -1;
    } else {
        *busy = errno == EWOULDBLOCK || errno == EAGAIN;
    }
done:
    if (fd >= 0) close(fd);
    if (child >= 0) close(child);
    if (parent >= 0) close(parent);
    return lock->fd >= 0;
}

void host_instance_unlock(HostInstanceLock *lock) {
    if (lock->fd >= 0) close(lock->fd);
    if (lock->dir_fd >= 0) close(lock->dir_fd);
    lock->fd = lock->dir_fd = -1;
}
#endif

bool host_instance_lock(HostInstanceLock *lock, bool enabled) {
#ifdef _WIN32
    lock->handle = NULL;
#else
    lock->fd = lock->dir_fd = -1;
#endif
    bool busy = false;
    #ifdef _WIN32
    if (!enabled || lock_acquire(lock, &busy, false)) return true;
#else
    if (!enabled || lock_acquire(lock, &busy)) return true;
#endif
    fprintf(stderr, "ERROR: %s\n", busy
        ? "another capability-enabled host is running in this desktop session"
        : "cannot acquire a private capability host lock in the per-user runtime directory");
    return false;
}
