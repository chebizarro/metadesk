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

#endif /* MD_FIPS_NODE_KEY_H */
