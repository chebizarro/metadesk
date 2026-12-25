#ifndef MD_FILE_PICKER_INTERNAL_H
#define MD_FILE_PICKER_INTERNAL_H

#include "file_actions.h"

/* Save asks for a new destination name; open chooses one existing file. */
typedef enum { MD_FILE_PICK_SAVE, MD_FILE_PICK_OPEN } MdFilePickMode;

/* Backend owns one reference until it completes exactly once. Do not retain
 * the title/name beyond this call unless copied (the worker helper copies).
 * name is NULL in open mode. */
void md_file_picker_start(MdFilePick *pick, MdFilePickMode mode, void *parent,
                          const char *title, const char *name);
void md_file_picker_complete(MdFilePick *pick, MdFileResult result, char *path);

#if !defined(__APPLE__) && !defined(MD_FILE_ACTIONS_TEST)
/* Blocking native dialog, run on the picker worker thread. */
MdFileResult md_file_picker_native(MdFilePickMode mode, void *parent, const char *title,
                                   const char *name, char **path);
#endif

#if defined(__APPLE__) && defined(__OBJC__)
#import <AppKit/AppKit.h>
/* The NSSavePanel surface the macOS adapter uses; NSOpenPanel inherits it.
 * NSOpenPanel-only properties are set only in open mode. */
@protocol MdFilePanel <NSObject>
@property(copy) NSString *title;
@property(copy) NSString *message;
@property(copy) NSString *prompt;
@property(copy) NSString *nameFieldStringValue;
@property BOOL canChooseFiles;
@property BOOL canChooseDirectories;
@property BOOL allowsMultipleSelection;
@property BOOL resolvesAliases;
@property(readonly, copy) NSURL *URL;
- (void)beginWithCompletionHandler:(void (^)(NSModalResponse))handler;
- (void)beginSheetModalForWindow:(NSWindow *)window completionHandler:(void (^)(NSModalResponse))handler;
@end
#endif

#ifdef MD_FILE_PICKER_TEST
/* Seams that let the real adapters run against fakes, without a dialog. */
#if defined(_WIN32)
#include <windows.h>
/* Replaces CoCreateInstance for the dialog object (a fake IFileDialog). */
extern HRESULT (*md_file_picker_test_create)(REFCLSID clsid, REFIID iid, void **out);
#elif defined(__APPLE__) && defined(__OBJC__)
/* Replaces [NSOpenPanel openPanel] / [NSSavePanel savePanel]. */
extern id<MdFilePanel> (*md_file_picker_test_panel)(MdFilePickMode mode);
#endif
#endif
#endif
