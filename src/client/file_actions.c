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

MdFileResult md_file_stage_open(const char *path, uint64_t length, MdFileStage **out) {
    *out = NULL;
    if (!path || length > INT64_MAX) return MD_FILE_IO;
    MdFileStage *s = calloc(1, sizeof(*s));
    if (!s) return MD_FILE_IO;
    s->expected = length;
#ifdef _WIN32
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    s->final = chars ? calloc((size_t)chars, sizeof(wchar_t)) : NULL;
    if (!s->final || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, s->final, chars))
        goto fail;
    wchar_t *slash = wcsrchr(s->final, L'\\');
    if (!slash || !slash[1] || wcschr(s->final, L'/') ||
        !((s->final[0] && s->final[1] == L':' && s->final[2] == L'\\') ||
          (s->final[0] == L'\\' && s->final[1] == L'\\')))
        goto fail;
    size_t parent = (size_t)(slash - s->final) + 1;
    wchar_t *temp = calloc(parent + 52, sizeof(*temp));
    if (!temp) goto fail;
    memcpy(temp, s->final, parent * sizeof(*temp));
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
    s->file = CreateFileW(temp, GENERIC_WRITE | GENERIC_READ, 0, &security,
                          CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    LocalFree(sd);
    if (s->file == INVALID_HANDLE_VALUE) {
        free(temp);
        goto fail;
    }
#else
    const char *slash = strrchr(path, '/');
    if (path[0] != '/' || !slash[1]) goto fail;
    size_t parent = (size_t)(slash - path) + 1;
    const char suffix[] = ".metadesk-XXXXXX";
    char *temp = malloc(parent + sizeof(suffix));
    s->final = strdup(path);
    if (!temp || !s->final) {
        free(temp);
        goto fail;
    }
    memcpy(temp, path, parent);
    memcpy(temp + parent, suffix, sizeof(suffix));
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

MdFileResult md_file_stage_commit(MdFileStage *s, MdFileCancelled cancelled, void *data) {
    if (!s->temp) return MD_FILE_IO;
    MdFileResult result = MD_FILE_IO;
    if (s->written != s->expected) {
        result = MD_FILE_INCOMPLETE;
        goto done;
    }
#ifdef _WIN32
    LARGE_INTEGER size;
    if (fault(3)) {
        LARGE_INTEGER zero = {0};
        if (!SetFilePointerEx(s->file, zero, NULL, FILE_BEGIN) ||
            !SetEndOfFile(s->file)) goto done;
    }
    if (fault(2) || !FlushFileBuffers(s->file) || !GetFileSizeEx(s->file, &size))
        goto done;
    if ((uint64_t)size.QuadPart != s->expected) {
#else
    struct stat st;
    if (fault(3) && ftruncate(s->file, 0) < 0) goto done;
    if (fault(2) || fsync(s->file) < 0 || fstat(s->file, &st) < 0) goto done;
    if ((uint64_t)st.st_size != s->expected) {
#endif
        result = MD_FILE_INCOMPLETE;
        goto done;
    }
#ifdef _WIN32
    if (!CloseHandle(s->file)) goto done;
    s->file = INVALID_HANDLE_VALUE;
#else
    int closed = close(s->file);
    s->file = -1;
    if (closed < 0) goto done;
#endif
    if (cancelled && cancelled(data)) {
        result = MD_FILE_CANCELLED;
        goto done;
    }
#ifdef _WIN32
    if (!MoveFileExW(s->temp, s->final, MOVEFILE_WRITE_THROUGH)) {
        DWORD error = GetLastError();
        if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
            result = MD_FILE_EXISTS;
        goto done;
    }
#else
#ifdef __APPLE__
    int renamed = renamex_np(s->temp, s->final, RENAME_EXCL);
#else
    int renamed = renameat2(AT_FDCWD, s->temp, AT_FDCWD, s->final, RENAME_NOREPLACE);
#endif
    if (renamed < 0) {
        if (errno == EEXIST) result = MD_FILE_EXISTS;
        goto done;
    }
#endif
    free(s->temp);
    s->temp = NULL;
    return MD_FILE_OK;

done:
    discard(s);
    return result;
}
