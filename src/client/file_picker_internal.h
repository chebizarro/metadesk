#ifndef MD_FILE_PICKER_INTERNAL_H
#define MD_FILE_PICKER_INTERNAL_H

#include "file_actions.h"

/* Backend owns one reference until it completes exactly once. Do not retain
 * the title/name beyond this call unless copied (the worker helper copies). */
void md_file_picker_start(MdFilePick *pick, void *parent, const char *title,
                          const char *name);
void md_file_picker_complete(MdFilePick *pick, MdFileResult result, char *path);

#if !defined(__APPLE__) && !defined(MD_FILE_ACTIONS_TEST)
MdFileResult md_file_picker_native(void *parent, const char *title,
                                 const char *name, char **path);
#endif
#endif
