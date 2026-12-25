/* Own process/window-station clipboard only. Never changes the console station. */
#include "clipboard.h"
#include "session.h"
#include "md_test.h"
#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>
#include <string.h>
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
    if (OpenClipboard(NULL)) {
        WCHAR path[64];
        HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
        MD_CHECK(drop && DragQueryFileW(drop, 0xffffffffu, NULL, 0) == 2);
        MD_CHECK(drop && DragQueryFileW(drop, 0, path, 64) && !wcscmp(path, L"C:\\tmp\\file #1.txt"));
        CloseClipboard();
    } else {
        MD_CHECK(false);
    }
    MD_CHECK(md_clipboard_read_files(sender, &copied) == MD_CLIPBOARD_FILES_OK);
    MD_CHECK(copied.count == 2 && !strcmp(copied.paths[0], local.paths[0]) &&
             !strcmp(copied.paths[1], local.paths[1]));
    md_clipboard_files_clear(&copied);
    md_clipboard_destroy(receiver); md_clipboard_destroy(sender);
    MD_CHECK(SetProcessWindowStation(original)); MD_CHECK(SetThreadDesktop(desktop));
    MD_CHECK(CloseDesktop(owned)); MD_CHECK(CloseWindowStation(station));
    return md_test_report();
}
