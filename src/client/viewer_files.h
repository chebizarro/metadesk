#ifndef MD_VIEWER_FILES_H
#define MD_VIEWER_FILES_H
/* Viewer side of explicit Send file / Receive file… transfers over the bound
 * stream. Single UI-thread owner; the caller supplies the wire, the async
 * Save As picker and the clock, so the state machine runs unchanged against
 * a real host in tests. */
#include "feature_wire.h"
#include "file_actions.h"
#include "send_queue.h"

#include <openssl/evp.h>

#define MD_VIEWER_FILE_MAX (64u * 1024u * 1024u)

/* An open local upload. read fills exactly length bytes or fails. */
typedef struct {
    void *handle;
    bool (*read)(void *handle, void *data, size_t length);
    void (*close)(void *handle);
} MdViewerFileSource;

typedef struct {
    void *context;
    /* Assign an ID, admit and queue START. NULL means nothing was queued. */
    MdFeatureOperation *(*start)(void *, MdWireFeature, const cJSON *args);
    bool (*send)(void *, const MdFeatureFrame *, MdFeatureSendClass);
    /* Release queued frames and retire the operation. cancel queues CANCEL. */
    void (*retire)(void *, uint64_t id, MdWireFeature, bool cancel);
    /* Non-blocking Save As (md_file_pick_* in the viewer). */
    MdFilePick *(*pick)(void *, const char *name);
    bool (*pick_poll)(void *, MdFilePick *, MdFileResult *, char **path);
    void (*pick_destroy)(void *, MdFilePick *);
    /* Fence just before the no-replace publish: disconnect or quit. */
    MdFileCancelled cancelled;
} MdViewerFileWire;

typedef struct {
    MdViewerFileWire wire;
    MdFeatureOperation *op;
    uint64_t id;
    MdWireFeature direction;          /* set while picking or transferring */
    MdViewerFileSource source;        /* dropped upload, until cleared */
    char source_name[256];
    char root[33], path[1025];        /* download target captured at Receive */
    char *destination;                /* chosen before the download starts */
    MdFilePick *picker;
    MdFileStage *stage;
    EVP_MD_CTX *hash;
    uint64_t size, progress, deadline;
    const char *status;
    size_t buffered;
    uint8_t buffer[MD_FEATURE_DATA_MAX];
} MdViewerFile;

void md_viewer_file_init(MdViewerFile *, MdViewerFileWire);
/* Release everything except the wire. cancel sends CANCEL for a live START. */
void md_viewer_file_clear(MdViewerFile *, const char *status, bool cancel);
/* Takes ownership of source; it is closed on rejection. size < 0 is unreadable. */
void md_viewer_file_drop(MdViewerFile *, MdViewerFileSource source, int64_t size,
                         const char *name, uint32_t grants);
void md_viewer_file_send(MdViewerFile *, const char *root, const char *path,
                         uint32_t grants, uint64_t now);
/* Opens the Save As picker; START is sent only once a destination is chosen. */
void md_viewer_file_receive(MdViewerFile *, const char *root, const char *path, uint32_t grants);
/* After feature-wire admission (DISPATCH or CANCELLED) of a files frame. */
void md_viewer_file_frame(MdViewerFile *, const MdFeatureFrame *, MdFeatureOperation *,
                          const cJSON *, uint64_t now);
/* linked is false while the session is paused, disconnected or quitting. */
void md_viewer_file_pump(MdViewerFile *, bool linked, uint64_t now);
void md_viewer_file_grants(MdViewerFile *, uint32_t grants);
bool md_viewer_file_busy(const MdViewerFile *);   /* picking or transferring */
bool md_viewer_file_active(const MdViewerFile *); /* busy or holding a dropped file */
#endif
