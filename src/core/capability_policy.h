#ifndef MD_CAPABILITY_POLICY_H
#define MD_CAPABILITY_POLICY_H

#include "session.h"

#define MD_POLICY_ROOT_MAX 8
#define MD_POLICY_PATH_MAX 4096

typedef struct {
    char id[33];
    char path[MD_POLICY_PATH_MAX];
} MdCapabilityRoot;

typedef struct {
    uint32_t enabled, stdio;
    char audio_source[256];
    MdCapabilityRoot read_roots[MD_POLICY_ROOT_MAX], write_roots[MD_POLICY_ROOT_MAX];
    size_t read_count, write_count;
    char clipboard_drop[33];
    /* Optional shell overrides: normalized absolute paths, or empty for the
     * account default. The platform launcher checks them when it registers. */
    char shell_executable[MD_POLICY_PATH_MAX], shell_cwd[MD_POLICY_PATH_MAX];
} MdCapabilityPolicy;

/* NULL path loads the default empty policy. On failure out is untouched.
 * Load before opening transport; borrow the result read-only for this run. */
bool md_capability_policy_load(const char *path, MdCapabilityPolicy *out);

#endif
