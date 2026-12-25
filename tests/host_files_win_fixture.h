/* Path-based fixture setup only; service I/O is exercised through HostFiles. */
#include <windows.h>
#include <winioctl.h>
#include <sddl.h>
#include <aclapi.h>
#include <wchar.h>

typedef const char *FixtureDir;

static const char *fixture_path(FixtureDir dir, const char *name, char out[MAX_PATH]) {
    MD_CHECK(snprintf(out, MAX_PATH, "%s/%s", dir, name) < MAX_PATH);
    return out;
}

static SECURITY_ATTRIBUTES fixture_acl(bool private) {
    HANDLE token;
    DWORD bytes = 0;
    MD_CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    GetTokenInformation(token, TokenUser, NULL, 0, &bytes);
    TOKEN_USER *user = malloc(bytes);
    MD_CHECK(user && GetTokenInformation(token, TokenUser, user, bytes, &bytes));
    CloseHandle(token);
    char *sid;
    MD_CHECK(ConvertSidToStringSidA(user->User.Sid, &sid));
    char acl[256];
    snprintf(acl, sizeof(acl), "O:%sD:P(A;;FA;;;%s)%s", sid, sid, private ? "" : "(A;;FR;;;WD)");
    LocalFree(sid);
    free(user);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, FALSE};
    MD_CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorA(acl, SDDL_REVISION_1,
                                                                  &sa.lpSecurityDescriptor, NULL));
    return sa;
}

static void make_dir(const char *path, bool private) {
    SECURITY_ATTRIBUTES sa = fixture_acl(private);
    MD_CHECK(CreateDirectoryA(path, &sa));
    LocalFree(sa.lpSecurityDescriptor);
}

static void make_file(FixtureDir dir, const char *name, const char *value, int mode) {
    char path[MAX_PATH];
    SECURITY_ATTRIBUTES sa = fixture_acl(mode == 0600);
    HANDLE file = CreateFileA(fixture_path(dir, name, path), GENERIC_WRITE, 0, &sa,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    LocalFree(sa.lpSecurityDescriptor);
    DWORD n;
    MD_CHECK(file != INVALID_HANDLE_VALUE && WriteFile(file, value, (DWORD)strlen(value), &n, NULL) &&
             n == strlen(value) && CloseHandle(file));
}

static bool exists(FixtureDir dir, const char *name) {
    char path[MAX_PATH];
    return GetFileAttributesA(fixture_path(dir, name, path)) != INVALID_FILE_ATTRIBUTES;
}

static void expect_text(FixtureDir dir, const char *name, const char *value) {
    char path[MAX_PATH], buf[16];
    HANDLE file = CreateFileA(fixture_path(dir, name, path), GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD n;
    MD_CHECK(file != INVALID_HANDLE_VALUE && ReadFile(file, buf, sizeof(buf), &n, NULL) &&
             n == strlen(value) && !memcmp(buf, value, n) && CloseHandle(file));
}

static size_t stages(FixtureDir dir) {
    char path[MAX_PATH];
    WIN32_FIND_DATAA entry;
    HANDLE scan = FindFirstFileA(fixture_path(dir, ".metadesk-stage-*", path), &entry);
    if (scan == INVALID_HANDLE_VALUE) {
        MD_CHECK(GetLastError() == ERROR_FILE_NOT_FOUND);
        return 0;
    }
    size_t n = 1;
    while (FindNextFileA(scan, &entry)) ++n;
    MD_CHECK(GetLastError() == ERROR_NO_MORE_FILES && FindClose(scan));
    return n;
}

static void clear_directory(FixtureDir dir) {
    char path[MAX_PATH];
    WIN32_FIND_DATAA entry;
    HANDLE scan = FindFirstFileA(fixture_path(dir, "*", path), &entry);
    MD_CHECK(scan != INVALID_HANDLE_VALUE);
    if (scan == INVALID_HANDLE_VALUE) return;
    do {
        if (!strcmp(entry.cFileName, ".") || !strcmp(entry.cFileName, "..")) continue;
        fixture_path(dir, entry.cFileName, path);
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) clear_directory(path);
            MD_CHECK(RemoveDirectoryA(path));
        } else MD_CHECK(DeleteFileA(path));
    } while (FindNextFileA(scan, &entry));
    MD_CHECK(GetLastError() == ERROR_NO_MORE_FILES && FindClose(scan));
}

