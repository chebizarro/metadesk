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

void md_file_picker_start(MdFilePick *pick, void *parent, const char *title,
                          const char *name) {
    assert(!pending && parent == NULL);
    assert(!strcmp(title, "Save screenshot") && !strcmp(name, "save.png"));
    pending = pick;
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
