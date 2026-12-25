#define COBJMACROS
#include "file_picker_internal.h"

#include <windows.h>
#include <shobjidl.h>
#include <stdlib.h>

static wchar_t *wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    wchar_t *p = n ? calloc((size_t)n, sizeof(*p)) : NULL;
    if (p && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, p, n)) {
        free(p);
        p = NULL;
    }
    return p;
}

MdFileResult md_file_picker_native(void *native_window, const char *title,
                              const char *suggested_name, char **path) {
    *path = NULL;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hr)) return MD_FILE_UNAVAILABLE;
    MdFileResult result = MD_FILE_UNAVAILABLE;
    IFileSaveDialog *dialog = NULL;
    IShellItem *item = NULL;
    PWSTR local = NULL;
    wchar_t *caption = wide(title), *name = wide(suggested_name);
    FILEOPENDIALOGOPTIONS options;
    if (!caption || !name ||
        FAILED(CoCreateInstance(&CLSID_FileSaveDialog, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IFileSaveDialog, (void **)&dialog)) ||
        FAILED(IFileSaveDialog_GetOptions(dialog, &options)) ||
        FAILED(IFileSaveDialog_SetOptions(dialog,
            (options & ~FOS_OVERWRITEPROMPT) | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST)) ||
        FAILED(IFileSaveDialog_SetTitle(dialog, caption)) ||
        FAILED(IFileSaveDialog_SetFileName(dialog, name)))
        goto done;
    hr = IFileSaveDialog_Show(dialog, (HWND)native_window);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) result = MD_FILE_CANCELLED;
    if (FAILED(hr)) goto done;
    result = MD_FILE_IO;
    if (FAILED(IFileSaveDialog_GetResult(dialog, &item)) ||
        FAILED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &local)))
        goto done;
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, local, -1, NULL, 0, NULL, NULL);
    char *utf8 = n ? malloc((size_t)n) : NULL;
    if (utf8 && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, local, -1, utf8, n, NULL, NULL)) {
        *path = utf8;
        result = MD_FILE_OK;
    } else {
        free(utf8);
    }

done:
    CoTaskMemFree(local);
    if (item) IShellItem_Release(item);
    if (dialog) IFileSaveDialog_Release(dialog);
    free(caption);
    free(name);
    CoUninitialize();
    return result;
}