static void resize_file(FixtureDir dir, const char *name, size_t size) {
    char path[MAX_PATH];
    HANDLE file = CreateFileA(fixture_path(dir, name, path), GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER pos = {.QuadPart = (LONGLONG)size};
    MD_CHECK(file != INVALID_HANDLE_VALUE && SetFilePointerEx(file, pos, NULL, FILE_BEGIN) &&
             SetEndOfFile(file) && CloseHandle(file));
}

static void change_mtime(FixtureDir dir) {
    char path[MAX_PATH];
    HANDLE file = CreateFileA(fixture_path(dir, "change", path), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    FILETIME time = {1, 1};
    MD_CHECK(file != INVALID_HANDLE_VALUE && SetFileTime(file, NULL, NULL, &time) && CloseHandle(file));
}

static bool move_dir(FixtureDir from, const char *name, FixtureDir to, const char *new_name) {
    char a[MAX_PATH], b[MAX_PATH];
    return MoveFileA(fixture_path(from, name, a), fixture_path(to, new_name, b));
}

/* Junctions exercise native reparses without Developer Mode or symlink privilege. */
static void junction(const char *path, const char *target) {
    make_dir(path, true);
    HANDLE dir = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    wchar_t dos[MAX_PATH];
    MD_CHECK(MultiByteToWideChar(CP_ACP, 0, target, -1, dos, MAX_PATH));
    for (wchar_t *p = dos; *p; ++p) if (*p == L'/') *p = L'\\';
    struct {
        DWORD tag;
        WORD data_length, reserved;
        WORD substitute_offset, substitute_length, print_offset, print_length;
        wchar_t names[2 * MAX_PATH + 8];
    } data = {.tag = IO_REPARSE_TAG_MOUNT_POINT};
    swprintf(data.names, MAX_PATH + 4, L"\\??\\%ls", dos);
    data.substitute_length = (WORD)(wcslen(data.names) * sizeof(wchar_t));
    data.print_offset = data.substitute_length + sizeof(wchar_t);
    data.print_length = (WORD)(wcslen(dos) * sizeof(wchar_t));
    wcscpy(data.names + data.print_offset / sizeof(wchar_t), dos);
    data.data_length = 8 + data.print_offset + data.print_length + sizeof(wchar_t);
    DWORD bytes;
    MD_CHECK(dir != INVALID_HANDLE_VALUE && DeviceIoControl(dir, FSCTL_SET_REPARSE_POINT,
        &data, 8 + data.data_length, NULL, 0, &bytes, NULL) && CloseHandle(dir));
}

static void expect_private(FixtureDir dir, const char *name) {
    char path[MAX_PATH];
    HANDLE file = CreateFileA(fixture_path(dir, name, path), READ_CONTROL, FILE_SHARE_READ,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    PSID owner = NULL;
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    void *entry = NULL;
    SECURITY_DESCRIPTOR_CONTROL control;
    DWORD revision;
    bool ok = file != INVALID_HANDLE_VALUE &&
        GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, NULL, &acl, NULL, &sd) == ERROR_SUCCESS &&
        owner && acl && acl->AceCount == 1 && GetAce(acl, 0, &entry) &&
        GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_DACL_PROTECTED);
    if (ok) {
        ACCESS_ALLOWED_ACE *ace = entry;
        ok = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
            EqualSid(owner, &ace->SidStart) && ace->Mask == FILE_ALL_ACCESS;
    }
    MD_CHECK(ok);
    if (sd) LocalFree(sd);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
}
