/* Fixture directories, files and the host instance lock for the file and
 * clipboard stream loopbacks, on POSIX and Windows. Fixture paths use '/',
 * the capability policy's spelling of Windows roots ("C:/..."); the viewer's
 * spool uses the native separator, FX_SPOOL_SEP. */
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <aclapi.h>
#include <io.h>
#include <sddl.h>
#define FX_SPOOL_SEP '\\'
#define FX_BINARY O_BINARY
#else
#include <sys/file.h>
#define FX_SPOOL_SEP '/'
#define FX_BINARY 0
#endif

static void fx_join(char out[MD_POLICY_PATH_MAX], const char *dir, const char *leaf) {
    if (snprintf(out, MD_POLICY_PATH_MAX, "%s/%s", dir, leaf) >= MD_POLICY_PATH_MAX) abort();
}

/* The native spelling a desktop picker or clipboard hands the viewer. */
static void fx_native(char *path) {
    for (char *c = path; *c; ++c)
        if (*c == '/') *c = FX_SPOOL_SEP;
}

/* Owned by the current user with an owner-only ACL, as the host requires of
 * write roots (the default owner of an elevated token is Administrators). */
static void fx_mkdir(const char *path) {
#ifdef _WIN32
    HANDLE token;
    DWORD bytes = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) abort();
    GetTokenInformation(token, TokenUser, NULL, 0, &bytes);
    TOKEN_USER *user = malloc(bytes);
    if (!user || !GetTokenInformation(token, TokenUser, user, bytes, &bytes)) abort();
    CloseHandle(token);
    char *sid, sddl[256];
    if (!ConvertSidToStringSidA(user->User.Sid, &sid)) abort();
    snprintf(sddl, sizeof(sddl), "O:%sD:P(A;OICI;FA;;;%s)", sid, sid);
    LocalFree(sid);
    free(user);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, FALSE};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1,
                                                              &sa.lpSecurityDescriptor, NULL) ||
        !CreateDirectoryA(path, &sa)) abort();
    LocalFree(sa.lpSecurityDescriptor);
#else
    if (mkdir(path, 0700)) abort();
#endif
}

/* A new uniquely named directory below the working directory. */
static void fx_tempdir(char out[MD_POLICY_PATH_MAX], const char *name) {
    char cwd[MD_POLICY_PATH_MAX], leaf[64];
    if (!getcwd(cwd, sizeof(cwd))) abort();
    snprintf(leaf, sizeof(leaf), "%s.XXXXXX", name);
    fx_join(out, cwd, leaf);
#ifdef _WIN32
    for (char *c = out; *c; ++c)
        if (*c == '\\') *c = '/';
    if (_mktemp_s(out, strlen(out) + 1)) abort();
    fx_mkdir(out);
#else
    if (!mkdtemp(out)) abort();
#endif
}

static void fx_write(const char *path, const void *data, size_t len) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | FX_BINARY, 0600);
    if (fd < 0 || write(fd, data, (unsigned)len) != (int)len || close(fd)) abort();
}

static bool fx_same(const char *path, const void *want, size_t len) {
    uint8_t *got = malloc(len + 1);
    int fd = open(path, O_RDONLY | FX_BINARY);
    bool same = got && fd >= 0 && read(fd, got, (unsigned)len + 1) == (int)len && !memcmp(got, want, len);
    if (fd >= 0) close(fd);
    free(got);
    return same;
}

#ifdef _WIN32
static wchar_t *fx_saved_localappdata;
#endif

/* POSIX pins a private file; Windows uses the real lock under a private
 * LOCALAPPDATA for this fixture process. */
static void fx_lock(HostInstanceLock *lock, const char *dir) {
#ifdef _WIN32
    char native[MD_POLICY_PATH_MAX];
    memcpy(native, dir, strlen(dir) + 1);
    fx_native(native);
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", NULL, 0);
    if (len) {
        fx_saved_localappdata = malloc(len * sizeof(wchar_t));
        if (!fx_saved_localappdata || !GetEnvironmentVariableW(L"LOCALAPPDATA", fx_saved_localappdata, len)) abort();
    }
    if (!SetEnvironmentVariableA("LOCALAPPDATA", native) || !host_instance_lock(lock, true)) abort();
#else
    char path[MD_POLICY_PATH_MAX];
    fx_join(path, dir, "instance.lock");
    lock->dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    lock->fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (lock->fd < 0 || lock->dir_fd < 0 || flock(lock->fd, LOCK_EX | LOCK_NB)) abort();
#endif
}

static void fx_unlock(HostInstanceLock *lock, const char *dir) {
#ifdef _WIN32
    host_instance_unlock(lock);
    if (!SetEnvironmentVariableW(L"LOCALAPPDATA", fx_saved_localappdata)) abort();
    free(fx_saved_localappdata);
    fx_saved_localappdata = NULL;
    DWORD session;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) abort();
    char path[MD_POLICY_PATH_MAX], name[64];
    snprintf(name, sizeof(name), "metadesk/host-%lu.lock", (unsigned long)session);
    fx_join(path, dir, name);
    MD_CHECK(!unlink(path));
    fx_join(path, dir, "metadesk/host-files.lock");
    MD_CHECK(!unlink(path) || errno == ENOENT);
    fx_join(path, dir, "metadesk");
    MD_CHECK(!rmdir(path));
#else
    char path[MD_POLICY_PATH_MAX];
    fx_join(path, dir, "instance.lock");
    close(lock->fd);
    close(lock->dir_fd);
    unlink(path);
#endif
}

/* Only the owner can reach the directory: mode 0700, or on Windows a
 * protected DACL whose one ACE grants OWNER RIGHTS full access. */
static bool fx_private_dir(const char *path) {
#ifdef _WIN32
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL,
                              &dacl, NULL, &sd) != ERROR_SUCCESS) return false;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision;
    ACCESS_ALLOWED_ACE *ace = NULL;
    SID_IDENTIFIER_AUTHORITY creator = SECURITY_CREATOR_SID_AUTHORITY;
    PSID owner_rights = NULL;
    bool ok = GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_DACL_PROTECTED) &&
              dacl && dacl->AceCount == 1 && GetAce(dacl, 0, (void **)&ace) &&
              ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
              (ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS &&
              AllocateAndInitializeSid(&creator, 1, SECURITY_CREATOR_OWNER_RIGHTS_RID,
                                       0, 0, 0, 0, 0, 0, 0, &owner_rights) &&
              EqualSid((PSID)&ace->SidStart, owner_rights);
    if (owner_rights) FreeSid(owner_rights);
    LocalFree(sd);
    return ok;
#else
    struct stat st;
    return !stat(path, &st) && (st.st_mode & 0777) == 0700;
#endif
}
