#include "clipboard.h"
#import <AppKit/AppKit.h>
#include <stdlib.h>
#include <string.h>
static NSPasteboard *pasteboard(void *ctx) { return ctx ? (__bridge NSPasteboard*)ctx : [NSPasteboard generalPasteboard]; }
static int revision(void *ctx,uint64_t *out) {
    @autoreleasepool { *out=(uint64_t)pasteboard(ctx).changeCount; return 0; }
}
static int read_text(void *ctx,char **out,size_t *size) {
    @autoreleasepool {
        NSString *s=[pasteboard(ctx) stringForType:NSPasteboardTypeString];
        if (!s) return 1;
        NSUInteger n=[s lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
        if (n>MD_CLIPBOARD_MAX_UTF8) return -1;
        const char *p=[s UTF8String]; if (!p || strlen(p)!=n) return -1;
        *out=malloc(n+1); if (!*out) return -1;
        memcpy(*out,p,n+1); *size=n; return 0;
    }
}
static int write_text(void *ctx,const uint8_t *text,size_t size) {
    @autoreleasepool {
        NSString *s=[[NSString alloc] initWithBytes:text ? text : (const uint8_t*)"" length:size encoding:NSUTF8StringEncoding];
        if (!s) return -1;
        NSPasteboard *pb=pasteboard(ctx); [pb clearContents];
        return [pb setString:s forType:NSPasteboardTypeString] ? 0 : -1;
    }
}
static MdClipboardFilesResult read_files(void *ctx, MdClipboardFiles *files) {
    @autoreleasepool {
        for (NSPasteboardItem *item in pasteboard(ctx).pasteboardItems) {
            NSString *value = [item stringForType:NSPasteboardTypeFileURL];
            if (!value) continue;
            if (files->count == MD_CLIPBOARD_MAX_FILES) return MD_CLIPBOARD_FILES_TOO_MANY;
            NSURL *url = [NSURL URLWithString:value];
            NSString *host = url.host;
            NSString *path = url.path;
            if (!url.isFileURL || (host.length && [host caseInsensitiveCompare:@"localhost"] != NSOrderedSame) ||
                ![path hasPrefix:@"/"] || url.query || url.fragment)
                return MD_CLIPBOARD_FILES_ERROR;
            const char *utf8 = path.UTF8String;
            NSUInteger length = [path lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
            if (!utf8 || length > MD_CLIPBOARD_MAX_LOCAL_PATH || strlen(utf8) != length)
                return MD_CLIPBOARD_FILES_ERROR;
            char *copy = strdup(utf8);
            if (!copy) return MD_CLIPBOARD_FILES_ERROR;
            files->paths[files->count++] = copy;
        }
        return files->count ? MD_CLIPBOARD_FILES_OK : MD_CLIPBOARD_FILES_EMPTY;
    }
}

static MdClipboardFilesResult write_files(void *ctx, const MdClipboardFiles *files) {
    @autoreleasepool {
        NSMutableArray<NSURL *> *urls = [NSMutableArray arrayWithCapacity:files->count];
        for (size_t i = 0; i < files->count; ++i) {
            NSString *path = [NSString stringWithUTF8String:files->paths[i]];
            if (![path hasPrefix:@"/"]) return MD_CLIPBOARD_FILES_ERROR;
            [urls addObject:[NSURL fileURLWithPath:path isDirectory:NO]];
        }
        NSPasteboard *pb = pasteboard(ctx);
        [pb clearContents];
        return [pb writeObjects:urls] ? MD_CLIPBOARD_FILES_OK : MD_CLIPBOARD_FILES_ERROR;
    }
}

const MdClipboardBackend *md_clipboard_backend(void) {
    static const MdClipboardBackend b = {revision, read_text, write_text, read_files, write_files};
    return &b;
}
const char *md_clipboard_unavailable_reason(void) { return "NSPasteboard unavailable"; }
