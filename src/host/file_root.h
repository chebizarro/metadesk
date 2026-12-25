#ifndef HOST_FILE_ROOT_H
#define HOST_FILE_ROOT_H

#include "host_files.h"

typedef struct FileRoot FileRoot;
typedef struct FileTransfer FileTransfer;

/* All backend calls run on the I/O worker, except pin/recovery during startup
 * and closing drained roots. Backends must not fall back to path-based I/O. */
FileRoot *file_root_pin(const char *absolute, HostFileDirection);
FileRoot *file_root_pin_clipboard(const char *absolute); /* trusted local parent only */
MdMcpCode file_root_preflight(FileTransfer *); /* verify final does not exist */
bool file_root_recover(FileRoot *); /* caller holds instance and root locks */
void file_root_close(FileRoot *);
bool file_root_ready(const FileRoot *); /* nonblocking */
bool file_root_overlap(FileRoot *, FileRoot *);
MdMcpCode file_root_open(FileRoot *, const char *relative, const char *token,
                         FileTransfer **out, uint64_t *size);
MdMcpCode file_root_read(FileTransfer *, uint64_t, void *, size_t);
MdMcpCode file_root_append(FileTransfer *, uint64_t, const void *, size_t);
MdMcpCode file_root_prepare(FileTransfer *); /* flush, then check identities */
MdMcpCode file_root_publish(FileTransfer *); /* success is the commit point */
MdMcpCode file_root_sync_dir(FileTransfer *);
bool file_root_dispose(FileTransfer *);

#ifdef HOST_FILES_TEST
/* Test-only barriers, never run while holding the service mutex. */
typedef enum {
    FILE_TEST_PARENT, FILE_TEST_READ_CHECKED, FILE_TEST_STAGED,
    FILE_TEST_PUBLISHING, FILE_TEST_CLAIMED, FILE_TEST_PUBLISHED
} FileTestPoint;
extern bool (*host_files_test_hook)(FileTestPoint); /* false injects I/O error */
#define FILE_HOOK(point) (!host_files_test_hook || host_files_test_hook(point))
#else
#define FILE_HOOK(point) true
#endif
#endif
