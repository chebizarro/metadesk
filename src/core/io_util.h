/* Shared monotonic deadlines and bounded transport writes. */
#ifndef MD_IO_UTIL_H
#define MD_IO_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "md_socket_types.h"
#include "md_time.h" /* md_now_ms(): deadlines below are on its clock */

/* One nonblocking socket send, without changing the open file description.
 * On platforms without MSG_NOSIGNAL the socket must have SO_NOSIGPIPE set. */
ssize_t md_socket_write(MdSocket fd, const void *buf, size_t len);

/* Exclusive writer required. Never changes descriptor flags. Pipes use
 * <=PIPE_BUF writes after POLLOUT; other non-socket fds use one-byte writes
 * (PIPE_BUF readiness guarantees do not apply to terminals). Socket sends
 * are nonblocking per call on POSIX; Windows socket callers must configure
 * nonblocking mode before sharing the socket. committed, when non-NULL, accumulates progress
 * even on failure, allowing callers to detect an incomplete frame. */
int md_fd_write_deadline(MdSocket fd, const void *buf, size_t len,
                         int64_t deadline_ms, bool is_socket, size_t *committed);

/* Sole-reader CRT/POSIX fd read. Timeout returns -1/EAGAIN; EOF returns 0. */
ssize_t md_fd_read_timeout(int fd, void *buf, size_t len, int timeout_ms);

/* Sole-reader fd read. EOF or a signalled stop (POSIX pipe / Win32 event) returns 0. */
ssize_t md_fd_read_until_stop(int fd, void *buf, size_t len, intptr_t stop);

#endif
