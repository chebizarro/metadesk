#define _GNU_SOURCE
#undef NDEBUG
#include "file_picker_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static void expect_entries(const char *dir, unsigned count) {
    unsigned actual = 0;
#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    WIN32_FIND_DATAA entry;
    HANDLE scan = FindFirstFileA(pattern, &entry);
    assert(scan != INVALID_HANDLE_VALUE);
    do {
        if (strcmp(entry.cFileName, ".") && strcmp(entry.cFileName, "..")) actual++;
    } while (FindNextFileA(scan, &entry));
    assert(GetLastError() == ERROR_NO_MORE_FILES);
    FindClose(scan);
#else
    DIR *scan = opendir(dir);
    assert(scan);
    struct dirent *entry;
    while ((entry = readdir(scan))) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
            actual++;
            if (!strncmp(entry->d_name, ".metadesk-", 10)) {
                struct stat st;
                assert(fstatat(dirfd(scan), entry->d_name, &st, 0) == 0);
                assert((st.st_mode & 0777) == 0600);
            }
        }
    }
    closedir(scan);
#endif
    assert(actual == count);
}

static void expect_content(const char *path, const char *expected) {
    char bytes[16];
    FILE *file = fopen(path, "rb");
    assert(file);
    size_t n = fread(bytes, 1, sizeof(bytes), file);
    assert(n == strlen(expected) && memcmp(bytes, expected, n) == 0 && feof(file));
    assert(fclose(file) == 0);
}

static bool cancel_at_publish(void *data) {
    unsigned *calls = data;
    ++*calls;
    return true;
}

/* The fake holds the backend reference until explicitly completed; no
 * desktop, timing assumptions or event sleeps are needed. */
static MdFilePick *pending;
static MdFilePickMode pending_mode;

void md_file_picker_start(MdFilePick *pick, MdFilePickMode mode, void *parent,
                          const char *title, const char *name) {
    assert(!pending && parent == NULL);
    if (mode == MD_FILE_PICK_SAVE)
        assert(!strcmp(title, "Save screenshot") && name && !strcmp(name, "save.png"));
    else
        assert(mode == MD_FILE_PICK_OPEN && !strcmp(title, "Send file to host") && !name);
    pending = pick;
    pending_mode = mode;
}

static void finish_pick(MdFileResult result, const char *path) {
    char *owned = path ? strdup(path) : NULL;
    if (path) assert(owned);
    md_file_picker_complete(pending, result, owned);
    pending = NULL;
}

static void test_late_destination(const char *dir, const char *final) {
    MdFileStage *s;
    MdFileResult result;
    char *path;
    MdFilePick *pick = md_file_pick_save_async(NULL, "Save screenshot", "save.png");
    assert(pick && !md_file_pick_poll(pick, &result, &path));
    assert(md_file_stage_open_private(6, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "abc", 3) == MD_FILE_OK);
    assert(!md_file_pick_poll(pick, &result, &path));
    assert(md_file_stage_append(s, 3, "def", 3) == MD_FILE_OK);
    expect_entries(dir, 0);

    finish_pick(MD_FILE_OK, final);
    assert(md_file_pick_poll(pick, &result, &path) && result == MD_FILE_OK);
    assert(md_file_stage_commit_to(s, path, NULL, NULL) == MD_FILE_OK);
    md_file_stage_destroy(s);
    md_file_pick_destroy(pick);
    free(path);
    expect_content(final, "abcdef");

    /* Run the cross-device branch without requiring a second volume. */
    assert(md_file_stage_open_private(3, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "new", 3) == MD_FILE_OK);
    md_file_test_fault(4);
    assert(md_file_stage_commit_to(s, final, NULL, NULL) == MD_FILE_EXISTS);
    md_file_stage_destroy(s);
    expect_entries(dir, 1);
    expect_content(final, "abcdef");
    assert(remove(final) == 0);

    assert(md_file_stage_open_private(3, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "new", 3) == MD_FILE_OK);
    md_file_test_fault(4);
    assert(md_file_stage_commit_to(s, final, NULL, NULL) == MD_FILE_OK);
    md_file_stage_destroy(s);
    expect_content(final, "new");
    assert(remove(final) == 0);

    pick = md_file_pick_save_async(NULL, "Save screenshot", "save.png");
    assert(pick);
    assert(md_file_stage_open_private(3, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "abc", 3) == MD_FILE_OK);
    md_file_stage_destroy(s); /* session disconnects while dialog is open */
    finish_pick(MD_FILE_OK, final);
    assert(md_file_pick_poll(pick, &result, &path) && result == MD_FILE_OK);
    free(path); /* discard the late path */
    md_file_pick_destroy(pick);
    expect_entries(dir, 0);

    pick = md_file_pick_save_async(NULL, "Save screenshot", "save.png");
    assert(pick);
    md_file_pick_destroy(pick); /* quitting must not wait for the backend */
    finish_pick(MD_FILE_OK, final);
    expect_entries(dir, 0);
}

