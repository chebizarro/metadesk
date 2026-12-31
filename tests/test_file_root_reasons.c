/* md-jt4e: a refused file root names the check that failed and the value it
 * observed, both from the backend and in the host's startup log line. */
#include "../src/host/file_root.h"
#include "md_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <membership.h>
#include <sys/acl.h>
#endif
#endif

#define PATH_CAP 1024

static char logged[8][64 + 33 + FILE_ROOT_WHY_MAX];
static size_t log_count;

static void capture(const char *line) {
    if (log_count < 8) snprintf(logged[log_count++], sizeof(logged[0]), "%s", line);
}

static const char *join(const char *base, const char *name, char out[PATH_CAP]) {
    MD_CHECK(snprintf(out, PATH_CAP, "%s/%s", base, name) < PATH_CAP);
    return out;
}

static void expect_pin(const char *path, HostFileDirection d, const char *want) {
    char why[FILE_ROOT_WHY_MAX] = "";
    FileRoot *r = file_root_pin(path, d, why);
    MD_CHECK(!r);
    file_root_close(r);
    char msg[PATH_CAP + 2 * FILE_ROOT_WHY_MAX];
    snprintf(msg, sizeof(msg), "%s root %s: want \"%s\", got \"%s\"",
             d == HOST_FILE_READ ? "read" : "write", path, want, why);
    MD_CHECK_MSG(strstr(why, want) != NULL, msg);
    fprintf(stderr, "  %s %s: %s\n", d == HOST_FILE_READ ? "read" : "write", path, why);
}

static void expect_log(const char *want) {
    bool found = false;
    for (size_t i = 0; i < log_count; ++i) found |= strstr(logged[i], want) != NULL;
    char msg[2 * FILE_ROOT_WHY_MAX];
    snprintf(msg, sizeof(msg), "no startup line contains \"%s\" (%zu lines)", want, log_count);
    MD_CHECK_MSG(found, msg);
}

static MdCapabilityPolicy policy_for(uint32_t enabled, const char *read, const char *write,
                                     const char *write_id) {
    MdCapabilityPolicy p = { .enabled = enabled };
    if (read) {
        p.read_count = 1;
        strcpy(p.read_roots[0].id, "export");
        snprintf(p.read_roots[0].path, MD_POLICY_PATH_MAX, "%s", read);
    }
    if (write) {
        p.write_count = 1;
        snprintf(p.write_roots[0].id, sizeof(p.write_roots[0].id), "%s", write_id);
        snprintf(p.write_roots[0].path, MD_POLICY_PATH_MAX, "%s", write);
    }
    return p;
}

static void start_service(const MdCapabilityPolicy *p, const HostInstanceLock *lock) {
    log_count = 0;
    host_files_destroy(host_files_create(p, 1, lock));
}

#define BOTH (MD_FEATURE_FILES_READ | MD_FEATURE_FILES_WRITE)

#ifdef _WIN32
static TOKEN_USER *token_user(void) {
    HANDLE token;
    DWORD bytes = 0;
    MD_CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    GetTokenInformation(token, TokenUser, NULL, 0, &bytes);
    TOKEN_USER *user = malloc(bytes);
    MD_CHECK(user && GetTokenInformation(token, TokenUser, user, bytes, &bytes));
    CloseHandle(token);
    return user;
}

/* extra is appended to the user's protected full-access DACL. */
static void make_dir(const char *path, const char *sddl_extra) {
    TOKEN_USER *user = token_user();
    char *sid, sddl[512];
    MD_CHECK(ConvertSidToStringSidA(user->User.Sid, &sid));
    if (!strcmp(sddl_extra, "null"))
        snprintf(sddl, sizeof(sddl), "O:%sD:NO_ACCESS_CONTROL", sid);
    else
        snprintf(sddl, sizeof(sddl), "O:%sD:P(A;;FA;;;%s)%s", sid, sid, sddl_extra);
    LocalFree(sid);
    free(user);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, FALSE};
    MD_CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1,
                                                                  &sa.lpSecurityDescriptor, NULL));
    MD_CHECK(CreateDirectoryA(path, &sa));
    LocalFree(sa.lpSecurityDescriptor);
}

