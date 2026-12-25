#include "file_root.h"

#include <windows.h>
#include <winternl.h>
#include <aclapi.h>
#include <sddl.h>
#include <openssl/rand.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STAGE_PREFIX L".metadesk-stage-"
#define STAGE_NAME_SIZE (sizeof(STAGE_PREFIX) / sizeof(wchar_t) + 32)
#define DIR_ACCESS (FILE_TRAVERSE | FILE_READ_ATTRIBUTES | READ_CONTROL)
#define DIR_SHARE (FILE_SHARE_READ | FILE_SHARE_WRITE)

typedef NTSTATUS (NTAPI *CreateRelative)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
typedef NTSTATUS (NTAPI *SetInformation)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
    FILE_INFORMATION_CLASS);
typedef ULONG (NTAPI *StatusError)(NTSTATUS);

struct FileRoot {
    bool clipboard;
    CreateRelative create;
    SetInformation set_info;
    StatusError error;
    HANDLE *dirs;
    BY_HANDLE_FILE_INFORMATION *ids;
    size_t count;
    TOKEN_USER *user;
    PSECURITY_DESCRIPTOR private_sd;
    bool write;
    atomic_bool enabled;
};

struct FileTransfer {
    FileRoot *root;
    HANDLE dirs[HOST_FILE_DEPTH_MAX - 1];
    size_t count;
    HANDLE file;
    BY_HANDLE_FILE_INFORMATION identity;
    FILE_BASIC_INFO basic;
    wchar_t leaf[HOST_FILE_PATH_MAX + 1];
    bool staged;
};

static HANDLE parent(const FileTransfer *f) {
    return f->count ? f->dirs[f->count - 1] : f->root->dirs[f->root->count - 1];
}

static bool component(const wchar_t *name) {
    return *name && !wcspbrk(name, L"\\/:*?\"<>|") &&
        name[wcslen(name) - 1] != L'.' && name[wcslen(name) - 1] != L' ';
}

static HANDLE relative(FileRoot *r, HANDLE dir, const wchar_t *name, ACCESS_MASK access,
                       ULONG share, ULONG disposition, ULONG options, PSECURITY_DESCRIPTOR sd) {
    if (!component(name)) {
        SetLastError(ERROR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    USHORT bytes = (USHORT)(wcslen(name) * sizeof(wchar_t));
    UNICODE_STRING string = {bytes, bytes, (wchar_t *)name};
    OBJECT_ATTRIBUTES obj = {
        .Length = sizeof(obj), .RootDirectory = dir, .ObjectName = &string,
        .Attributes = OBJ_CASE_INSENSITIVE, .SecurityDescriptor = sd,
    };
    IO_STATUS_BLOCK io;
    HANDLE file;
    NTSTATUS status = r->create(&file, access | SYNCHRONIZE, &obj, &io, NULL,
        FILE_ATTRIBUTE_NORMAL, share, disposition,
        options | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (status >= 0) return file;
    SetLastError(r->error(status));
    return INVALID_HANDLE_VALUE;
}

static bool same(const BY_HANDLE_FILE_INFORMATION *a, const BY_HANDLE_FILE_INFORMATION *b) {
    return a->dwVolumeSerialNumber == b->dwVolumeSerialNumber &&
        a->nFileIndexHigh == b->nFileIndexHigh && a->nFileIndexLow == b->nFileIndexLow;
}

static bool info(HANDLE h, BY_HANDLE_FILE_INFORMATION *id, bool dir) {
    return GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, id) &&
        !(id->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        !!(id->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == dir &&
        (dir || id->nNumberOfLinks == 1);
}

static TOKEN_USER *current_user(void) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return NULL;
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, NULL, 0, &bytes);
    TOKEN_USER *user = bytes ? malloc(bytes) : NULL;
    if (user && !GetTokenInformation(token, TokenUser, user, bytes, &bytes)) {
        free(user);
        user = NULL;
    }
    CloseHandle(token);
    return user;
}

static bool trusted(PSID sid, PSID user) {
    return EqualSid(sid, user) || IsWellKnownSid(sid, WinLocalSystemSid) ||
        IsWellKnownSid(sid, WinBuiltinAdministratorsSid);
}

/* No other principal may mutate export directories. Drops additionally
 * disallow third-party access, and staging must have our exact private ACL.
 * Reject ACE forms we do not interpret rather than guessing their grants. */
static bool controlled(FileRoot *r, HANDLE file, bool stage) {
    PSID owner = NULL, user = r->user->User.Sid;
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION |
        DACL_SECURITY_INFORMATION, &owner, NULL, &acl, NULL, &sd) != ERROR_SUCCESS)
        return false;
    bool private = r->write || stage;
    bool ok = owner && acl && (private ? EqualSid(owner, user) : trusted(owner, user));
    if (ok && stage) {
        SECURITY_DESCRIPTOR_CONTROL control;
        DWORD revision;
        ok = acl->AceCount == 1 && GetSecurityDescriptorControl(sd, &control, &revision) &&
            (control & SE_DACL_PROTECTED);
    }
    for (DWORD i = 0; ok && i < acl->AceCount; ++i) {
        void *entry;
        if (!GetAce(acl, i, &entry)) { ok = false; break; }
        ACCESS_ALLOWED_ACE *ace = entry;
        if (!stage && ace->Header.AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) { ok = false; break; }
        if (stage) {
            ok = !ace->Header.AceFlags && EqualSid(&ace->SidStart, user) &&
                ace->Mask == FILE_ALL_ACCESS;
        } else if (!(ace->Header.AceFlags & INHERIT_ONLY_ACE)) {
            const DWORD mutation = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_DELETE_CHILD |
                FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | DELETE | WRITE_DAC | WRITE_OWNER |
                GENERIC_ALL | GENERIC_WRITE | MAXIMUM_ALLOWED;
            ok = private ? EqualSid(&ace->SidStart, user) :
                !(ace->Mask & mutation) || trusted(&ace->SidStart, user);
        }
    }
    LocalFree(sd);
    return ok;
}

