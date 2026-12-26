/* md-pwiz: a Windows test process loads the FFmpeg DLLs it linked against,
 * not whichever same-named copy (MSYS2's stock FFmpeg) the test PATH lists
 * first. Arguments: the linked DLLs' paths. Each loaded module must resolve
 * from the executable's own directory, the one location the loader prefers
 * over every PATH order, and be byte-identical to its argument. */
#include <windows.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#ifdef MD_TEST_SWRESAMPLE
#include <libswresample/swresample.h>
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *slurp_w(const wchar_t *path, size_t *size) {
    FILE *f = _wfopen(path, L"rb");
    unsigned char *data = NULL;
    long n = -1;
    if (f && !fseek(f, 0, SEEK_END) && (n = ftell(f)) >= 0 && !fseek(f, 0, SEEK_SET) &&
        (data = malloc((size_t)n + 1)) && fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        data = NULL;
    }
    if (f) fclose(f);
    *size = data ? (size_t)n : 0;
    return data;
}

/* Length of a path's directory part, including the final separator. */
static size_t dir_len(const wchar_t *path) {
    size_t n = 0;
    for (size_t i = 0; path[i]; ++i)
        if (path[i] == L'\\' || path[i] == L'/') n = i + 1;
    return n;
}

static bool same_module(const char *expected, const wchar_t *exe) {
    const char *name = expected;
    for (const char *c = expected; *c; ++c)
        if (*c == '/' || *c == '\\') name = c + 1;
    HMODULE module = GetModuleHandleA(name);
    wchar_t loaded[MAX_PATH * 4], want[MAX_PATH * 4];
    if (!module || !GetModuleFileNameW(module, loaded, MAX_PATH * 4) ||
        !MultiByteToWideChar(CP_UTF8, 0, expected, -1, want, MAX_PATH * 4)) {
        fprintf(stderr, "FAIL: %s is not loaded\n", name);
        return false;
    }
    size_t a = 0, b = 0;
    unsigned char *got = slurp_w(loaded, &a), *linked = slurp_w(want, &b);
    bool beside = dir_len(loaded) == dir_len(exe) && !_wcsnicmp(loaded, exe, dir_len(exe));
    bool same = beside && got && linked && a == b && !memcmp(got, linked, a);
    fprintf(same ? stdout : stderr, "%s: %s loaded %ls (linked %s)%s\n", same ? "ok" : "FAIL", name,
            loaded, expected, beside ? "" : " -- not from the executable's directory");
    free(got);
    free(linked);
    return same;
}

int main(int argc, char **argv) {
    /* Load-time imports: referencing them keeps each DLL in the import table. */
    bool ok = avcodec_version() && avutil_version();
#ifdef MD_TEST_SWRESAMPLE
    ok = ok && swresample_version();
#endif
    if (!ok || argc < 2) {
        fprintf(stderr, "FAIL: usage: %s LINKED_DLL...\n", argv[0]);
        return 1;
    }
    wchar_t exe[MAX_PATH * 4];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH * 4)) return 1;
    for (int i = 1; i < argc; ++i) ok = same_module(argv[i], exe) && ok;
    return ok ? 0 : 1;
}
