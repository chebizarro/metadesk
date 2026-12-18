/* Shared by discovery HTTP and the release libwebsockets build. */
#ifndef MD_MACOS_CA_H
#define MD_MACOS_CA_H

#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 1: packaged CA, 0: developer executable (keep default trust), -1: error.
 * Use the executable, not cwd, argv[0], or an environment override. */
static inline int md_macos_ca_file(char file[PATH_MAX]) {
    char executable[PATH_MAX];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size) != 0 || !realpath(executable, file)) {
        fprintf(stderr, "TLS: cannot resolve executable path for CA trust\n");
        return -1;
    }
    char *name = strrchr(file, '/');
    if (!name) return -1;
    *name = '\0';
    const char suffix[] = ".app/Contents/MacOS";
    size_t len = strlen(file);
    if (len < sizeof(suffix) - 1 || strcmp(file + len - (sizeof(suffix) - 1), suffix))
        return 0;
    size_t dir = len - strlen("MacOS");
    const char resource[] = "Resources/cacert.pem";
    if (dir + sizeof(resource) <= PATH_MAX) {
        memcpy(file + dir, resource, sizeof(resource));
        if (access(file, R_OK) == 0) return 1;
        fprintf(stderr, "TLS: cannot read %s; reinstall the Metadesk app\n", file);
    } else {
        fprintf(stderr, "TLS: app path is too long to locate cacert.pem\n");
    }
    return -1;
}

#endif
