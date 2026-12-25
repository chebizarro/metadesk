/* The real Windows picker adapter (file_picker_windows.c) against a fake
 * IFileDialog: options, result conversion and COM lifetimes, no window. */
#define COBJMACROS
#undef NDEBUG
#include "file_picker_internal.h"

#include <shobjidl.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct {
    IShellItem item;
    LONG refs;
    const wchar_t *path;
    HRESULT name;
} FakeItem;

typedef struct {
    IFileDialog dialog;
    LONG refs;
    CLSID clsid;
    IID iid;
    FILEOPENDIALOGOPTIONS options;
    wchar_t title[64], name[64], ok[16];
    HWND owner;
    HRESULT show;
    FakeItem *result;
} FakeDialog;

static FakeDialog fake;
static FakeItem item;
static HRESULT create_result;

static HRESULT STDMETHODCALLTYPE item_query(IShellItem *self, REFIID iid, void **out) {
    (void)iid; *out = self; return S_OK;
}
static ULONG STDMETHODCALLTYPE item_add(IShellItem *self) { return (ULONG)++((FakeItem *)self)->refs; }
static ULONG STDMETHODCALLTYPE item_release(IShellItem *self) { return (ULONG)--((FakeItem *)self)->refs; }
static HRESULT STDMETHODCALLTYPE item_name(IShellItem *self, SIGDN kind, LPWSTR *out) {
    FakeItem *f = (FakeItem *)self;
    assert(kind == SIGDN_FILESYSPATH);
    if (FAILED(f->name)) return f->name;
    size_t bytes = (wcslen(f->path) + 1) * sizeof(wchar_t);
    *out = CoTaskMemAlloc(bytes);
    memcpy(*out, f->path, bytes);
    return S_OK;
}
static IShellItemVtbl item_vtbl = {
    .QueryInterface = item_query, .AddRef = item_add, .Release = item_release,
    .GetDisplayName = item_name,
};

static FakeDialog *self_of(IFileDialog *d) { return (FakeDialog *)d; }
static HRESULT STDMETHODCALLTYPE query(IFileDialog *self, REFIID iid, void **out) {
    (void)iid; *out = self; ++self_of(self)->refs; return S_OK;
}
static ULONG STDMETHODCALLTYPE add_ref(IFileDialog *self) { return (ULONG)++self_of(self)->refs; }
static ULONG STDMETHODCALLTYPE release(IFileDialog *self) { return (ULONG)--self_of(self)->refs; }
static HRESULT STDMETHODCALLTYPE show(IFileDialog *self, HWND owner) {
    self_of(self)->owner = owner;
    return self_of(self)->show;
}
static HRESULT STDMETHODCALLTYPE set_options(IFileDialog *self, FILEOPENDIALOGOPTIONS o) {
    self_of(self)->options = o; return S_OK;
}
static HRESULT STDMETHODCALLTYPE get_options(IFileDialog *self, FILEOPENDIALOGOPTIONS *o) {
    *o = self_of(self)->options; return S_OK;
}
static HRESULT STDMETHODCALLTYPE set_name(IFileDialog *self, LPCWSTR name) {
    wcsncpy(self_of(self)->name, name, 63); return S_OK;
}
static HRESULT STDMETHODCALLTYPE set_title(IFileDialog *self, LPCWSTR title) {
    wcsncpy(self_of(self)->title, title, 63); return S_OK;
}
static HRESULT STDMETHODCALLTYPE set_ok(IFileDialog *self, LPCWSTR label) {
    wcsncpy(self_of(self)->ok, label, 15); return S_OK;
}
static HRESULT STDMETHODCALLTYPE get_result(IFileDialog *self, IShellItem **out) {
    FakeItem *r = self_of(self)->result;
    if (!r) return E_UNEXPECTED;
    ++r->refs;
    *out = &r->item;
    return S_OK;
}
static IFileDialogVtbl dialog_vtbl = {
    .QueryInterface = query, .AddRef = add_ref, .Release = release, .Show = show,
    .SetOptions = set_options, .GetOptions = get_options, .SetFileName = set_name,
    .SetTitle = set_title, .SetOkButtonLabel = set_ok, .GetResult = get_result,
};

