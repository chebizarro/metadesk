#include "file_picker_internal.h"

#import <AppKit/AppKit.h>
#include <string.h>

void md_file_picker_start(MdFilePick *pick, void *parent, const char *title,
                          const char *name) {
    @autoreleasepool {
        NSSavePanel *panel = [NSSavePanel savePanel];
        if (!panel) {
            md_file_picker_complete(pick, MD_FILE_UNAVAILABLE, NULL);
            return;
        }
        panel.title = [NSString stringWithUTF8String:title];
        panel.nameFieldStringValue = [NSString stringWithUTF8String:name];
        panel.message = @"Choose a new file name. Existing files are not replaced.";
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