/* Send file…: the open picker uses the same one-shot handle as Save As. */
static void test_open_pick(void) {
    MdFileResult result;
    char *path;
    const char *chosen = "/run/user/1000/doc/ab12cd/Quarterly report.pdf";
    MdFilePick *pick = md_file_pick_open_async(NULL, "Send file to host");
    assert(pick && pending_mode == MD_FILE_PICK_OPEN && !md_file_pick_poll(pick, &result, &path));
    finish_pick(MD_FILE_OK, chosen);
    assert(md_file_pick_poll(pick, &result, &path) && result == MD_FILE_OK && !strcmp(path, chosen));
    free(path);
    md_file_pick_destroy(pick);

    pick = md_file_pick_open_async(NULL, "Send file to host");
    finish_pick(MD_FILE_CANCELLED, NULL);
    assert(md_file_pick_poll(pick, &result, &path) && result == MD_FILE_CANCELLED && !path);
    md_file_pick_destroy(pick);

    pick = md_file_pick_open_async(NULL, "Send file to host");
    md_file_pick_destroy(pick); /* disconnect while the chooser is open */
    finish_pick(MD_FILE_OK, chosen);
}

static void make_dir(const char *path) {
#ifdef _WIN32
    wchar_t wide[1024];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024));
    assert(CreateDirectoryW(wide, NULL));
#else
    assert(mkdir(path, 0700) == 0);
#endif
}

static void remove_dir(const char *path) {
#ifdef _WIN32
    wchar_t wide[1024];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024));
    assert(RemoveDirectoryW(wide));
#else
    assert(rmdir(path) == 0);
#endif
}

static FILE *open_utf8(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t wide[1024], wmode[8];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024));
    assert(MultiByteToWideChar(CP_UTF8, 0, mode, -1, wmode, 8));
    return _wfopen(wide, wmode);
#else
    return fopen(path, mode);
#endif
}

static void write_utf8(const char *path, const char *data) {
    FILE *file = open_utf8(path, "wb");
    assert(file && fwrite(data, 1, strlen(data), file) == strlen(data) && fclose(file) == 0);
}

static void remove_utf8(const char *path) {
#ifdef _WIN32
    wchar_t wide[1024];
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 1024));
    assert(DeleteFileW(wide));
#else
    assert(unlink(path) == 0);
#endif
}

/* Upload sources: the FileChooser portal hands a sandboxed viewer a
 * document-portal path, /run/user/UID/doc/ID/NAME, whose leaf is the real
 * name. The reader takes the size from the open handle and reads exactly. */
