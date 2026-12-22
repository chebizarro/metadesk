#ifndef MD_MANAGED_LAUNCH_H
#define MD_MANAGED_LAUNCH_H

#include "identity_resolver.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Private local channel. Only the client endpoint is inherited. It carries
 * public configuration, never signer credentials: the child restores the
 * OS-backed client binding and verifies its public key. Version 5 adds
 * terminal signer restore statuses; manager and client ship together,
 * so a reader accepts its own version only. */
#define MD_MANAGED_LAUNCH_VERSION 5
#define MD_MANAGED_ADDRESS_MAX 8192
#define MD_MANAGED_FIPS_STUN_MAX 8      /* MD_FIPS_EMBED_STUN_MAX */
#define MD_MANAGED_FIPS_URL_MAX 255
#define MD_MANAGED_FIPS_PATH_MAX 1023

typedef struct {
    char address[MD_MANAGED_ADDRESS_MAX + 1];
    char pin[65];
    char signer[65];
    char route[46]; /* optional IPv4/IPv6 literal, never a host identity */
    char relays[MD_RELAY_TARGET_MAX][MD_RELAY_URL_MAX + 1];
    size_t relay_count;
    uint16_t port;
    uint8_t capabilities; /* video is required; input and accessibility are opt-in */
    /* How the client reaches the mesh, as --fips-mode, --fips-stun and
     * --fips-config would say it. "" is the client's default (daemon).
     * "embedded" needs STUN servers or a configuration file, never both;
     * "auto" may carry either or neither. The configuration file is an
     * absolute path. */
    char fips_mode[12];
    char fips_stun[MD_MANAGED_FIPS_STUN_MAX][MD_MANAGED_FIPS_URL_MAX + 1];
    size_t fips_stun_count;
    char fips_config[MD_MANAGED_FIPS_PATH_MAX + 1];
} MdManagedLaunch;

/* Whether the FIPS fields above are a combination the client accepts. */
bool md_managed_launch_fips_valid(const MdManagedLaunch *);
/* One STUN server, written stun:HOST:PORT (IPv6 hosts in brackets). */
bool md_managed_fips_stun_valid(const char *url);

/* Apply local Manager preferences (NULL-terminated STUN list, optional path).
 * A direct route ignores all preferences. Daemon ignores STUN and the path.
 * Returns NULL on success, or an actionable static error string. Previous
 * FIPS fields are cleared even on error. Callers supply their store defaults. */
const char *md_managed_launch_apply_fips(MdManagedLaunch *, const char *mode,
                                        const char *const *stun, const char *config);

typedef enum {
    MD_LAUNCH_RESOLVE = 1, MD_LAUNCH_SIGNER, MD_LAUNCH_RELAY,
    MD_LAUNCH_FIPS, MD_LAUNCH_APPROVAL, MD_LAUNCH_DIAL, MD_LAUNCH_BIND,
    MD_LAUNCH_MEDIA, MD_LAUNCH_CONNECTED, MD_LAUNCH_FAILED, MD_LAUNCH_CANCELLED,
    MD_LAUNCH_CANCEL, MD_LAUNCH_DISCONNECT, MD_LAUNCH_ENDED,
    MD_LAUNCH_RELAY_AUTH, MD_LAUNCH_RELAY_CLOSED, MD_LAUNCH_RELAY_REJECTED,
    MD_LAUNCH_RETRYING = 18, MD_LAUNCH_REVOKED, MD_LAUNCH_REFUSED,
    MD_LAUNCH_FIPS_UNAVAILABLE,
    MD_LAUNCH_SIGNER_RELAY_START, MD_LAUNCH_SIGNER_UNVERIFIED, MD_LAUNCH_SIGNER_KEY_CHANGED,
    MD_LAUNCH_SIGNER_UNANSWERED, MD_LAUNCH_SIGNER_REFUSED, MD_LAUNCH_SIGNER_NO_OK,
    MD_LAUNCH_SIGNER_RELAY_REJECTED,
    /* Local status from a Manager's reader, not a wire message. */
    MD_LAUNCH_VERSION_MISMATCH
} MdLaunchMessage;

const char *md_managed_launch_status_text(MdLaunchMessage);
bool md_managed_launch_signer_failed(MdLaunchMessage);

#if defined(__linux__) || defined(__APPLE__)
/* Strict bounded JSON configuration, followed by typed versioned messages. */
bool md_managed_launch_write(int fd, const MdManagedLaunch *);
/* Version mismatch sets errno=EPROTONOSUPPORT; invalid configuration sets EPROTO. */
bool md_managed_launch_read(int fd, MdManagedLaunch *);
bool md_managed_launch_message_write(int fd, MdLaunchMessage);
/* 1 message, 0 EOF, -1 error (EAGAIN if not ready, EPROTONOSUPPORT for a wrong version). */
int md_managed_launch_message_read(int fd, MdLaunchMessage *, bool nonblocking);
#endif

#ifdef __APPLE__
#include <sys/types.h>
/* Verify a connected same-user Unix stream and suppress SIGPIPE on it. */
bool md_managed_launch_prepare_stream(int fd);
/* Absolute executable path. Returns a POSIX error number or zero. On success
 * the caller owns the nonblocking parent socket and must reap the child,
 * including on write failure. Send configuration immediately after spawning. */
int md_managed_launch_spawn(const char *client, int *fd, pid_t *pid);
#endif
#endif
