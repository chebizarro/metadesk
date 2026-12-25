#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "file_actions.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <wchar.h>
#else
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

struct MdFileStage {
    uint64_t expected, written;
#ifdef _WIN32
    HANDLE file;
    wchar_t *final, *temp;
#else
    int file;
    char *final, *temp;
#endif
};

#ifdef MD_FILE_ACTIONS_TEST
static int injected_fault;
void md_file_test_fault(int fault) { injected_fault = fault; }
static int fault(int id) {
    if (injected_fault != id) return 0;
    injected_fault = 0;
    return 1;
}
#else
#define fault(id) 0
#endif

static void discard(MdFileStage *s) {
    if (!s->temp) return;
#ifdef _WIN32
    if (s->file != INVALID_HANDLE_VALUE) CloseHandle(s->file);
    s->file = INVALID_HANDLE_VALUE;
    DeleteFileW(s->temp);
#else
    if (s->file >= 0) close(s->file);
    s->file = -1;
    unlink(s->temp);
#endif
    free(s->temp);
    s->temp = NULL;
}

void md_file_stage_destroy(MdFileStage *s) {
    if (!s) return;
    discard(s);
    free(s->final);
    free(s);
}

#ifdef _WIN32
static wchar_t *destination(const char *path) {
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *wide = chars ? calloc((size_t)chars, sizeof(wchar_t)) : NULL;
    if (wide && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, chars)) {
        wchar_t *slash = wcsrchr(wide, L'\\');
        if (slash && slash[1] && !wcschr(wide, L'/') &&
            ((chars >= 4 && wide[1] == L':' && wide[2] == L'\\') ||
             (wide[0] == L'\\' && wide[1] == L'\\'))) return wide;
    }
    free(wide);
    return NULL;
}
#else
static char *destination(const char *path) {
    return path[0] == '/' && strrchr(path, '/')[1] ? strdup(path) : NULL;
}
#endif

static MdFileResult stage_open(const char *path, uint64_t length, MdFileStage **out) {
    *out = NULL;
    if (length > INT64_MAX) return MD_FILE_IO;
    MdFileStage *s = calloc(1, sizeof(*s));
    if (!s) return MD_FILE_IO;
    s->expected = length;
    if (path && !(s->final = destination(path))) goto fail;
#ifdef _WIN32
    wchar_t spool[MAX_PATH];
    size_t parent;
    const wchar_t *dir;
    if (s->final) {
        dir = s->final;
        parent = (size_t)(wcsrchr(dir, L'\\') - dir) + 1;
    } else {
        DWORD n = GetTempPathW(MAX_PATH, spool);
        if (!n || n >= MAX_PATH) goto fail;
        dir = spool;
        parent = n;
    }
    wchar_t *temp = calloc(parent + 52, sizeof(*temp));
    if (!temp) goto fail;
    memcpy(temp, dir, parent * sizeof(*temp));
    GUID id;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (FAILED(CoCreateGuid(&id)) ||
        !ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &sd, NULL)) {
        free(temp);
        goto fail;
    }
    memcpy(temp + parent, L".metadesk-", 10 * sizeof(*temp));
    if (!StringFromGUID2(&id, temp + parent + 10, 42)) {
        LocalFree(sd);
        free(temp);
        goto fail;
    }
    SECURITY_ATTRIBUTES security = {sizeof(security), sd, FALSE};
    s->file = CreateFileW(temp, GENERIC_WRITE | GENERIC_READ,
                          path ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &security,
                          CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    LocalFree(sd);
    if (s->file == INVALID_HANDLE_VALUE) {
        free(temp);
        goto fail;
    }
#else
    const char *dir = s->final ? s->final : getenv("TMPDIR");
    if (!dir || dir[0] != '/') dir = "/tmp";
    size_t parent = s->final ? (size_t)(strrchr(dir, '/') - dir) + 1 : strlen(dir);
    const char suffix[] = "/.metadesk-XXXXXX";
    char *temp = malloc(parent + sizeof(suffix));
    if (!temp) goto fail;
    memcpy(temp, dir, parent);
    const char *tail = dir[parent - 1] == '/' ? suffix + 1 : suffix;
    strcpy(temp + parent, tail);
    s->file = mkstemp(temp);
    if (s->file < 0) {
        free(temp);
        goto fail;
    }
    if (fcntl(s->file, F_SETFD, FD_CLOEXEC) < 0) {
        s->temp = temp;
        goto fail;
    }
#endif
    s->temp = temp;
    *out = s;
    return MD_FILE_OK;

fail:
    md_file_stage_destroy(s);
    return MD_FILE_IO;
}

MdFileResult md_file_stage_open(const char *path, uint64_t length, MdFileStage **out) {
    if (!path) {
        *out = NULL;
        return MD_FILE_IO;
    }
    return stage_open(path, length, out);
}

MdFileResult md_file_stage_open_private(uint64_t length, MdFileStage **out) {
    return stage_open(NULL, length, out);
}

MdFileResult md_file_stage_append(MdFileStage *s, uint64_t offset,
                                 const void *data, size_t length) {
    if (!s->temp) return MD_FILE_IO;
    if (offset != s->written || length > s->expected - s->written ||
        (!data && length)) {
        discard(s);
        return MD_FILE_INCOMPLETE;
    }
    const unsigned char *p = data;
    while (length) {
        size_t chunk = length > INT_MAX ? INT_MAX : length;
        size_t request = fault(1) ? chunk - 1 : chunk;
#ifdef _WIN32
        DWORD n = 0;
        if (!WriteFile(s->file, p, (DWORD)request, &n, NULL) || n != chunk)
#else
        ssize_t n;
        do {
            n = write(s->file, p, request);
        } while (n < 0 && errno == EINTR);
        if (n < 0 || (size_t)n != chunk)
#endif
        {
            discard(s);
            return MD_FILE_IO;
        }
        s->written += chunk;
        p += chunk;
        length -= chunk;
    }
    return MD_FILE_OK;
}