static void test_read_source(const char *dir) {
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    static const char *const parts[] = {"run", "user", "1000", "doc", "ab12cd"};
    char doc[700], path[800], sibling[800], missing[800], name[300];
    snprintf(doc, sizeof(doc), "%s", dir);
    for (size_t i = 0; i < sizeof(parts) / sizeof(*parts); ++i) {
        size_t used = strlen(doc);
        snprintf(doc + used, sizeof(doc) - used, "%c%s", sep, parts[i]);
        make_dir(doc);
    }
    snprintf(path, sizeof(path), "%s%cQuarterly r\xc3\xa9port.txt", doc, sep);
    write_utf8(path, "0123456789");
    MdFileRead *file;
    uint64_t size;
    char buffer[10];
    assert(md_file_read_open(path, &file, &size) == MD_FILE_OK && file && size == 10);
    assert(md_file_read(file, buffer, 4) && !memcmp(buffer, "0123", 4));
    assert(md_file_read(file, buffer, 6) && !memcmp(buffer, "456789", 6));
    assert(!md_file_read(file, buffer, 1)); /* past the measured end: never short */
    md_file_read_close(file);
    assert(md_file_read_open(doc, &file, &size) == MD_FILE_IO && !file && !size);
    snprintf(missing, sizeof(missing), "%s%cmissing.bin", doc, sep);
    assert(md_file_read_open(missing, &file, &size) == MD_FILE_IO && !file);
    assert(md_file_read_open("", &file, &size) == MD_FILE_IO && !file);
#ifndef _WIN32
    char fifo[800];
    snprintf(fifo, sizeof(fifo), "%s/pipe", doc);
    assert(mkfifo(fifo, 0600) == 0);
    assert(md_file_read_open(fifo, &file, &size) == MD_FILE_IO); /* refused, not blocked */
    assert(md_file_exists(fifo) && unlink(fifo) == 0);
    char link[800];
    snprintf(link, sizeof(link), "%s/dangling", doc);
    assert(symlink("nowhere", link) == 0);
    assert(md_file_exists(link)); /* a dangling link still occupies the name */
    assert(unlink(link) == 0);
#endif

    /* No-replace suggestions: the first free local sibling. */
    assert(md_file_exists(path) && !md_file_exists(missing));
    assert(md_file_suggest_name(path, true, name, sizeof(name)));
    assert(!strcmp(name, "Quarterly r\xc3\xa9port (1).txt"));
    snprintf(sibling, sizeof(sibling), "%s%c%s", doc, sep, name);
    write_utf8(sibling, "x");
    assert(md_file_suggest_name(path, true, name, sizeof(name)));
    assert(!strcmp(name, "Quarterly r\xc3\xa9port (2).txt"));
    remove_utf8(sibling);
    assert(md_file_suggest_name("drop/archive.tar.gz", false, name, sizeof(name)) &&
           !strcmp(name, "archive.tar (1).gz"));
    assert(md_file_suggest_name(".profile", false, name, sizeof(name)) && !strcmp(name, ".profile (1)"));
    assert(md_file_suggest_name("notes", false, name, sizeof(name)) && !strcmp(name, "notes (1)"));
    assert(!md_file_suggest_name("dir/", false, name, sizeof(name)));
    assert(!md_file_suggest_name("long-name.txt", false, name, 8));

    char *absolute = md_file_absolute("sub-dir");
    assert(absolute);
#ifdef _WIN32
    assert(absolute[1] == ':' && absolute[2] == '\\' && strstr(absolute, "\\sub-dir"));
#else
    assert(absolute[0] == '/' && strstr(absolute, "/sub-dir"));
#endif
    free(absolute);
    absolute = md_file_absolute(path);
    assert(absolute && !strcmp(absolute, path));
    free(absolute);
    assert(!md_file_absolute(""));

    remove_utf8(path);
    for (size_t i = sizeof(parts) / sizeof(*parts); i > 0; --i) {
        remove_dir(doc);
        *strrchr(doc, sep) = 0;
    }
}

