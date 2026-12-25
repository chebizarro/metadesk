#ifndef PTY_LAUNCHER_POSIX_H
#define PTY_LAUNCHER_POSIX_H

#include "host_pty.h"

bool host_pty_posix_register(HostPty *);
int host_pty_posix_helper(int argc, char **argv);

#endif