uint64_t md_file_stage_written(const MdFileStage *s) { return s->written; }

static MdFileResult verify(MdFileStage *s) {
    if (!s->temp) return MD_FILE_IO;
    if (s->written != s->expected) return MD_FILE_INCOMPLETE;
#ifdef _WIN32
    LARGE_INTEGER size;
    if (fault(3)) {
        LARGE_INTEGER zero = {0};
        if (!SetFilePointerEx(s->file, zero, NULL, FILE_BEGIN) ||
            !SetEndOfFile(s->file)) return MD_FILE_IO;
    }
    if (fault(2) || !FlushFileBuffers(s->file) || !GetFileSizeEx(s->file, &size))
        return MD_FILE_IO;
    if ((uint64_t)size.QuadPart != s->expected) {
#else
    struct stat st;
    if (fault(3) && ftruncate(s->file, 0) < 0) return MD_FILE_IO;
    if (fault(2) || fsync(s->file) < 0 || fstat(s->file, &st) < 0) return MD_FILE_IO;
    if ((uint64_t)st.st_size != s->expected) {
#endif
        return MD_FILE_INCOMPLETE;
    }
    return MD_FILE_OK;
}

static bool close_stage(MdFileStage *s) {
#ifdef _WIN32
    if (!CloseHandle(s->file)) return false;
    s->file = INVALID_HANDLE_VALUE;
    return true;
#else
    int closed = close(s->file);
    s->file = -1;
    return closed == 0;
#endif
}

static MdFileResult publish(MdFileStage *s, bool *cross_device) {
#ifdef _WIN32
    if (!MoveFileExW(s->temp, s->final, MOVEFILE_WRITE_THROUGH)) {
        DWORD error = GetLastError();
        *cross_device = error == ERROR_NOT_SAME_DEVICE;
        if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
            return MD_FILE_EXISTS;
        return MD_FILE_IO;
    }
#else
#ifdef __APPLE__
    int renamed = renamex_np(s->temp, s->final, RENAME_EXCL);
#else
    int renamed = renameat2(AT_FDCWD, s->temp, AT_FDCWD, s->final, RENAME_NOREPLACE);
#endif
    if (renamed < 0) {
        *cross_device = errno == EXDEV;
        return errno == EEXIST ? MD_FILE_EXISTS : MD_FILE_IO;
    }
#endif
    free(s->temp);
    s->temp = NULL;
    return MD_FILE_OK;
}

MdFileResult md_file_stage_commit(MdFileStage *s, MdFileCancelled cancelled, void *data) {
    MdFileResult result = s->final ? verify(s) : MD_FILE_IO;
    if (result == MD_FILE_OK) {
        bool cross_device = false;
        if (!close_stage(s)) result = MD_FILE_IO;
        else if (cancelled && cancelled(data)) result = MD_FILE_CANCELLED;
        else result = publish(s, &cross_device);
    }
    discard(s);
    return result;
}

static MdFileResult copy_to_sibling(MdFileStage *s, const char *path,
                                    MdFileCancelled cancelled, void *data) {
    MdFileStage *copy = NULL;
    MdFileResult result = md_file_stage_open(path, s->expected, &copy);
    if (result != MD_FILE_OK) return result;
#ifdef _WIN32
    LARGE_INTEGER zero = {0};
    if (!SetFilePointerEx(s->file, zero, NULL, FILE_BEGIN)) result = MD_FILE_IO;
#else
    if (lseek(s->file, 0, SEEK_SET) < 0) result = MD_FILE_IO;
#endif
    unsigned char buf[64 * 1024];
    while (result == MD_FILE_OK && copy->written < s->expected) {
        if (cancelled && cancelled(data)) {
            result = MD_FILE_CANCELLED;
            break;
        }
        uint64_t remaining = s->expected - copy->written;
        size_t want = remaining > sizeof(buf) ? sizeof(buf) : (size_t)remaining;
#ifdef _WIN32
        DWORD n = 0;
        if (!ReadFile(s->file, buf, (DWORD)want, &n, NULL)) {
#else
        ssize_t n;
        do {
            n = read(s->file, buf, want);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
#endif
            result = MD_FILE_IO;
            break;
        }
        result = n ? md_file_stage_append(copy, copy->written, buf, (size_t)n)
                   : MD_FILE_INCOMPLETE;
    }
    if (result == MD_FILE_OK) result = md_file_stage_commit(copy, cancelled, data);
    md_file_stage_destroy(copy);
    return result;
}

MdFileResult md_file_stage_commit_to(MdFileStage *s, const char *path,
                                     MdFileCancelled cancelled, void *data) {
    MdFileResult result = !s->final && path ? verify(s) : MD_FILE_IO;
    if (result == MD_FILE_OK) {
        bool cross_device = false;
        s->final = destination(path);
        if (!s->final) result = MD_FILE_IO;
        else if (cancelled && cancelled(data)) result = MD_FILE_CANCELLED;
        else if (fault(4)) cross_device = true;
        else result = publish(s, &cross_device);
        if (cross_device) result = copy_to_sibling(s, path, cancelled, data);
        if (!s->temp) close_stage(s); /* Published: handle still open. */
    }
    discard(s);
    return result;
}
