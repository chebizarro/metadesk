#include "file_picker_internal.h"

#import <AppKit/AppKit.h>
#include <string.h>

#ifdef MD_FILE_PICKER_TEST
id<MdFilePanel> (*md_file_picker_test_panel)(MdFilePickMode mode);
#endif

static id<MdFilePanel> make_panel(MdFilePickMode mode) {
#ifdef MD_FILE_PICKER_TEST
    if (md_file_picker_test_panel) return md_file_picker_test_panel(mode);
#endif
    return mode == MD_FILE_PICK_OPEN ? (id<MdFilePanel>)[NSOpenPanel openPanel]
                                     : (id<MdFilePanel>)[NSSavePanel savePanel];
}

void md_file_picker_start(MdFilePick *pick, MdFilePickMode mode, void *parent,
                          const char *title, const char *name) {
    @autoreleasepool {
        id<MdFilePanel> panel = make_panel(mode);
        if (!panel) {
            md_file_picker_complete(pick, MD_FILE_UNAVAILABLE, NULL);
            return;
        }
        panel.title = [NSString stringWithUTF8String:title];
        if (mode == MD_FILE_PICK_OPEN) {
            panel.canChooseFiles = YES;
            panel.canChooseDirectories = NO;
            panel.allowsMultipleSelection = NO;
            panel.resolvesAliases = YES;
            panel.prompt = @"Send";
            panel.message = @"Choose one file to send to the host.";
        } else {
            panel.nameFieldStringValue = [NSString stringWithUTF8String:name];
            panel.message = @"Choose a new file name. Existing files are not replaced.";
        }
        void (^completion)(NSModalResponse) = ^(NSModalResponse response) {
            char *path = NULL;
            MdFileResult result = MD_FILE_CANCELLED;
            if (response == NSModalResponseOK) {
                NSURL *url = panel.URL;
                const char *local = url.isFileURL ? url.fileSystemRepresentation : NULL;
                if (local) path = strdup(local);
                result = path ? MD_FILE_OK : MD_FILE_IO;
            }
            md_file_picker_complete(pick, result, path);
        };
        if (parent) [panel beginSheetModalForWindow:(__bridge NSWindow *)parent
                                completionHandler:completion];
        else [panel beginWithCompletionHandler:completion];
    }
}
