/* The real macOS picker adapter (file_picker_macos.m) against a recording
 * panel: configuration, results and handle lifetime, without a window. */
#undef NDEBUG
#include "file_picker_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@interface FakePanel : NSObject <MdFilePanel>
@property(copy) NSString *title;
@property(copy) NSString *message;
@property(copy) NSString *prompt;
@property(copy) NSString *nameFieldStringValue;
@property BOOL canChooseFiles;
@property BOOL canChooseDirectories;
@property BOOL allowsMultipleSelection;
@property BOOL resolvesAliases;
@property(copy) NSURL *URL;
@property(copy) void (^completion)(NSModalResponse);
@property(strong) id sheetParent;
@property MdFilePickMode mode;
@end

@implementation FakePanel
- (void)beginWithCompletionHandler:(void (^)(NSModalResponse))handler {
    self.completion = handler;
}
- (void)beginSheetModalForWindow:(NSWindow *)window completionHandler:(void (^)(NSModalResponse))handler {
    self.sheetParent = window;
    self.completion = handler;
}
@end

static FakePanel *last;
static BOOL refuse;

static id<MdFilePanel> fake_panel(MdFilePickMode mode) {
    if (refuse) return nil;
    last = [FakePanel new];
    last.mode = mode;
    return last;
}

static void expect(MdFilePick *pick, MdFileResult want, const char *want_path) {
    MdFileResult result;
    char *path = NULL;
    assert(md_file_pick_poll(pick, &result, &path) && result == want);
    assert(want_path ? path && !strcmp(path, want_path) : !path);
    free(path);
    md_file_pick_destroy(pick);
}

int main(void) {
    @autoreleasepool {
        md_file_picker_test_panel = fake_panel;
        MdFileResult result;
        char *path;

        /* Send file…: one existing file, never a folder or a multiple selection. */
        MdFilePick *pick = md_file_pick_open_async(NULL, "Send file to host");
        assert(pick && last.mode == MD_FILE_PICK_OPEN && last.completion && !last.sheetParent);
        assert([last.title isEqualToString:@"Send file to host"] && [last.prompt isEqualToString:@"Send"]);
        assert(last.canChooseFiles && !last.canChooseDirectories && !last.allowsMultipleSelection &&
               last.resolvesAliases && !last.nameFieldStringValue);
        assert(!md_file_pick_poll(pick, &result, &path));
        NSURL *chosen = [NSURL fileURLWithPath:@"/Users/fixture/Quarterly r\u00e9port.pdf"];
        last.URL = chosen;
        last.completion(NSModalResponseOK);
        expect(pick, MD_FILE_OK, chosen.fileSystemRepresentation);

        pick = md_file_pick_open_async(NULL, "Send file to host");
        last.completion(NSModalResponseCancel);
        expect(pick, MD_FILE_CANCELLED, NULL);

        pick = md_file_pick_open_async(NULL, "Send file to host");
        last.URL = [NSURL URLWithString:@"https://example.invalid/file.bin"];
        last.completion(NSModalResponseOK);
        expect(pick, MD_FILE_IO, NULL);

        /* A parent window makes it a sheet. */
        NSObject *window = [NSObject new];
        pick = md_file_pick_open_async((__bridge void *)window, "Send file to host");
        assert(last.sheetParent == window);
        last.URL = chosen;
        last.completion(NSModalResponseOK);
        expect(pick, MD_FILE_OK, chosen.fileSystemRepresentation);

        /* Save As keeps its no-replace wording and sets no open-only options. */
        pick = md_file_pick_save_async(NULL, "Save received file", "report.bin");
        assert(last.mode == MD_FILE_PICK_SAVE && [last.nameFieldStringValue isEqualToString:@"report.bin"]);
        assert([last.message containsString:@"not replaced"] && !last.canChooseFiles && !last.prompt);
        last.URL = [NSURL fileURLWithPath:@"/Users/fixture/report (1).bin"];
        last.completion(NSModalResponseOK);
        expect(pick, MD_FILE_OK, "/Users/fixture/report (1).bin");

        /* Disconnect while the panel is open: the late answer is dropped. */
        pick = md_file_pick_open_async(NULL, "Send file to host");
        void (^late)(NSModalResponse) = last.completion;
        md_file_pick_destroy(pick);
        last.URL = chosen;
        late(NSModalResponseOK);

        refuse = YES;
        pick = md_file_pick_open_async(NULL, "Send file to host");
        expect(pick, MD_FILE_UNAVAILABLE, NULL);
    }
    puts("file picker (macOS adapter): OK");
    return 0;
}