static void remove_tree(const char *dir) {
    char pattern[PATH_CAP], path[PATH_CAP];
    WIN32_FIND_DATAA entry;
    HANDLE scan = FindFirstFileA(join(dir, "*", pattern), &entry);
    if (scan != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(entry.cFileName, ".") || !strcmp(entry.cFileName, "..")) continue;
            join(dir, entry.cFileName, path);
            if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileA(path);
            else {
                if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) remove_tree(path);
                else RemoveDirectoryA(path);
            }
        } while (FindNextFileA(scan, &entry));
        FindClose(scan);
    }
    RemoveDirectoryA(dir);
}

int main(void) {
    host_files_test_log = capture;
    char cwd[MAX_PATH], native[MAX_PATH], base[MAX_PATH], a[PATH_CAP], b[PATH_CAP], cmd[3 * PATH_CAP];
    DWORD n = GetCurrentDirectoryA(MAX_PATH, cwd);
    if (!n || n >= MAX_PATH || !GetTempFileNameA(cwd, "mdr", 0, native) || !DeleteFileA(native)) return 1;
    make_dir(native, "");
    strcpy(base, native);
    for (char *p = base; *p; ++p) if (*p == '\\') *p = '/';

    expect_pin("relative/dir", HOST_FILE_WRITE, "path is not an absolute drive path");
    expect_pin("C:/", HOST_FILE_WRITE, "a drive root cannot be a file root");
    expect_pin(join(base, "missing", a), HOST_FILE_WRITE, "path component 'missing' does not exist");

    make_dir(join(base, "private", a), "");
    /* Junctions need neither Developer Mode nor the symlink privilege. */
    snprintf(cmd, sizeof(cmd), "cmd /c mklink /J \"%s\\junction\" \"%s\\private\" >NUL", native, native);
    MD_CHECK(system(cmd) == 0);
    expect_pin(join(base, "junction", a), HOST_FILE_WRITE,
               "path component 'junction' is a reparse point");

    make_dir(join(base, "everyone-read", a), "(A;;FR;;;WD)");
    expect_pin(a, HOST_FILE_WRITE, "DACL entry 1 grants S-1-1-0 access");
    expect_pin(a, HOST_FILE_WRITE, "write roots may grant access only to the host user");
    make_dir(join(base, "everyone-write", a), "(A;;FA;;;WD)");
    expect_pin(a, HOST_FILE_READ, "DACL entry 1 lets S-1-1-0 modify it");
    make_dir(join(base, "null-dacl", a), "null");
    expect_pin(a, HOST_FILE_WRITE, "NULL DACL");
    /* TrustedInstaller owns the system directory. */
    expect_pin("C:/Windows", HOST_FILE_WRITE, "owner S-1-5-80-");
    expect_pin("C:/Windows", HOST_FILE_WRITE, "is not the host user S-1-5-");

    make_dir(join(base, "runtime", a), "");
    MD_CHECK(snprintf(a, sizeof(a), "%s\\runtime", native) < (int)sizeof(a)); /* needs X:\ form */
    MD_CHECK(SetEnvironmentVariableA("LOCALAPPDATA", a));
    HostInstanceLock lock = {0};
    MD_CHECK(host_instance_lock(&lock, true));
    make_dir(join(base, "export", a), "");
    make_dir(join(a, "drop", b), "");
    MdCapabilityPolicy p = policy_for(BOTH, a, b, "drop");
    start_service(&p, &lock);
    expect_log("host[files]: write root 'drop' disabled: it overlaps read root 'export'");
    p = policy_for(BOTH, NULL, join(base, "everyone-read", a), "shared");
    start_service(&p, &lock);
    expect_log("host[files]: write root 'shared' disabled: DACL entry 1 grants S-1-1-0 access");
    host_instance_unlock(&lock);
    remove_tree(base);
    return md_test_report();
}

#else

static void make_dir(const char *path, mode_t mode) {
    MD_CHECK(mkdir(path, 0700) == 0 && chmod(path, mode) == 0);
}

static void remove_tree(const char *dir) {
    char cmd[PATH_CAP + 16];
    snprintf(cmd, sizeof(cmd), "chmod -R u+rwx '%s' && rm -rf '%s'", dir, dir);
    MD_CHECK(system(cmd) == 0);
}

