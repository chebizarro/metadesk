#include "clipboard.h"
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
static int revision(void *ctx,uint64_t *out) { (void)ctx; *out=GetClipboardSequenceNumber(); return 0; }
static int read_text(void *ctx,char **out,size_t *size) {
    (void)ctx; if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return 1;
    if (!OpenClipboard(NULL)) return -1;
    int rc=-1; HANDLE h=GetClipboardData(CF_UNICODETEXT);
    SIZE_T bytes=h ? GlobalSize(h) : 0;
    if (!bytes || bytes>2*(MD_CLIPBOARD_MAX_UTF8+1)) goto done;
    const WCHAR *w=GlobalLock(h); if (!w) goto done;
    size_t count=0,limit=bytes/sizeof(WCHAR);
    while (count<limit && w[count]) count++;
    if (count<limit) {
        int n=count ? WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,w,(int)count,NULL,0,NULL,NULL) : 0;
        if ((!count || n>0) && n<=(int)MD_CLIPBOARD_MAX_UTF8) {
            char *p=malloc((size_t)n+1);
            if (p && (!n || WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,w,(int)count,p,n,NULL,NULL)==n)) {
                p[n]=0; *out=p; *size=(size_t)n; rc=0;
            } else free(p);
        }
    }
    GlobalUnlock(h);
 done: CloseClipboard(); return rc;
}
/* EmptyClipboard with a NULL owner makes SetClipboardData fail. A
 * private non-delayed owner needs no message pump or interactive window.
 * Ownership of h transfers to the system only on successful publication. */
static int write_format(UINT format, HGLOBAL h) {
    HWND owner = CreateWindowExW(0,L"STATIC",L"metadesk-clipboard",0,0,0,0,0,
                                 HWND_MESSAGE,NULL,GetModuleHandleW(NULL),NULL);
    if (!owner || !OpenClipboard(owner)) {
        if (owner) DestroyWindow(owner);
        GlobalFree(h);
        return -1;
    }
    bool ok = EmptyClipboard() && SetClipboardData(format,h)!=NULL;
    CloseClipboard();
    DestroyWindow(owner);
    if (!ok) GlobalFree(h);
    return ok ? 0 : -1;
}

static int write_text(void *ctx,const uint8_t *text,size_t size) {
    (void)ctx;
    int n=size ? MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,(const char*)text,(int)size,NULL,0) : 0;
    if (size && n<=0) return -1;
    HGLOBAL h=GlobalAlloc(GMEM_MOVEABLE,((size_t)n+1)*sizeof(WCHAR)); if (!h) return -1;
    WCHAR *w=GlobalLock(h); if (!w) { GlobalFree(h); return -1; }
    bool ok=!n || MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,(const char*)text,(int)size,w,n)==n;
    w[n]=0; GlobalUnlock(h);
    if (!ok) { GlobalFree(h); return -1; }
    return write_format(CF_UNICODETEXT, h);
}

/* Validate the bounds of the packed native list before handing it to
 * DragQueryFileW, including legacy ANSI lists. */
static bool drop_list_valid(HDROP drop) {
    size_t size = GlobalSize(drop);
    if (size < sizeof(DROPFILES) ||
        size > sizeof(DROPFILES) + (MD_CLIPBOARD_MAX_FILES + 1u) *
               (MD_CLIPBOARD_MAX_LOCAL_PATH + 1u) * sizeof(WCHAR)) return false;
    DROPFILES *header = GlobalLock(drop);
    if (!header) return false;
    size_t offset = header->pFiles;
    bool valid = false;
    if (offset >= sizeof(*header) && offset < size) {
        const uint8_t *bytes = (const uint8_t *)header + offset;
        size_t remaining = size - offset;
        if (!header->fWide) {
            for (size_t i = 1; i < remaining; ++i)
                if (!bytes[i-1] && !bytes[i]) { valid = true; break; }
        } else if (!(offset % sizeof(WCHAR))) {
            const WCHAR *wide = (const WCHAR *)bytes;
            for (size_t i = 1; i < remaining / sizeof(*wide); ++i)
                if (!wide[i-1] && !wide[i]) { valid = true; break; }
        }
    }
    GlobalUnlock(drop);
    return valid;
}

