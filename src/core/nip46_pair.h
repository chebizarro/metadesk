#ifndef MD_NIP46_PAIR_H
#define MD_NIP46_PAIR_H
#include "accounts.h"

/* Pairing with a remote signer (NIP-46), in the two ways signers offer:
 * the user pastes the signer's bunker:// link, or scans our nostrconnect://
 * code with it. Both end with credentials for md_accounts_save_pairing().
 *
 * The calls block (network, and a person approving on another device): run
 * them on a worker thread. They end within a few minutes at the latest. */
typedef struct MdNip46Pairing MdNip46Pairing;
MdNip46Pairing *md_nip46_pairing_new(void);
void md_nip46_pairing_free(MdNip46Pairing *);
/* Any thread, also before the call starts. A pairing runs once. */
void md_nip46_pairing_cancel(MdNip46Pairing *);
bool md_nip46_pairing_cancelled(const MdNip46Pairing *);

/* Whether `text` is a usable bunker:// link: a key and at least one relay. */
bool md_nip46_is_link(const char *text);
/* Returns 0 and the credentials, or MD_SIGNER_ERR_INVALID (not a bunker://
 * link), _CONNECT (no relay), _DENIED (refused, a link already used,
 * or a relay that rejects us),
 * _TIMEOUT or _CANCELLED. */
int md_nip46_pair_link(MdNip46Pairing *, const char *link, MdNip46Credentials **out);

/* `show` gets the nostrconnect:// code once we listen for the answer, on the
 * calling thread. It contains a one-time secret: display it, never log it.
 * The signer must be able to reach the same relays. */
typedef void (*MdNip46ShowCode)(const char *code, void *data);
int md_nip46_pair_code(MdNip46Pairing *, const char *const *relays, size_t relay_count,
    MdNip46ShowCode show, void *data, MdNip46Credentials **out);

/* A sentence for the user about a result of either call. */
const char *md_nip46_pair_error_string(int rc);

/* Adds the account, or re-pairs the one that is already there, and stores the
 * credentials in the OS store. NULL or "" keeps an existing label. Binds no
 * role. On failure nothing new is left behind. */
int md_accounts_save_pairing(const char *directory, MdCredentialStore *,
    const MdNip46Credentials *, const char *label);
#endif