#ifdef __APPLE__
static void add_acl(const char *path) {
    acl_t acl = acl_init(1);
    acl_entry_t entry;
    acl_permset_t perms;
    uuid_t everyone;
    MD_CHECK(acl && mbr_gid_to_uuid(12, everyone) == 0 && acl_create_entry(&acl, &entry) == 0 &&
             acl_set_tag_type(entry, ACL_EXTENDED_DENY) == 0 && acl_set_qualifier(entry, everyone) == 0 &&
             acl_get_permset(entry, &perms) == 0 && acl_add_perm(perms, ACL_DELETE) == 0 &&
             acl_set_permset(entry, perms) == 0 && acl_set_file(path, ACL_TYPE_EXTENDED, acl) == 0);
    acl_free(acl);
}
#endif

static MdMcpCode try_open(FileRoot *root) {
    FileTransfer *f = NULL;
    uint64_t size = 0;
    MdMcpCode code = file_root_open(root, "fixture", NULL, &f, &size);
    MD_CHECK(file_root_dispose(f));
    return code;
}

static void runtime_checks(const char *base) {
    char parent[PATH_CAP], moved[PATH_CAP], path[PATH_CAP], file[PATH_CAP];
    make_dir(join(base, "parent", parent), 0700);
    make_dir(join(parent, "export", path), 0700);
    int fd = open(join(path, "fixture", file), O_WRONLY | O_CREAT | O_EXCL, 0600);
    MD_CHECK(fd >= 0 && close(fd) == 0);
    FileRoot *r = file_root_pin(path, HOST_FILE_READ, NULL);
    MD_CHECK(r && try_open(r) == MD_MCP_OK);
    if (!r) return;

    /* An intermediate symlink can resolve to the very same inode. Reject
     * the alias anyway; testing only the final path identity is insufficient. */
    MD_CHECK(rename(parent, join(base, "parent-moved", moved)) == 0);
    MD_CHECK(symlink(moved, parent) == 0);
    MD_CHECK(try_open(r) == MD_MCP_UNAVAILABLE && !file_root_ready(r));
    MD_CHECK(unlink(parent) == 0 && rename(moved, parent) == 0);
    MD_CHECK(try_open(r) == MD_MCP_OK && file_root_ready(r));

    MD_CHECK(chmod(path, 0770) == 0);
    MD_CHECK(try_open(r) == MD_MCP_UNAVAILABLE && !file_root_ready(r));
    MD_CHECK(chmod(path, 0700) == 0);
    MD_CHECK(try_open(r) == MD_MCP_OK && file_root_ready(r));
#ifdef __APPLE__
    add_acl(path);
    MD_CHECK(try_open(r) == MD_MCP_UNAVAILABLE && !file_root_ready(r));
    acl_t none = acl_init(0);
    MD_CHECK(none && acl_set_file(path, ACL_TYPE_EXTENDED, none) == 0);
    acl_free(none);
    MD_CHECK(try_open(r) == MD_MCP_OK && file_root_ready(r));
#endif
    file_root_close(r);
}