static PSECURITY_DESCRIPTOR private_descriptor(PSID user) {
    wchar_t *sid = NULL, acl[256];
    if (!ConvertSidToStringSidW(user, &sid)) return NULL;
    swprintf(acl, 256, L"O:%lsD:P(A;;FA;;;%ls)", sid, sid);
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl, SDDL_REVISION_1, &sd, NULL))
        return NULL;
    return sd;
}

static HANDLE open_dir(FileRoot *r, HANDLE parent_dir, const wchar_t *name, bool inspect_acl) {
    ACCESS_MASK access = DIR_ACCESS & ~READ_CONTROL;
    if (inspect_acl) access = DIR_ACCESS | (r->write ? FILE_LIST_DIRECTORY : 0);
    return relative(r, parent_dir, name, access, DIR_SHARE, FILE_OPEN, FILE_DIRECTORY_FILE, NULL);
}

static bool utf16(const char *path, wchar_t *out, int cap) {
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, out, cap) != 0;
}

static FileRoot *pin_root(const char *path, HostFileDirection direction, bool clipboard) {
    wchar_t copy[MD_POLICY_PATH_MAX];
    if (!utf16(path, copy, MD_POLICY_PATH_MAX) ||
        !((copy[0] >= L'A' && copy[0] <= L'Z') || (copy[0] >= L'a' && copy[0] <= L'z')) ||
        copy[1] != L':' || copy[2] != L'/' || (!copy[3] && !clipboard)) return NULL;
    wchar_t drive[] = {copy[0], L':', L'\\', 0};
    if (GetDriveTypeW(drive) != DRIVE_FIXED) return NULL;
    size_t capacity = 2;
    for (const wchar_t *p = copy + 3; *p; ++p) if (*p == L'/') ++capacity;

    FileRoot *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->write = direction == HOST_FILE_WRITE;
    r->clipboard = clipboard;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    r->create = (CreateRelative)GetProcAddress(nt, "NtCreateFile");
    r->set_info = (SetInformation)GetProcAddress(nt, "NtSetInformationFile");
    r->error = (StatusError)GetProcAddress(nt, "RtlNtStatusToDosError");
    r->user = current_user();
    r->dirs = calloc(capacity, sizeof(*r->dirs));
    r->ids = calloc(capacity, sizeof(*r->ids));
    if (!r->create || !r->set_info || !r->error || !r->user || !r->dirs || !r->ids) goto fail;
    if (r->write && !(r->private_sd = private_descriptor(r->user->User.Sid))) goto fail;

    HANDLE h = CreateFileW(drive, FILE_TRAVERSE | FILE_READ_ATTRIBUTES, DIR_SHARE, NULL,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) goto fail;
    r->dirs[r->count++] = h;
    wchar_t fs[16], volume[128];
    DWORD len = GetFinalPathNameByHandleW(h, volume, 128, VOLUME_NAME_GUID);
    /* A SUBST drive may point to a directory, not a physical volume root. */
    if (!info(h, &r->ids[0], true) ||
        !GetVolumeInformationByHandleW(h, NULL, 0, NULL, NULL, NULL, fs, 16) ||
        wcscmp(fs, L"NTFS") || len < 13 || len >= 128 ||
        wcsncmp(volume, L"\\\\?\\Volume{", 11) || wcscmp(volume + len - 2, L"}\\")) goto fail;

    for (wchar_t *part = copy + 3; copy[3];) {
        wchar_t *slash = wcschr(part, L'/');
        if (slash) *slash = 0;
        h = open_dir(r, h, part, !clipboard && !slash);
        if (h == INVALID_HANDLE_VALUE) goto fail;
        size_t i = r->count++;
        r->dirs[i] = h;
        if (!info(h, &r->ids[i], true) ||
            r->ids[i].dwVolumeSerialNumber != r->ids[0].dwVolumeSerialNumber) goto fail;
        if (!slash) break;
        part = slash + 1;
    }
    if (!clipboard && !controlled(r, h, false)) goto fail;
    atomic_init(&r->enabled, true);
    return r;
fail:
    file_root_close(r);
    return NULL;
}

