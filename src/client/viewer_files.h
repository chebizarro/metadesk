#ifndef MD_VIEWER_FILES_H
#define MD_VIEWER_FILES_H
/* Viewer side of explicit Send file… / Receive file… transfers over the bound
 * stream. Single UI-thread owner; the caller supplies the wire, the async
 * pickers and the clock, so the state machine runs unchanged against a real
 * host in tests. The command-line transfer (--send-file / --receive-file)
 * drives the same machine without pickers. */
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

/* Opens a local regular file as an upload source (md_file_read_*). size is
 * set from the open handle. False leaves *source empty. */
bool md_viewer_file_source_open(const char *path, MdViewerFileSource *source, int64_t *size);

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
    /* Non-blocking open picker for Send file… (polled like pick). */
    MdFilePick *(*pick_open)(void *);
    /* Open the chosen local file (md_viewer_file_source_open in the viewer). */
    bool (*open_source)(void *, const char *path, MdViewerFileSource *, int64_t *size);
} MdViewerFileWire;

/* How the last transfer ended. Each maps to a CLI exit code. */
typedef enum {
    MD_VIEWER_FILE_NONE,        /* nothing finished (idle, or reset without a result) */
    MD_VIEWER_FILE_DONE,        /* sent and verified, or verified and saved */
    MD_VIEWER_FILE_EXISTS,      /* destination name exists; metadesk never replaces */
    MD_VIEWER_FILE_REFUSED,     /* not granted, grant removed, or the host refused */
    MD_VIEWER_FILE_INVALID,     /* receipt mismatch or protocol validation */
    MD_VIEWER_FILE_LOCAL_IO,    /* local file unreadable, too large or not saved */
    MD_VIEWER_FILE_CANCELLED,   /* cancelled, timed out or disconnected */
    MD_VIEWER_FILE_UNCONFIRMED, /* upload published but the host could not confirm durability */
} MdViewerFileOutcome;

typedef struct {
    MdViewerFileWire wire;
    MdFeatureOperation *op;
    uint64_t id;
    MdWireFeature direction;          /* set while picking or transferring */
    MdViewerFileSource source;        /* dropped or chosen upload, until cleared */
    char source_name[256];
    char root[33], path[1025];        /* host target of the current transfer */
    char *destination;                /* chosen before the download starts */
    MdFilePick *picker;
    MdFileStage *stage;
    EVP_MD_CTX *hash;
    uint64_t size, progress, deadline;
    const char *status;
    MdViewerFileOutcome outcome;
    bool chooser_unavailable;         /* a picker reported unavailable; kept across resets */
    char message[1024];               /* status storage for formatted messages */
    size_t buffered;
    uint8_t buffer[MD_FEATURE_DATA_MAX];
} MdViewerFile;

void md_viewer_file_init(MdViewerFile *, MdViewerFileWire);
/* Release everything except the wire. cancel sends CANCEL for a live START.
 * A status records a CANCELLED outcome; NULL resets to NONE. */
void md_viewer_file_clear(MdViewerFile *, const char *status, bool cancel);
/* Takes ownership of source; it is closed on rejection. size < 0 is unreadable. */
void md_viewer_file_drop(MdViewerFile *, MdViewerFileSource source, int64_t size,
                         const char *name, uint32_t grants);
/* Send file…: opens the open picker; the chosen file is prepared as if dropped. */
void md_viewer_file_choose(MdViewerFile *, uint32_t grants);
void md_viewer_file_send(MdViewerFile *, const char *root, const char *path,
                         uint32_t grants, uint64_t now);
/* Opens the Save As picker; START is sent only once a destination is chosen
 * that does not already exist. */
void md_viewer_file_receive(MdViewerFile *, const char *root, const char *path, uint32_t grants);
/* As receive, with an absolute destination instead of the picker. */
void md_viewer_file_receive_to(MdViewerFile *, const char *root, const char *path,
                               const char *destination, uint32_t grants, uint64_t now);
/* Typed local paths, the always-available fallback for a missing or failing
 * native picker. Only a leading "~" (alone or before a separator) becomes
 * home; there is no other expansion. The result must be absolute: "/..." on
 * POSIX, "X:\..." or "\\server\..." on Windows. False on a relative,
 * empty, "~user", homeless or oversized path. */
bool md_viewer_file_expand_path(const char *typed, const char *home, char *out, size_t size);
/* Home for "~": HOME, or USERPROFILE on Windows. May be NULL. */
const char *md_viewer_file_home(void);
/* Send: expand, open with the upload reader (regular file, at most 64 MiB),
 * then send to root/path; an empty path uses the local file name. */
void md_viewer_file_send_local(MdViewerFile *, const char *typed, const char *home,
                               const char *root, const char *path, uint32_t grants, uint64_t now);
/* Receive: expand, then md_viewer_file_receive_to (existing names refused
 * before START, with a suggested free name). */
void md_viewer_file_receive_local(MdViewerFile *, const char *root, const char *path,
                                  const char *typed, const char *home, uint32_t grants, uint64_t now);
/* Hint above the typed-path fields; prominent once a chooser is unavailable. */
const char *md_viewer_file_typed_hint(bool chooser_unavailable, bool flatpak);
/* After feature-wire admission (DISPATCH or CANCELLED) of a files frame. */
void md_viewer_file_frame(MdViewerFile *, const MdFeatureFrame *, MdFeatureOperation *,
                          const cJSON *, uint64_t now);
/* linked is false while the session is paused, disconnected or quitting. */
void md_viewer_file_pump(MdViewerFile *, bool linked, uint64_t now);
void md_viewer_file_grants(MdViewerFile *, uint32_t grants);
bool md_viewer_file_busy(const MdViewerFile *);   /* picking or transferring */
bool md_viewer_file_active(const MdViewerFile *); /* busy or holding a dropped file */

/* metadesk-client --send-file LOCAL --to ROOT[/NAME] or
 * --receive-file ROOT/PATH --save-as LOCAL. */
typedef struct {
    MdWireFeature direction;          /* 0: no command-line transfer */
    char root[33], path[1025];
    char *local;                      /* upload source as given, or absolute destination */
} MdViewerFileCli;

/* Pass the raw option values (NULL when absent). False with a message on a
 * usage error; true with direction 0 when no transfer was requested. */
bool md_viewer_file_cli_parse(MdViewerFileCli *, const char *send, const char *to,
                              const char *receive, const char *save_as,
                              char *error, size_t error_size);
void md_viewer_file_cli_free(MdViewerFileCli *);
/* Local checks before connecting: a readable upload of at most 64 MiB, or a
 * destination that does not exist yet. NONE when the transfer can start. */
MdViewerFileOutcome md_viewer_file_cli_check(const MdViewerFileCli *, char *message, size_t size);
/* Start on a bound session; the outcome is set at once if it cannot start. */
void md_viewer_file_cli_start(MdViewerFile *, const MdViewerFileCli *, uint32_t grants, uint64_t now);
int md_viewer_file_exit_code(MdViewerFileOutcome);
#endif
