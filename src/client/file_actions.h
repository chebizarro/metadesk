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

/* Modal viewer-thread picker. On success, *path is a malloc-owned local path
 * (UTF-8 on Windows). native_window is an optional HWND on Windows. */
MdFileResult md_file_pick_save(void *native_window, const char *title,
                              const char *suggested_name, char **path);

/* Single-owner stream sink. Append at exact offsets; written is progress in
 * bytes. On disconnect/Cancel, destroy without committing. Any failed append
 * or commit aborts staging. Destroy is required after either outcome. */
MdFileResult md_file_stage_open(const char *path, uint64_t length, MdFileStage **out);
MdFileResult md_file_stage_append(MdFileStage *stage, uint64_t offset,
                                 const void *data, size_t length);
uint64_t md_file_stage_written(const MdFileStage *stage);
/* Optional cancellation check after flush/verification, just before the
 * atomic publish point. It must not destroy or mutate the stage. */
typedef bool (*MdFileCancelled)(void *data);
MdFileResult md_file_stage_commit(MdFileStage *stage, MdFileCancelled cancelled, void *data);
void md_file_stage_destroy(MdFileStage *stage);

#ifdef MD_FILE_ACTIONS_TEST
/* One-shot short write, failed flush, or on-disk truncation before verification. */
void md_file_test_fault(int fault);
#endif

#endif