FileRoot *file_root_pin(const char *path, HostFileDirection direction) {
    return pin_root(path, direction, false);
}
FileRoot *file_root_pin_clipboard(const char *path) {
    return pin_root(path, HOST_FILE_READ, true);
}

void file_root_close(FileRoot *r) {
    if (!r) return;
    while (r->count) CloseHandle(r->dirs[--r->count]);
    if (r->private_sd) LocalFree(r->private_sd);
    free(r->ids);
    free(r->dirs);
    free(r->user);
    free(r);
}

bool file_root_ready(const FileRoot *r) {
    return r && atomic_load(&r->enabled);
}

static bool root_current(FileRoot *r) {
    if (!file_root_ready(r)) return false;
    BY_HANDLE_FILE_INFORMATION id;
    for (size_t i = 0; i < r->count; ++i)
        if (!info(r->dirs[i], &id, true) || !same(&id, &r->ids[i])) goto lost;
    if (r->clipboard || controlled(r, r->dirs[r->count - 1], false)) return true;
lost:
    atomic_store(&r->enabled, false);
    return false;
}

bool file_root_overlap(FileRoot *a, FileRoot *b) {
    if (!a || !b) return false;
    for (size_t i = 0; i < b->count; ++i)
        if (same(&a->ids[a->count - 1], &b->ids[i])) return true;
    for (size_t i = 0; i < a->count; ++i)
        if (same(&b->ids[b->count - 1], &a->ids[i])) return true;
    return false;
}

static bool on_root(FileRoot *r, HANDLE h, BY_HANDLE_FILE_INFORMATION *id, bool dir) {
    return info(h, id, dir) && id->dwVolumeSerialNumber == r->ids[0].dwVolumeSerialNumber;
}

static bool parent_current(FileTransfer *f) {
    BY_HANDLE_FILE_INFORMATION id;
    if (!root_current(f->root)) return false;
    for (size_t i = 0; i < f->count; ++i)
        if (!on_root(f->root, f->dirs[i], &id, true) || !controlled(f->root, f->dirs[i], false))
            return false;
    return true;
}

static bool stage_name(const wchar_t *name) {
    const size_t prefix = STAGE_NAME_SIZE - 33;
    return !wcsncmp(name, STAGE_PREFIX, prefix) && wcslen(name + prefix) == 32 &&
        wcsspn(name + prefix, L"0123456789abcdef") == 32;
}

