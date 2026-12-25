/* Capability host instance lock: one capability-enabled host per desktop
 * session (Windows exclusive-share file, POSIX flock), fail-closed, reclaimed
 * on release without unlinking. Each run uses a private runtime directory. */
#include "../src/host/instance_lock.h"
#include "md_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <process.h>
#define dup _dup
#define dup2 _dup2
#define fileno _fileno
#define close _close
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define BUSY "another capability-enabled host is running in this desktop session"
#define UNSAFE "cannot acquire a private capability host lock"

static char runtime[1024];

/* Run one acquisition with stderr captured, so the test can tell a refused
 * second host (busy) from a fail-closed unsafe runtime directory. */
static bool lock_captured(HostInstanceLock *lock, char *diag, size_t cap) {
    FILE *sink = tmpfile();
    MD_CHECK(sink != NULL);
    fflush(stderr);
    int saved = dup(fileno(stderr));
    MD_CHECK(saved >= 0 && dup2(fileno(sink), fileno(stderr)) >= 0);
    bool ok = host_instance_lock(lock, true);
    fflush(stderr);
    MD_CHECK(dup2(saved, fileno(stderr)) >= 0);
    close(saved);
    rewind(sink);
    size_t n = fread(diag, 1, cap - 1, sink);
    diag[n] = '\0';
    fclose(sink);
    return ok;
}

static bool held(const HostInstanceLock *lock) {
#ifdef _WIN32
    return lock->handle != NULL;
#else
    return lock->fd >= 0 && lock->dir_fd >= 0;
#endif
}

static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    /* Updates both the CRT and the Win32 environment inherited by children. */
    MD_CHECK(_putenv_s(name, value) == 0);
#else
    MD_CHECK(setenv(name, value, 1) == 0);
#endif
}

static bool lock_file_exists(void) {
    char path[1200];
#ifdef _WIN32
    DWORD session = 0;
    MD_CHECK(ProcessIdToSessionId(GetCurrentProcessId(), &session));
    snprintf(path, sizeof(path), "%s\\metadesk\\host-%lu.lock", runtime, (unsigned long)session);
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
#else
    snprintf(path, sizeof(path), "%s/metadesk/host-session-md-lock-test.lock", runtime);
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 077) == 0;
#endif
}

/* A second process (a second host) is refused while the lock is held and
 * succeeds after release. Exit status: 0 acquired, 1 refused. */
static int probe_child(const char *self) {
#ifdef _WIN32
    fflush(stderr);
    return (int)_spawnl(_P_WAIT, self, self, "--probe", NULL);
#else
    (void)self;
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        HostInstanceLock lock;
        _exit(host_instance_lock(&lock, true) ? 0 : 1);
    }
    int status = 0;
    MD_CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    return WEXITSTATUS(status);
#endif
}

static int probe_captured(const char *self, char *diag, size_t cap) {
    FILE *sink = tmpfile();
    MD_CHECK(sink != NULL);
    fflush(stderr);
    int saved = dup(fileno(stderr));
    MD_CHECK(saved >= 0 && dup2(fileno(sink), fileno(stderr)) >= 0);
    int rc = probe_child(self);
    MD_CHECK(dup2(saved, fileno(stderr)) >= 0);
    close(saved);
    rewind(sink);
    size_t n = fread(diag, 1, cap - 1, sink);
    diag[n] = '\0';
    fclose(sink);
    return rc;
}

static void make_runtime(void) {
#ifdef _WIN32
    char base[MAX_PATH], name[MAX_PATH];
    MD_CHECK(GetTempPathA(MAX_PATH, base) && GetTempFileNameA(base, "mdl", 0, name) && DeleteFileA(name));
    MD_CHECK(CreateDirectoryA(name, NULL));
    snprintf(runtime, sizeof(runtime), "%s", name);
    /* LOCALAPPDATA must be a native drive path such as C:\... */
    MD_CHECK(runtime[1] == ':' && runtime[2] == '\\');
    set_env("LOCALAPPDATA", runtime);
#else
    const char *tmp = getenv("TMPDIR");
    snprintf(runtime, sizeof(runtime), "%s/md-lock-XXXXXX", tmp && tmp[0] == '/' ? tmp : "/tmp");
    MD_CHECK(mkdtemp(runtime) != NULL);
    /* realpath(path, NULL) avoids the PATH_MAX buffer glibc's fortify checks demand. */
    char *real = realpath(runtime, NULL);
    MD_CHECK(real != NULL && strlen(real) < sizeof(runtime));
    if (real) snprintf(runtime, sizeof(runtime), "%s", real);
    free(real);
    set_env("XDG_RUNTIME_DIR", runtime);
    set_env("XDG_SESSION_ID", "md-lock-test");
#endif
}

