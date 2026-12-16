#pragma once
#include <adwaita.h>
#include "nip46_pair.h"

/* Pairs a signer on another device (NIP-46) by its bunker:// link or by a code
 * it scans, and saves the account it answers for. Assigns no role. The code is
 * exchanged over the first few of `relays`. `paired` runs on the main thread,
 * once, after the account was saved; it gets the account's public key. */
typedef void (*MdManagerPaired)(const char *pubkey, gpointer data);
AdwDialog *md_manager_pair_dialog_new(const char *directory, const char *const *relays,
    MdManagerPaired paired, gpointer data);

/* Gives up a pairing in progress and closes the dialog. `paired` is not called
 * any more. */
void md_manager_pair_dialog_stop(AdwDialog *dialog);

/* Test seam: stands in for the signer and the OS credential store. */
typedef struct {
    int (*pair)(MdNip46Pairing *, const char *link, const char *const *relays, size_t count,
                MdNip46ShowCode show, void *data, MdNip46Credentials **out);
    MdCredentialStore *(*store)(void);
} MdManagerPairBackend;
void md_manager_pair_set_backend(const MdManagerPairBackend *backend);