static HANDLE make_stage(FileRoot *r, HANDLE dir, const wchar_t *name) {
    return relative(r, dir, name, FILE_GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL | DELETE,
        FILE_SHARE_READ, FILE_CREATE, FILE_NON_DIRECTORY_FILE, r->private_sd);
}

static bool remove_file(HANDLE file) {
    FILE_DISPOSITION_INFO remove = {TRUE};
    return SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove));
}

static bool rename_exclusive(FileRoot *r, HANDLE file, const wchar_t *name) {
    /* Native FILE_RENAME_INFORMATION: a single leaf with no RootDirectory
     * renames in the opened file's own directory. The stage cannot be moved
     * out from under us (its handle denies delete sharing). */
    struct {
        BOOLEAN replace;
        HANDLE root;
        ULONG length;
        wchar_t name[HOST_FILE_PATH_MAX + 1];
    } rename = {0};
    rename.length = (ULONG)(wcslen(name) * sizeof(wchar_t));
    memcpy(rename.name, name, rename.length);
    IO_STATUS_BLOCK io;
    ULONG bytes = (ULONG)((char *)rename.name - (char *)&rename) + rename.length +
        sizeof(wchar_t);
    NTSTATUS status = r->set_info(file, &io, &rename, bytes, FileRenameInformation);
    if (status >= 0) return true;
    SetLastError(r->error(status));
    return false;
}

static bool missing(DWORD e) { return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND; }
static bool collision(DWORD e) { return e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS; }