int main(void) {
    host_files_test_log = capture;
    char temp[] = "file-root-reasons.XXXXXX", a[PATH_CAP], b[PATH_CAP];
    MD_CHECK(mkdtemp(temp));
    char *base = realpath(temp, NULL);
    MD_CHECK(base);
    if (!base) return md_test_report();
    bool root = geteuid() == 0;
    runtime_checks(base);

    expect_pin("relative/dir", HOST_FILE_WRITE, "path is not absolute");
    expect_pin("/", HOST_FILE_WRITE, "the filesystem root / cannot be a file root");
    expect_pin(join(base, "missing", a), HOST_FILE_WRITE, "cannot open path component 'missing': ");

    make_dir(join(base, "private", a), 0700);
    MD_CHECK(symlink("private", join(base, "link", b)) == 0);
    expect_pin(b, HOST_FILE_WRITE, "path component 'link' is a symbolic link");
    int fd = open(join(base, "file", b), O_WRONLY | O_CREAT | O_EXCL, 0600);
    MD_CHECK(fd >= 0 && close(fd) == 0);
    expect_pin(b, HOST_FILE_WRITE, "path component 'file' is not a directory");
    MD_CHECK(snprintf(b, sizeof(b), "%s/./private", base) < (int)sizeof(b));
    expect_pin(b, HOST_FILE_WRITE, "path has an empty, '.' or '..' component");

    make_dir(join(base, "open", a), 0755);
    expect_pin(a, HOST_FILE_WRITE, "mode 0755 allows group or other access; write roots need 0700");
    make_dir(join(base, "group-write", a), 0775);
    expect_pin(a, HOST_FILE_READ, "mode 0775 lets group or other write; read roots must not");

    if (!root) {
        char why[FILE_ROOT_WHY_MAX] = "";
        FileRoot *r = file_root_pin("/usr", HOST_FILE_WRITE, why);
        MD_CHECK(!r);
        file_root_close(r);
        if (strstr(why, "filesystem")) fprintf(stderr, "  /usr owner check not reached: %s\n", why);
        else {
            char want[96];
            snprintf(want, sizeof(want), "owner uid 0 is not the host user (uid %u)", (unsigned)geteuid());
            expect_pin("/usr", HOST_FILE_WRITE, want);
        }
    }
#ifdef __APPLE__
    make_dir(join(base, "acl", a), 0700);
    add_acl(a);
    expect_pin(a, HOST_FILE_WRITE, "it carries an ACL (1 entry; see ls -led)");
    expect_pin(a, HOST_FILE_READ, "it carries an ACL (1 entry; see ls -led)");
    acl_t none = acl_init(0); /* the deny-delete entry would block cleanup */
    MD_CHECK(none && acl_set_file(a, ACL_TYPE_EXTENDED, none) == 0);
    acl_free(none);
#endif

    /* A second pin of a held write root. */
    FileRoot *held = file_root_pin(join(base, "private", a), HOST_FILE_WRITE, NULL);
    MD_CHECK(held != NULL);
    expect_pin(a, HOST_FILE_WRITE, "another process (a second host or desktop profile) holds its lock");
    file_root_close(held);

    /* Owner-only but read-only: pins, then the staging qualification fails. */
    if (!root) {
        make_dir(join(base, "read-only", a), 0500);
        char why[FILE_ROOT_WHY_MAX] = "";
        FileRoot *r = file_root_pin(a, HOST_FILE_WRITE, why);
        MD_CHECK(r != NULL && !why[0]);
        MD_CHECK(r && !file_root_recover(r, why));
        MD_CHECK_MSG(strstr(why, "cannot create a staging file in it: Permission denied"), why);
        fprintf(stderr, "  recover %s: %s\n", a, why);
        file_root_close(r);
    }

    /* The startup log line carries the same reasons, plus service-level ones. */
    int dir = open(base, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    HostInstanceLock lock = { .fd = openat(dir, "instance.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600), .dir_fd = dir };
    MD_CHECK(dir >= 0 && lock.fd >= 0 && flock(lock.fd, LOCK_EX | LOCK_NB) == 0);
    make_dir(join(base, "export", a), 0700);
    make_dir(join(a, "drop", b), 0700);
    MdCapabilityPolicy p = policy_for(BOTH, a, b, "drop");
    start_service(&p, &lock);
    expect_log("host[files]: write root 'drop' disabled: it overlaps read root 'export'");
    p = policy_for(BOTH, join(base, "group-write", a), join(base, "open", b), "open");
    start_service(&p, &lock);
    expect_log("host[files]: write root 'open' disabled: mode 0755 allows group or other access");
    expect_log("host[files]: read root 'export' disabled: mode 0775 lets group or other write");
    int recovery = open(base, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    MD_CHECK(recovery >= 0 && flock(recovery, LOCK_EX | LOCK_NB) == 0);
    p = policy_for(MD_FEATURE_FILES_WRITE, NULL, join(base, "private", a), "private");
    start_service(&p, &lock);
    expect_log("host[files]: write root 'private' disabled: another host process holds the per-user file recovery lock");
    close(recovery);
    close(lock.fd);
    close(dir);

    remove_tree(base);
    free(base);
    return md_test_report();
}
#endif
