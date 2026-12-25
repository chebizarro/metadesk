#ifndef MD_CLIENT_CLIPBOARD_FILES_H
#define MD_CLIENT_CLIPBOARD_FILES_H
#include "clipboard.h"
#include "send_queue.h"

typedef struct ClientClipboardFiles ClientClipboardFiles;
typedef struct {
    void *context;
    MdFeatureOperation *(*start)(void *, MdWireFeature, const cJSON *);
    bool (*send)(void *, const MdFeatureFrame *, MdFeatureSendClass);
    void (*retire)(void *, uint64_t, MdWireFeature, bool cancel);
} ClientClipboardWire;

ClientClipboardFiles *client_clipboard_files_create(ClientClipboardWire);
void client_clipboard_files_destroy(ClientClipboardFiles *);
void client_clipboard_files_pump(ClientClipboardFiles *, MdClipboard *, uint32_t grants, uint64_t now);
bool client_clipboard_files_receive(ClientClipboardFiles *, MdClipboard *, const MdFeatureFrame *,
    MdFeatureAdmission, const cJSON *, uint64_t now);
void client_clipboard_files_cancel(ClientClipboardFiles *);
bool client_clipboard_files_busy(const ClientClipboardFiles *);
const char *client_clipboard_files_notice(const ClientClipboardFiles *);
#endif