static bool recover_dir(FileRoot *r, HANDLE dir, unsigned depth) {
    _Alignas(FILE_ID_BOTH_DIR_INFO) unsigned char buffer[4096];
    bool ok = true;
    FILE_INFO_BY_HANDLE_CLASS query = FileIdBothDirectoryRestartInfo;
    while (ok && GetFileInformationByHandleEx(dir, query, buffer, sizeof(buffer))) {
        query = FileIdBothDirectoryInfo;
        FILE_ID_BOTH_DIR_INFO *entry = (void *)buffer;
        for (;;) {
            wchar_t name[256];
            size_t n = entry->FileNameLength / sizeof(wchar_t);
            bool directory = (entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (n < 256 && !(entry->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                memcpy(name, entry->FileName, entry->FileNameLength);
                name[n] = 0;
                if (component(name) && (directory ? depth + 1 < HOST_FILE_DEPTH_MAX : stage_name(name))) {
                    HANDLE child = directory ? open_dir(r, dir, name, true) :
                        relative(r, dir, name, FILE_READ_ATTRIBUTES | READ_CONTROL | DELETE,
                                 FILE_SHARE_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, NULL);
                    if (child != INVALID_HANDLE_VALUE) {
                        BY_HANDLE_FILE_INFORMATION id;
                        if (on_root(r, child, &id, directory) && controlled(r, child, !directory))
                            ok = (directory ? recover_dir(r, child, depth + 1) : remove_file(child)) && ok;
                        CloseHandle(child);
                    } else {
                        DWORD error = GetLastError();
                        if (!missing(error) && (error != ERROR_ACCESS_DENIED || !directory)) ok = false;
                    }
                }
            }
            if (!entry->NextEntryOffset) break;
            entry = (void *)((unsigned char *)entry + entry->NextEntryOffset);
        }
    }
    ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
    return ok;
}

bool file_root_recover(FileRoot *r) {
    HANDLE dir = r->dirs[r->count - 1];
    if (!r->write || !root_current(r) || !recover_dir(r, dir, 0)) return false;
    unsigned char random[16];
    wchar_t a[STAGE_NAME_SIZE], b[STAGE_NAME_SIZE];
    if (RAND_bytes(random, sizeof(random)) != 1) return false;
    wcscpy(a, STAGE_PREFIX);
    for (size_t i = 0; i < sizeof(random); ++i)
        swprintf(a + STAGE_NAME_SIZE - 33 + 2*i, 3, L"%02x", random[i]);
    wcscpy(b, a);
    b[STAGE_NAME_SIZE - 2] = a[STAGE_NAME_SIZE - 2] == L'0' ? L'1' : L'0';
    HANDLE first = make_stage(r, dir, a);
    if (first == INVALID_HANDLE_VALUE) return false;
    HANDLE second = make_stage(r, dir, b);
    bool ok = false;
    if (second != INVALID_HANDLE_VALUE) {
        ok = controlled(r, first, true) && !rename_exclusive(r, first, b) && collision(GetLastError());
        ok = remove_file(second) && ok;
        CloseHandle(second);
    }
    if (ok) ok = rename_exclusive(r, first, b);
    ok = remove_file(first) && ok;
    CloseHandle(first);
    return ok;
}

static uint64_t file_size(const BY_HANDLE_FILE_INFORMATION *id) {
    return ((uint64_t)id->nFileSizeHigh << 32) | id->nFileSizeLow;
}

MdMcpCode file_root_open(FileRoot *r, const char *path, const char *token,
                         FileTransfer **out, uint64_t *size) {
    if (!root_current(r)) return MD_MCP_UNAVAILABLE;
    FileTransfer *f = calloc(1, sizeof(*f));
    if (!f) return MD_MCP_IO_ERROR;
    f->root = r;
    f->file = INVALID_HANDLE_VALUE;
    wchar_t copy[HOST_FILE_PATH_MAX + 1];
    MdMcpCode code = MD_MCP_DENIED;
    if (!utf16(path, copy, HOST_FILE_PATH_MAX + 1)) goto fail;
    wchar_t *part = copy, *slash;
    while ((slash = wcschr(part, L'/'))) {
        *slash = 0;
        if (f->count == HOST_FILE_DEPTH_MAX - 1) goto fail;
        HANDLE dir = open_dir(r, parent(f), part, true);
        if (dir == INVALID_HANDLE_VALUE) goto fail;
        f->dirs[f->count++] = dir;
        BY_HANDLE_FILE_INFORMATION id;
        if (!on_root(r, dir, &id, true) || !controlled(r, dir, false)) goto fail;
        part = slash + 1;
    }
    wcscpy(f->leaf, part);
    if (!FILE_HOOK(FILE_TEST_PARENT)) { code = MD_MCP_IO_ERROR; goto fail; }
    if (!parent_current(f)) goto fail;

    if (r->write) {
        HANDLE found = relative(r, parent(f), part, FILE_READ_ATTRIBUTES,
            DIR_SHARE | FILE_SHARE_DELETE, FILE_OPEN, 0, NULL);
        if (found != INVALID_HANDLE_VALUE) {
            CloseHandle(found);
            code = MD_MCP_NAME_EXISTS;
            goto fail;
        }
        if (!missing(GetLastError())) goto fail;
        wchar_t stage[STAGE_NAME_SIZE];
        swprintf(stage, STAGE_NAME_SIZE, STAGE_PREFIX L"%hs", token);
        f->file = make_stage(r, parent(f), stage);
        if (f->file == INVALID_HANDLE_VALUE) { code = MD_MCP_IO_ERROR; goto fail; }
        f->staged = true;
        if (!controlled(r, f->file, true) || !FILE_HOOK(FILE_TEST_STAGED)) {
            *out = f;
            return MD_MCP_IO_ERROR;
        }
    } else {
        f->file = relative(r, parent(f), part, FILE_GENERIC_READ,
            DIR_SHARE | FILE_SHARE_DELETE, FILE_OPEN, FILE_NON_DIRECTORY_FILE, NULL);
        if (f->file == INVALID_HANDLE_VALUE) {
            if (missing(GetLastError())) code = MD_MCP_NOT_FOUND;
            goto fail;
        }
        if (!on_root(r, f->file, &f->identity, false) ||
            !GetFileInformationByHandleEx(f->file, FileBasicInfo, &f->basic, sizeof(f->basic)) ||
            !parent_current(f)) goto fail;
        *size = file_size(&f->identity);
    }
    *out = f;
    return MD_MCP_OK;
fail:
    file_root_dispose(f);
    return code;
}

static bool unchanged(FileTransfer *f) {
    BY_HANDLE_FILE_INFORMATION id;
    FILE_BASIC_INFO basic;
    return parent_current(f) && on_root(f->root, f->file, &id, false) &&
        same(&f->identity, &id) && file_size(&id) == file_size(&f->identity) &&
        GetFileInformationByHandleEx(f->file, FileBasicInfo, &basic, sizeof(basic)) &&
        basic.LastWriteTime.QuadPart == f->basic.LastWriteTime.QuadPart &&
        basic.ChangeTime.QuadPart == f->basic.ChangeTime.QuadPart;
}

static bool seek(HANDLE file, uint64_t offset, size_t n) {
    LARGE_INTEGER pos = {.QuadPart = (LONGLONG)offset};
    return offset <= LLONG_MAX && n <= MAXDWORD && SetFilePointerEx(file, pos, NULL, FILE_BEGIN);
}

MdMcpCode file_root_read(FileTransfer *f, uint64_t offset, void *data, size_t n) {
    if (!unchanged(f)) return MD_MCP_SOURCE_LOST;
    if (!FILE_HOOK(FILE_TEST_READ_CHECKED)) return MD_MCP_IO_ERROR;
    DWORD got;
    if (n && (!seek(f->file, offset, n) || !ReadFile(f->file, data, (DWORD)n, &got, NULL)))
        return unchanged(f) ? MD_MCP_IO_ERROR : MD_MCP_SOURCE_LOST;
    return (!n || got == n) && unchanged(f) ? MD_MCP_OK : MD_MCP_SOURCE_LOST;
}

MdMcpCode file_root_append(FileTransfer *f, uint64_t offset, const void *data, size_t n) {
    if (!parent_current(f)) return MD_MCP_UNAVAILABLE;
    DWORD wrote;
    return seek(f->file, offset, n) && WriteFile(f->file, data, (DWORD)n, &wrote, NULL) &&
        wrote == n ? MD_MCP_OK : MD_MCP_IO_ERROR;
}

MdMcpCode file_root_prepare(FileTransfer *f) {
    if (!FlushFileBuffers(f->file) || !FILE_HOOK(FILE_TEST_PUBLISHING)) return MD_MCP_IO_ERROR;
    BY_HANDLE_FILE_INFORMATION id;
    return parent_current(f) && on_root(f->root, f->file, &id, false) &&
        controlled(f->root, f->file, true) ? MD_MCP_OK : MD_MCP_SOURCE_LOST;
}

MdMcpCode file_root_preflight(FileTransfer *f) {
    if (!parent_current(f)) return MD_MCP_SOURCE_LOST;
    HANDLE found = relative(f->root, parent(f), f->leaf, FILE_READ_ATTRIBUTES,
        DIR_SHARE | FILE_SHARE_DELETE, FILE_OPEN, 0, NULL);
    if (found != INVALID_HANDLE_VALUE) { CloseHandle(found); return MD_MCP_NAME_EXISTS; }
    return missing(GetLastError()) ? MD_MCP_OK : MD_MCP_IO_ERROR;
}

MdMcpCode file_root_publish(FileTransfer *f) {
    if (!FILE_HOOK(FILE_TEST_CLAIMED)) return MD_MCP_IO_ERROR;
    if (!rename_exclusive(f->root, f->file, f->leaf)) {
        DWORD error = GetLastError();
        if (collision(error)) return MD_MCP_NAME_EXISTS;
        if (error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION ||
            error == ERROR_INVALID_PARAMETER) atomic_store(&f->root->enabled, false);
        return MD_MCP_IO_ERROR;
    }
    f->staged = false;
    return MD_MCP_OK;
}

MdMcpCode file_root_sync_dir(FileTransfer *f) {
    (void)f;
    /* Windows has no supported, unprivileged directory-metadata flush. */
    return FILE_HOOK(FILE_TEST_PUBLISHED) ? MD_MCP_OK : MD_MCP_IO_ERROR;
}

bool file_root_dispose(FileTransfer *f) {
    if (!f) return true;
    bool ok = !f->staged || remove_file(f->file);
    if (!ok) atomic_store(&f->root->enabled, false);
    if (f->file != INVALID_HANDLE_VALUE) CloseHandle(f->file);
    while (f->count) CloseHandle(f->dirs[--f->count]);
    free(f);
    return ok;
}
