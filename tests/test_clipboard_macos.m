#include "clipboard.h"
#include "session.h"
#include "md_test.h"
#import <AppKit/AppKit.h>
#include <stdlib.h>
#include <string.h>
int main(void) {
    @autoreleasepool {
        NSPasteboard *pb=[NSPasteboard pasteboardWithUniqueName];
        MdClipboard *c=md_clipboard_create_with_backend(MD_CAP_CLIPBOARD,MD_CLIPBOARD_BOTH,md_clipboard_backend(),(__bridge void*)pb);
        const char *s="W15 UTF-8 \xe2\x9c\x93";
        MD_CHECK(!md_clipboard_receive(c,(const uint8_t*)s,strlen(s)));
        char *text=NULL; size_t n=0;
        MD_CHECK(md_clipboard_poll(c,&text,&n)==0);
        [pb clearContents]; [pb setString:@"Local edit" forType:NSPasteboardTypeString];
        MD_CHECK(md_clipboard_poll(c,&text,&n)==1 && n==10 && !strcmp(text,"Local edit"));
        free(text);
        MdClipboardFiles local = {.count = 2, .paths = {"/tmp/file #1.txt", "/tmp/UTF-8 \xe2\x9c\x93"}};
        MdClipboardFiles copied;
        MD_CHECK(md_clipboard_write_files(c, &local) == MD_CLIPBOARD_FILES_OK);
        NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[[NSURL class]]
            options:@{NSPasteboardURLReadingFileURLsOnlyKey:@YES}];
        MD_CHECK(urls.count == 2);
        MD_CHECK([urls.firstObject.path isEqualToString:@"/tmp/file #1.txt"]);
        MD_CHECK(md_clipboard_read_files(c, &copied) == MD_CLIPBOARD_FILES_OK);
        MD_CHECK(copied.count == 2 && !strcmp(copied.paths[0], local.paths[0]) &&
                 !strcmp(copied.paths[1], local.paths[1]));
        md_clipboard_files_clear(&copied);

        NSMutableArray<NSURL *> *tooMany = [NSMutableArray array];
        for (size_t i = 0; i <= MD_CLIPBOARD_MAX_FILES; ++i)
            [tooMany addObject:[NSURL fileURLWithPath:[NSString stringWithFormat:@"/tmp/file-%zu", i]
                                         isDirectory:NO]];
        [pb clearContents];
        MD_CHECK([pb writeObjects:tooMany]);
        MD_CHECK(md_clipboard_read_files(c, &copied) == MD_CLIPBOARD_FILES_TOO_MANY);
        MD_CHECK(copied.count == 0 && copied.paths[0] == NULL);
        md_clipboard_destroy(c); [pb releaseGlobally];
    }
    return md_test_report();
}
