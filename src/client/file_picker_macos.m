#include "file_actions.h"

#import <AppKit/AppKit.h>
#include <string.h>

MdFileResult md_file_pick_save(void *native_window, const char *title,
                              const char *suggested_name, char **path) {
    (void)native_window;
    *path = NULL;
    @autoreleasepool {
        NSSavePanel *panel = [NSSavePanel savePanel];
        panel.title = [NSString stringWithUTF8String:title];
        panel.nameFieldStringValue = [NSString stringWithUTF8String:suggested_name];
        panel.message = @"Choose a new file name. Existing files are not replaced.";
        if ([panel runModal] != NSModalResponseOK) return MD_FILE_CANCELLED;
        NSURL *url = panel.URL;
        const char *local = url.isFileURL ? url.fileSystemRepresentation : NULL;
        if (local) *path = strdup(local);
        return *path ? MD_FILE_OK : MD_FILE_IO;
    }
}
