/* Own process/window-station clipboard only. Never changes the console station. */
#include "clipboard.h"
#include "session.h"
#include "md_test.h"
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* A native CF_HDROP as another application would place it. */
static HGLOBAL drop_list(BOOL wide, const void *list, size_t bytes) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + bytes);
    DROPFILES *d = h ? GlobalLock(h) : NULL;
    MD_CHECK(d);
    if (!d) return NULL;
    d->pFiles = sizeof(*d);
    d->fWide = wide;
    memcpy(d + 1, list, bytes);
    GlobalUnlock(h);
    return h;
}
static void set_native(HGLOBAL h) {
    MD_CHECK(h && OpenClipboard(NULL));
    MD_CHECK(EmptyClipboard() && SetClipboardData(CF_HDROP, h));
    CloseClipboard();
}
static MdClipboardFilesResult read_native(MdClipboard *sender, HGLOBAL h, MdClipboardFiles *out) {
    set_native(h);
    *out = (MdClipboardFiles){0};
    return md_clipboard_read_files(sender, out);
}

/* The packed list the backend wrote: wide, header-sized offset, both paths. */
static void check_written_list(void) {
    MD_CHECK(OpenClipboard(NULL));
    HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
    DROPFILES *header = drop ? GlobalLock(drop) : NULL;
    MD_CHECK(header && header->fWide && header->pFiles == sizeof(DROPFILES));
    if (header) GlobalUnlock(drop);
    WCHAR path[64];
    MD_CHECK(drop && DragQueryFileW(drop, 0xffffffffu, NULL, 0) == 2);
    MD_CHECK(drop && DragQueryFileW(drop, 0, path, 64) && !wcscmp(path, L"C:\\tmp\\file #1.txt"));
    MD_CHECK(drop && DragQueryFileW(drop, 1, path, 64) && !wcscmp(path, L"C:\\tmp\\UTF-8 \u2713"));
    CloseClipboard();
}

static void check_foreign_lists(MdClipboard *sender) {
    MdClipboardFiles got;
    /* Legacy ANSI list. */
    static const char ansi[] = "C:\\tmp\\ansi.txt\0D:\\b.txt\0";
    MD_CHECK(read_native(sender, drop_list(FALSE, ansi, sizeof(ansi)), &got) == MD_CLIPBOARD_FILES_OK);
    MD_CHECK(got.count == 2 && !strcmp(got.paths[0], "C:\\tmp\\ansi.txt") && !strcmp(got.paths[1], "D:\\b.txt"));
    md_clipboard_files_clear(&got);
    /* No terminating double NUL anywhere in the allocation: refused before DragQueryFileW. */
    HGLOBAL open_list = drop_list(TRUE, L"C:\\x", 8);
    DROPFILES *d = GlobalLock(open_list);
    WCHAR *tail = (WCHAR *)(d + 1);
    for (size_t i = 0; i < (GlobalSize(open_list) - sizeof(*d)) / sizeof(WCHAR); ++i) tail[i] = L'A';
    GlobalUnlock(open_list);
    MD_CHECK(read_native(sender, open_list, &got) == MD_CLIPBOARD_FILES_ERROR && !got.count);
    /* One more file than a clipboard offer may carry. */
    WCHAR many[(MD_CLIPBOARD_MAX_FILES + 1) * 5 + 1];
    for (unsigned i = 0; i <= MD_CLIPBOARD_MAX_FILES; ++i) memcpy(many + i * 5, L"C:\\a", 5 * sizeof(WCHAR));
    many[(MD_CLIPBOARD_MAX_FILES + 1) * 5] = 0;
    MD_CHECK(read_native(sender, drop_list(TRUE, many, sizeof(many)), &got) == MD_CLIPBOARD_FILES_TOO_MANY);
    MD_CHECK(!got.count);
    /* An empty list is not an offer. */
    MD_CHECK(read_native(sender, drop_list(TRUE, L"", 2 * sizeof(WCHAR)), &got) == MD_CLIPBOARD_FILES_EMPTY);
}

static void check_written_paths(MdClipboard *receiver) {
    MdClipboardFiles relative = {.count = 1, .paths = {"relative\\file.txt"}};
    MD_CHECK(md_clipboard_write_files(receiver, &relative) == MD_CLIPBOARD_FILES_ERROR);
    MdClipboardFiles unc = {.count = 1, .paths = {"\\\\server\\share\\f.txt"}};
    MD_CHECK(md_clipboard_write_files(receiver, &unc) == MD_CLIPBOARD_FILES_OK);
}

/* Explorer's Copy: the shell's own data object for real files, flushed to the
 * clipboard, is read back as the same UTF-8 paths. */