static HRESULT fake_create(REFCLSID clsid, REFIID iid, void **out) {
    if (FAILED(create_result)) return create_result;
    fake.clsid = *clsid;
    fake.iid = *iid;
    fake.refs = 1;
    *out = &fake.dialog;
    return S_OK;
}

static void arm(HRESULT shown, FakeItem *result) {
    memset(&fake, 0, sizeof(fake));
    fake.dialog.lpVtbl = &dialog_vtbl;
    fake.options = FOS_ALLOWMULTISELECT | FOS_OVERWRITEPROMPT | FOS_PICKFOLDERS;
    fake.show = shown;
    fake.result = result;
    item = (FakeItem){.item = {.lpVtbl = &item_vtbl}, .path = L"C:\\Users\\fixture\\Quarterly r\u00e9port.pdf"};
    create_result = S_OK;
}

static MdFileResult run(MdFilePickMode mode, HWND owner, char **path) {
    MdFileResult result = md_file_picker_native(mode, owner, "Send file to host",
                                                mode == MD_FILE_PICK_SAVE ? "report.bin" : NULL, path);
    assert(fake.refs == 0 && item.refs == 0); /* every COM reference released */
    return result;
}

int main(void) {
    md_file_picker_test_create = fake_create;
    char *path;
    HWND owner = (HWND)(uintptr_t)0x1234;

    /* Send file…: one existing file-system file, labelled Send. */
    arm(S_OK, &item);
    assert(run(MD_FILE_PICK_OPEN, owner, &path) == MD_FILE_OK);
    assert(!memcmp(&fake.clsid, &CLSID_FileOpenDialog, sizeof(CLSID)) &&
           !memcmp(&fake.iid, &IID_IFileOpenDialog, sizeof(IID)));
    assert(fake.options & FOS_FILEMUSTEXIST && fake.options & FOS_PATHMUSTEXIST &&
           fake.options & FOS_FORCEFILESYSTEM);
    assert(!(fake.options & FOS_ALLOWMULTISELECT) && !(fake.options & FOS_PICKFOLDERS));
    assert(!wcscmp(fake.ok, L"Send") && !wcscmp(fake.title, L"Send file to host") && !fake.name[0]);
    assert(fake.owner == owner);
    assert(path && !strcmp(path, "C:\\Users\\fixture\\Quarterly r\xc3\xa9port.pdf"));
    free(path);

    /* Save As: no overwrite prompt (metadesk refuses existing names itself). */
    arm(S_OK, &item);
    item.path = L"C:\\Users\\fixture\\report (1).bin";
    assert(run(MD_FILE_PICK_SAVE, NULL, &path) == MD_FILE_OK);
    assert(!memcmp(&fake.clsid, &CLSID_FileSaveDialog, sizeof(CLSID)) &&
           !memcmp(&fake.iid, &IID_IFileSaveDialog, sizeof(IID)));
    assert(!(fake.options & FOS_OVERWRITEPROMPT) && fake.options & FOS_PATHMUSTEXIST);
    assert(!wcscmp(fake.name, L"report.bin") && !fake.ok[0]);
    assert(path && !strcmp(path, "C:\\Users\\fixture\\report (1).bin"));
    free(path);

    arm(HRESULT_FROM_WIN32(ERROR_CANCELLED), &item);
    assert(run(MD_FILE_PICK_OPEN, NULL, &path) == MD_FILE_CANCELLED && !path);
    arm(E_FAIL, &item);
    assert(run(MD_FILE_PICK_OPEN, NULL, &path) == MD_FILE_UNAVAILABLE && !path);
    arm(S_OK, NULL);
    assert(run(MD_FILE_PICK_OPEN, NULL, &path) == MD_FILE_IO && !path);
    arm(S_OK, &item);
    item.name = E_FAIL; /* e.g. a virtual shell item with no file-system path */
    assert(run(MD_FILE_PICK_OPEN, NULL, &path) == MD_FILE_IO && !path);
    arm(S_OK, &item);
    create_result = REGDB_E_CLASSNOTREG;
    assert(md_file_picker_native(MD_FILE_PICK_OPEN, NULL, "Send file to host", NULL, &path) ==
           MD_FILE_UNAVAILABLE && !path);
    puts("file picker (Windows adapter): OK");
    return 0;
}