static void remove_runtime(void) {
    char path[1200];
#ifdef _WIN32
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    snprintf(path, sizeof(path), "%s\\metadesk\\host-%lu.lock", runtime, (unsigned long)session);
    MD_CHECK(DeleteFileA(path));
    snprintf(path, sizeof(path), "%s\\metadesk\\host-files.lock", runtime);
    MD_CHECK(DeleteFileA(path));
    snprintf(path, sizeof(path), "%s\\metadesk", runtime);
    MD_CHECK(RemoveDirectoryA(path));
    MD_CHECK(RemoveDirectoryA(runtime));
#else
    snprintf(path, sizeof(path), "%s/metadesk/host-session-md-lock-test.lock", runtime);
    MD_CHECK(unlink(path) == 0);
    snprintf(path, sizeof(path), "%s/metadesk", runtime);
    MD_CHECK(rmdir(path) == 0);
    MD_CHECK(rmdir(runtime) == 0);
#endif
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--probe")) {
        HostInstanceLock lock;
        return host_instance_lock(&lock, true) ? 0 : 1;
    }
    char diag[512];
    make_runtime();

    /* Policy-free hosts never take the lock. */
    HostInstanceLock off;
    MD_CHECK(host_instance_lock(&off, false) && !held(&off));
    host_instance_unlock(&off);

    HostInstanceLock first, second, again;
    MD_CHECK(lock_captured(&first, diag, sizeof(diag)) && held(&first) && !diag[0]);
    MD_CHECK(lock_file_exists());

    /* A second capability-enabled host is refused as busy, not as unsafe. */
    MD_CHECK(!lock_captured(&second, diag, sizeof(diag)) && !held(&second));
    MD_CHECK(strstr(diag, BUSY) && !strstr(diag, UNSAFE));
    host_instance_unlock(&second); /* releasing a refused lock is a no-op */
    MD_CHECK(held(&first));
    MD_CHECK(probe_captured(argv[0], diag, sizeof(diag)) == 1 && strstr(diag, BUSY));

    /* Release reclaims without unlinking; the next host acquires it. */
    host_instance_unlock(&first);
    MD_CHECK(!held(&first) && lock_file_exists());
    MD_CHECK(probe_captured(argv[0], diag, sizeof(diag)) == 0 && !diag[0]);
    MD_CHECK(lock_captured(&again, diag, sizeof(diag)) && held(&again) && !diag[0]);
    host_instance_unlock(&again);
    host_instance_unlock(&again);
    MD_CHECK(!held(&again));

#ifdef _WIN32
    /* The per-user file-recovery lease is exclusive across holders too. */
    void *recovery = host_instance_lock_files();
    MD_CHECK(recovery != NULL);
    MD_CHECK(host_instance_lock_files() == NULL);
    CloseHandle(recovery);
    recovery = host_instance_lock_files();
    MD_CHECK(recovery != NULL);
    CloseHandle(recovery);
    /* Fail closed on a non-native runtime path, diagnosed as unsafe. */
    set_env("LOCALAPPDATA", "relative\\appdata");
#else
    set_env("XDG_RUNTIME_DIR", "relative/runtime");
#endif
    HostInstanceLock unsafe;
    MD_CHECK(!lock_captured(&unsafe, diag, sizeof(diag)) && !held(&unsafe));
    MD_CHECK(strstr(diag, UNSAFE) && !strstr(diag, BUSY));

    remove_runtime();
    if (!atomic_load(&md_test_failures))
        puts("PASS: instance lock refuses a second host (same process and child), "
             "re-locks after release without unlinking, and fails closed on an unsafe path");
    return md_test_report();
}
