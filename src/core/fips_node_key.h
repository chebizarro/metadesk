/*
 * metadesk — fips_node_key.h
 *
 * The embedded FIPS node's own identity (md-yqcl.7).
 *
 * An embedded node needs a raw secret key, and the account key may live in a
 * remote signer that never releases it. So the node gets a key of its own:
 * generated on first use, one per role and per user on this machine, kept in
 * an owner-only file. It identifies a mesh endpoint and nothing else. It
 * signs no Nostr events and grants no session; the account signer names it
 * in the sealed session request/accept (the fips_node field), and the stream
 * is still bound by the pinned TLS certificate and the one-use token.
 */
#ifndef MD_FIPS_NODE_KEY_H
#define MD_FIPS_NODE_KEY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MD_FIPS_NODE_KEY_LEN 32

/* Malloc-owned default state directory of the embedded node for `role`
 * ("host" or "client"): <metadesk state dir>/fips-<role>. Host and client
 * get separate directories so both can run on one machine without sharing a
 * mesh identity. Computes a path only. NULL if no base directory is known
 * or role is not a plain name. */
char *md_fips_node_default_dir(const char *role);

/* Load the node key kept in `dir`, creating the directory (owner-only) and
 * a fresh random key on first use. Two processes starting at once agree on
 * one key. Returns 0, or -1 with a reason in err: the directory or the key
 * file is not private to this user, is not a regular file of the right
 * size, or cannot be created. Never falls back to a temporary key. Wipe
 * `key` after use. */
int md_fips_node_key_load(const char *dir, uint8_t key[MD_FIPS_NODE_KEY_LEN],
                          char *err, size_t err_len);

/* ── Storage profiles (md-yqcl.10) ─────────────────────────────
 * A build is one of two profiles, set by the packaging script
 * (-Dstorage_profile):
 *   portable  one-click installs: the owner-only file above, always.
 *   native    OS-package installs: the OS secure store (Secret Service,
 *             Keychain, DPAPI). Where no secure store can be used right now
 *             (a headless host with no unlocked keyring) it falls back to
 *             the owner-only file and reports that it did. */
#include "credential_store.h"

typedef enum {
    MD_FIPS_NODE_KEY_FILE = 0,      /* portable profile: owner-only file      */
    MD_FIPS_NODE_KEY_SECURE_STORE,  /* native profile: OS secure store        */
    MD_FIPS_NODE_KEY_FILE_FALLBACK, /* native profile, store unusable: file   */
} MdFipsNodeKeySource;

typedef struct {
    MdFipsNodeKeySource source;
    int store_error; /* MdCredentialError that caused a fallback, else 0 */
} MdFipsNodeKeyInfo;

/* Whether this build uses the native profile. */
bool md_fips_node_key_native_profile(void);

/* The node key for `role` under this build's profile; `dir` is the node's
 * state directory, used for the file. `info` (may be NULL) says where the
 * key came from. 0, or -1 with a reason in err. */
int md_fips_node_key_open(const char *role, const char *dir,
                          uint8_t key[MD_FIPS_NODE_KEY_LEN],
                          MdFipsNodeKeyInfo *info, char *err, size_t err_len);

/* The native profile against a given store (NULL: none available).
 *   - The store holds the key: use it.
 *   - The store works but has no key: take the key from an earlier fallback
 *     file if there is one (the node keeps its identity, and the file is
 *     removed once the store has it), else make a new one; store it.
 *     Two first-ever starts of one role at the same instant may each use
 *     their own key for that one run; later starts agree on the stored one.
 *   - The store is locked or unavailable: the owner-only file, as fallback.
 *     On a machine whose store already holds a key this is a second,
 *     separate identity, used whenever the store is out of reach (a start
 *     over SSH on a desktop machine, say) and kept in its file between
 *     those starts. Each of the two is stable; they are not the same node.
 *   - The stored item is malformed or ambiguous, or the store fails some
 *     other way: an error. A damaged item is never papered over. */
int md_fips_node_key_load_native(MdCredentialStore *store, const char *role, const char *dir,
                                 uint8_t key[MD_FIPS_NODE_KEY_LEN],
                                 MdFipsNodeKeyInfo *info, char *err, size_t err_len);

#endif /* MD_FIPS_NODE_KEY_H */
