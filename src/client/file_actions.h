#ifndef MD_FILE_ACTIONS_H
#define MD_FILE_ACTIONS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MdFileStage MdFileStage;

typedef enum {
    MD_FILE_OK, MD_FILE_CANCELLED, MD_FILE_UNAVAILABLE,
    MD_FILE_EXISTS, MD_FILE_INCOMPLETE, MD_FILE_IO
} MdFileResult;

/* UI-thread handle. Poll on the UI thread; when ready, consume once and
 * destroy. A successful result transfers a malloc-owned local path (UTF-8
 * on Windows). Destroying a pending handle abandons the result without
 * waiting for the OS dialog to close. Parent is an optional NSWindow/HWND. */
typedef struct MdFilePick MdFilePick;
MdFilePick *md_file_pick_save_async(void *parent, const char *title, const char *name);
/* Choose one existing regular file to read (Send file…). Same handle rules. */
MdFilePick *md_file_pick_open_async(void *parent, const char *title);
bool md_file_pick_poll(MdFilePick *pick, MdFileResult *result, char **path);
void md_file_pick_destroy(MdFilePick *pick);

/* Single-owner stream sink. Append at exact offsets; written is progress in
 * bytes. On disconnect/Cancel, destroy without committing. Any failed append
 * or commit aborts staging. Destroy is required after either outcome. */
MdFileResult md_file_stage_open(const char *path, uint64_t length, MdFileStage **out);
/* Start receiving before a destination is known. */
MdFileResult md_file_stage_open_private(uint64_t length, MdFileStage **out);
MdFileResult md_file_stage_append(MdFileStage *stage, uint64_t offset,
                                 const void *data, size_t length);
uint64_t md_file_stage_written(const MdFileStage *stage);
/* Optional cancellation check after flush/verification, just before the
 * atomic publish point. It must not destroy or mutate the stage. */
typedef bool (*MdFileCancelled)(void *data);
MdFileResult md_file_stage_commit(MdFileStage *stage, MdFileCancelled cancelled, void *data);
/* Publish a private stage once a path is chosen; consumes its contents on
 * success or failure. Cross-device copy goes through a verified sibling stage. */
MdFileResult md_file_stage_commit_to(MdFileStage *stage, const char *path,
                                     MdFileCancelled cancelled, void *data);
void md_file_stage_destroy(MdFileStage *stage);

/* Local upload source. The file is opened once and must be a regular file;
 * its size comes from the open handle, so a FileChooser document-portal path
 * (/run/user/UID/doc/ID/NAME) or a file renamed after the pick reads the
 * same object that was measured. read fills exactly length bytes or fails,
 * including when the file shrank. UTF-8 paths on Windows. */
typedef struct MdFileRead MdFileRead;
MdFileResult md_file_read_open(const char *path, MdFileRead **out, uint64_t *size);
bool md_file_read(MdFileRead *file, void *data, size_t length);
void md_file_read_close(MdFileRead *file);

/* True if anything, including a dangling link, already has this name. */
bool md_file_exists(const char *path);
/* malloc-owned absolute form of a command-line path (not resolved). */
char *md_file_absolute(const char *path);
/* Leaf of path with " (N)" before its extension: the first N >= 1 with no
 * existing sibling when probe is set, otherwise N = 1. False if it does not fit. */
bool md_file_suggest_name(const char *path, bool probe, char *out, size_t size);

#ifdef MD_FILE_ACTIONS_TEST
/* One-shot faults 1-3: short write, failed flush, disk truncation; 4: EXDEV. */
void md_file_test_fault(int fault);
#endif

#endif