static MdClipboardFilesResult read_files(void *ctx, MdClipboardFiles *files) {
    (void)ctx;
    if (!OpenClipboard(NULL)) return MD_CLIPBOARD_FILES_ERROR;
    MdClipboardFilesResult result = MD_CLIPBOARD_FILES_EMPTY;
    if (IsClipboardFormatAvailable(CF_HDROP)) {
        result = MD_CLIPBOARD_FILES_ERROR;
        HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
        if (!drop || !drop_list_valid(drop)) goto done;
        UINT count = DragQueryFileW(drop, UINT_MAX, NULL, 0);
        if (count > MD_CLIPBOARD_MAX_FILES) {
            result = MD_CLIPBOARD_FILES_TOO_MANY;
            goto done;
        }
        for (UINT i = 0; i < count; ++i) {
            UINT length = DragQueryFileW(drop, i, NULL, 0);
            if (!length || length > MD_CLIPBOARD_MAX_LOCAL_PATH) goto done;
            WCHAR *wide = malloc(((size_t)length + 1) * sizeof(*wide));
            if (!wide) goto done;
            bool copied = DragQueryFileW(drop, i, wide, length + 1) == length;
            int bytes = copied ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                                        wide, -1, NULL, 0, NULL, NULL) : 0;
            char *path = bytes > 0 && bytes <= (int)MD_CLIPBOARD_MAX_LOCAL_PATH + 1
                ? malloc((size_t)bytes) : NULL;
            bool converted = path && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                                          wide, -1, path, bytes, NULL, NULL) == bytes;
            free(wide);
            if (!converted) { free(path); goto done; }
            files->paths[files->count++] = path;
        }
        result = count ? MD_CLIPBOARD_FILES_OK : MD_CLIPBOARD_FILES_EMPTY;
    }
done:
    CloseClipboard();
    return result;
}

static MdClipboardFilesResult write_files(void *ctx, const MdClipboardFiles *files) {
    (void)ctx;
    int lengths[MD_CLIPBOARD_MAX_FILES];
    size_t chars = 1; /* Second NUL after the final path. */
    for (size_t i = 0; i < files->count; ++i) {
        lengths[i] = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, files->paths[i], -1, NULL, 0);
        if (!lengths[i]) return MD_CLIPBOARD_FILES_ERROR;
        chars += (size_t)lengths[i];
    }
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(WCHAR));
    if (!h) return MD_CLIPBOARD_FILES_ERROR;
    DROPFILES *drop = GlobalLock(h);
    if (!drop) { GlobalFree(h); return MD_CLIPBOARD_FILES_ERROR; }
    drop->pFiles = sizeof(*drop);
    drop->fWide = TRUE;
    WCHAR *cursor = (WCHAR *)(drop + 1);
    bool ok = true;
    for (size_t i = 0; i < files->count; ++i) {
        int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, files->paths[i], -1, cursor, lengths[i]);
        if (n != lengths[i] ||
            !((n >= 4 && ((cursor[0] >= L'A' && cursor[0] <= L'Z') ||
                           (cursor[0] >= L'a' && cursor[0] <= L'z')) &&
               cursor[1] == L':' && (cursor[2] == L'\\' || cursor[2] == L'/')) ||
              (n >= 4 && cursor[0] == L'\\' && cursor[1] == L'\\'))) {
            ok = false;
            break;
        }
        cursor += n;
    }
    GlobalUnlock(h);
    if (!ok) { GlobalFree(h); return MD_CLIPBOARD_FILES_ERROR; }
    return write_format(CF_HDROP, h) ? MD_CLIPBOARD_FILES_ERROR : MD_CLIPBOARD_FILES_OK;
}

const MdClipboardBackend *md_clipboard_backend(void) {
    static const MdClipboardBackend b = {revision, read_text, write_text, read_files, write_files};
    return &b;
}
const char *md_clipboard_unavailable_reason(void) { return "Windows clipboard unavailable (interactive desktop required)"; }