int main(void) {
    char dir[512], final[550];
#ifdef _WIN32
    char tmp[MAX_PATH];
    wchar_t wide_id[40];
    char id[40];
    DWORD n = GetTempPathA(sizeof(tmp), tmp);
    assert(n && n < sizeof(tmp));
    GUID guid;
    assert(SUCCEEDED(CoCreateGuid(&guid)));
    assert(StringFromGUID2(&guid, wide_id, 40));
    assert(WideCharToMultiByte(CP_UTF8, 0, wide_id, -1, id, 40, NULL, NULL));
    snprintf(dir, sizeof(dir), "%smetadesk-%s", tmp, id);
    assert(CreateDirectoryA(dir, NULL));
    snprintf(final, sizeof(final), "%s\\save.png", dir);
#else
    const char *tmp = getenv("TMPDIR");
    snprintf(dir, sizeof(dir), "%s/metadesk-save-XXXXXX", tmp ? tmp : "/tmp");
    assert(mkdtemp(dir));
    snprintf(final, sizeof(final), "%s/save.png", dir);
#endif
    test_late_destination(dir, final);
    test_open_pick();
    test_read_source(dir);

    MdFileStage *s;
    assert(md_file_stage_open(final, 6, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "abc", 3) == MD_FILE_OK);
    assert(md_file_stage_written(s) == 3);
    expect_entries(dir, 1);
    assert(!fopen(final, "rb"));
    md_file_stage_destroy(s); /* disconnect or Cancel */
    expect_entries(dir, 0);

    assert(md_file_stage_open(final, 6, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 1, "abc", 3) == MD_FILE_INCOMPLETE);
    expect_entries(dir, 0);
    md_file_stage_destroy(s);

    assert(md_file_stage_open(final, 6, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "abc", 3) == MD_FILE_OK);
    assert(md_file_stage_commit(s, NULL, NULL) == MD_FILE_INCOMPLETE);
    expect_entries(dir, 0);
    md_file_stage_destroy(s);

    unsigned cancel_calls = 0;
    assert(md_file_stage_open(final, 3, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "abc", 3) == MD_FILE_OK);
    assert(md_file_stage_commit(s, cancel_at_publish, &cancel_calls) == MD_FILE_CANCELLED);
    assert(cancel_calls == 1);
    expect_entries(dir, 0);
    md_file_stage_destroy(s);

    for (int fault = 1; fault <= 3; ++fault) {
        assert(md_file_stage_open(final, 3, &s) == MD_FILE_OK);
        md_file_test_fault(fault);
        MdFileResult result = md_file_stage_append(s, 0, "new", 3);
        if (fault != 1) {
            assert(result == MD_FILE_OK);
            result = md_file_stage_commit(s, NULL, NULL);
        }
        assert(result == (fault == 3 ? MD_FILE_INCOMPLETE : MD_FILE_IO));
        expect_entries(dir, 0);
        md_file_stage_destroy(s);
    }

    assert(md_file_stage_open(final, 6, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "abc", 3) == MD_FILE_OK);
    assert(md_file_stage_append(s, 3, "def", 3) == MD_FILE_OK);
    assert(md_file_stage_commit(s, NULL, NULL) == MD_FILE_OK);
    md_file_stage_destroy(s);
    expect_entries(dir, 1);
    expect_content(final, "abcdef");
    assert(remove(final) == 0);

    /* A competing destination appears after staging started. */
    assert(md_file_stage_open(final, 3, &s) == MD_FILE_OK);
    assert(md_file_stage_append(s, 0, "new", 3) == MD_FILE_OK);
    FILE *other = fopen(final, "wb");
    assert(other && fwrite("old", 1, 3, other) == 3 && fclose(other) == 0);
    assert(md_file_stage_commit(s, NULL, NULL) == MD_FILE_EXISTS);
    md_file_stage_destroy(s);
    expect_entries(dir, 1);
    expect_content(final, "old");
    assert(remove(final) == 0);

    assert(md_file_stage_open(final, 0, &s) == MD_FILE_OK);
    assert(md_file_stage_commit(s, NULL, NULL) == MD_FILE_OK);
    md_file_stage_destroy(s);
    expect_content(final, "");
    assert(remove(final) == 0);
#ifdef _WIN32
    assert(RemoveDirectoryA(dir));
#else
    assert(rmdir(dir) == 0);
#endif
    return 0;
}
