#ifndef MD_PRIVATE_POSIX_H
#define MD_PRIVATE_POSIX_H

#ifndef _WIN32
#include <stdbool.h>
#include <sys/stat.h>

/* Validate the open descriptor, not a path that can be replaced. */
static inline bool md_private_regular_file(const struct stat *st, uid_t owner) {
    return S_ISREG(st->st_mode) && st->st_uid == owner &&
        st->st_nlink == 1 && (st->st_mode & 07777) == 0600;
}
#endif

#endif