static void check_shell_copy(MdClipboard *sender) {
    WCHAR dir[MAX_PATH], one[MAX_PATH], two[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, dir);
    MD_CHECK(n && n < MAX_PATH - 40);
    swprintf(dir + n, MAX_PATH - n, L"md-hdrop-%lu", GetCurrentProcessId());
    MD_CHECK(CreateDirectoryW(dir, NULL));
    swprintf(one, MAX_PATH, L"%ls\\one.txt", dir);
    swprintf(two, MAX_PATH, L"%ls\\two \u2713.txt", dir);
    for (const WCHAR *path = one; path; path = path == one ? two : NULL) {
        HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        MD_CHECK(f != INVALID_HANDLE_VALUE);
        CloseHandle(f);
    }
    MD_CHECK(SUCCEEDED(OleInitialize(NULL)));
    PIDLIST_ABSOLUTE folder = NULL, items[2] = {0};
    MD_CHECK(SUCCEEDED(SHParseDisplayName(dir, NULL, &folder, 0, NULL)));
    MD_CHECK(SUCCEEDED(SHParseDisplayName(one, NULL, &items[0], 0, NULL)));
    MD_CHECK(SUCCEEDED(SHParseDisplayName(two, NULL, &items[1], 0, NULL)));
    PCUITEMID_CHILD children[2] = {ILFindLastID(items[0]), ILFindLastID(items[1])};
    IDataObject *data = NULL;
    MD_CHECK(SUCCEEDED(SHCreateDataObject(folder, 2, children, NULL, &IID_IDataObject, (void **)&data)));
    MD_CHECK(data && SUCCEEDED(OleSetClipboard(data)) && SUCCEEDED(OleFlushClipboard()));
    if (data) data->lpVtbl->Release(data);
    MdClipboardFiles got = {0};
    MD_CHECK(md_clipboard_read_files(sender, &got) == MD_CLIPBOARD_FILES_OK && got.count == 2);
    char want[2][MAX_PATH * 3];
    MD_CHECK(WideCharToMultiByte(CP_UTF8, 0, one, -1, want[0], sizeof(want[0]), NULL, NULL));
    MD_CHECK(WideCharToMultiByte(CP_UTF8, 0, two, -1, want[1], sizeof(want[1]), NULL, NULL));
    MD_CHECK(got.count == 2 && !strcmp(got.paths[0], want[0]) && !strcmp(got.paths[1], want[1]));
    if (got.count != 2 || strcmp(got.paths[0], want[0]) || strcmp(got.paths[1], want[1]))
        for (size_t i = 0; i < got.count; ++i) fprintf(stderr, "shell CF_HDROP path %zu: %s\n", i, got.paths[i]);
    md_clipboard_files_clear(&got);
    CoTaskMemFree(folder); CoTaskMemFree(items[0]); CoTaskMemFree(items[1]);
    MD_CHECK(OpenClipboard(NULL) && EmptyClipboard());
    CloseClipboard();
    OleUninitialize();
    MD_CHECK(DeleteFileW(one) && DeleteFileW(two) && RemoveDirectoryW(dir));
}

int main(void) {
    HWINSTA original=GetProcessWindowStation(); HDESK desktop=GetThreadDesktop(GetCurrentThreadId());
    HWINSTA station=CreateWindowStationW(NULL,0,WINSTA_ALL_ACCESS,NULL);
    if (!station) { fprintf(stderr,"SKIP: private window station unavailable (%lu)\n",GetLastError()); return 77; }
    if (!SetProcessWindowStation(station)) { CloseWindowStation(station); fprintf(stderr,"SKIP: private window station cannot be selected\n"); return 77; }
    HDESK owned=CreateDesktopW(L"w15-clipboard",NULL,NULL,0,GENERIC_ALL,NULL);
    if (!owned || !SetThreadDesktop(owned)) {
        SetProcessWindowStation(original); if (owned) CloseDesktop(owned); CloseWindowStation(station);
        fprintf(stderr,"SKIP: private clipboard desktop unavailable\n"); return 77;
    }
    MdClipboard *receiver=md_clipboard_create(MD_CAP_CLIPBOARD,MD_CLIPBOARD_RECEIVE);
    const char *value="W15 unicode \xe2\x9c\x93";
    MD_CHECK(receiver && !md_clipboard_receive(receiver,(const uint8_t*)value,strlen(value)));
    MdClipboard *sender=md_clipboard_create(MD_CAP_CLIPBOARD,MD_CLIPBOARD_SEND);
    char *text=NULL; size_t size=0;
    MD_CHECK(sender && md_clipboard_poll(sender,&text,&size)==1 && size==strlen(value) && !strcmp(text,value));
    free(text);
    MdClipboardFiles local = {.count = 2, .paths = {"C:\\tmp\\file #1.txt", "C:\\tmp\\UTF-8 \xe2\x9c\x93"}};
    MdClipboardFiles copied;
    MD_CHECK(md_clipboard_read_files(sender, &copied) == MD_CLIPBOARD_FILES_EMPTY);
    MD_CHECK(md_clipboard_read_files(receiver, &copied) == MD_CLIPBOARD_FILES_UNAVAILABLE);
    MD_CHECK(md_clipboard_write_files(sender, &local) == MD_CLIPBOARD_FILES_UNAVAILABLE);
    MD_CHECK(md_clipboard_write_files(receiver, &local) == MD_CLIPBOARD_FILES_OK);
    check_written_list();
    MD_CHECK(md_clipboard_read_files(sender, &copied) == MD_CLIPBOARD_FILES_OK);
    MD_CHECK(copied.count == 2 && !strcmp(copied.paths[0], local.paths[0]) &&
             !strcmp(copied.paths[1], local.paths[1]));
    md_clipboard_files_clear(&copied);
    check_foreign_lists(sender);
    check_written_paths(receiver);
    check_shell_copy(sender);
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    printf("CF_HDROP checks passed in session %lu (private window station)\n", session);
    md_clipboard_destroy(receiver); md_clipboard_destroy(sender);
    MD_CHECK(SetProcessWindowStation(original)); MD_CHECK(SetThreadDesktop(desktop));
    MD_CHECK(CloseDesktop(owned)); MD_CHECK(CloseWindowStation(station));
    return md_test_report();
}
