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

#ifdef MD_FILE_PICKER_TEST
HRESULT (*md_file_picker_test_create)(REFCLSID clsid, REFIID iid, void **out);
#endif

static HRESULT create_dialog(MdFilePickMode mode, IFileDialog **dialog) {
    /* IFileOpenDialog and IFileSaveDialog both extend IFileDialog, which
     * carries every call made below. */
    REFCLSID clsid = mode == MD_FILE_PICK_OPEN ? &CLSID_FileOpenDialog : &CLSID_FileSaveDialog;
    REFIID iid = mode == MD_FILE_PICK_OPEN ? &IID_IFileOpenDialog : &IID_IFileSaveDialog;
#ifdef MD_FILE_PICKER_TEST
    if (md_file_picker_test_create) return md_file_picker_test_create(clsid, iid, (void **)dialog);
#endif
    return CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, iid, (void **)dialog);
}

MdFileResult md_file_picker_native(MdFilePickMode mode, void *native_window, const char *title,
                                   const char *suggested_name, char **path) {
    *path = NULL;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hr)) return MD_FILE_UNAVAILABLE;
    bool open = mode == MD_FILE_PICK_OPEN;
    MdFileResult result = MD_FILE_UNAVAILABLE;
    IFileDialog *dialog = NULL;
    IShellItem *item = NULL;
    PWSTR local = NULL;
    wchar_t *caption = wide(title), *name = open ? NULL : wide(suggested_name);
    FILEOPENDIALOGOPTIONS options;
    if (!caption || (!open && !name) || FAILED(create_dialog(mode, &dialog)) ||
        FAILED(IFileDialog_GetOptions(dialog, &options)))
        goto done;
    if (open) {
        options = (options & ~FOS_ALLOWMULTISELECT & ~FOS_PICKFOLDERS) |
            FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST;
    } else {
        options = (options & ~FOS_OVERWRITEPROMPT) | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
    }
    if (FAILED(IFileDialog_SetOptions(dialog, options)) ||
        FAILED(IFileDialog_SetTitle(dialog, caption)) ||
        (open ? FAILED(IFileDialog_SetOkButtonLabel(dialog, L"Send"))
              : FAILED(IFileDialog_SetFileName(dialog, name))))
        goto done;
    hr = IFileDialog_Show(dialog, (HWND)native_window);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) result = MD_FILE_CANCELLED;
    if (FAILED(hr)) goto done;
    result = MD_FILE_IO;
    if (FAILED(IFileDialog_GetResult(dialog, &item)) ||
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
    if (dialog) IFileDialog_Release(dialog);
    free(caption);
    free(name);
    CoUninitialize();
    return result;
}
