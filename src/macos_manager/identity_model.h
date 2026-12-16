#import <Foundation/Foundation.h>
#include "accounts.h"
#include "nip46_pair.h"

typedef int (*MDIdentityConnect)(MdSignerType, const char *, MdCredentialStore *, MdSigner **);
typedef BOOL (*MDIdentityNode)(char out[65], void *);
typedef BOOL (*MDIdentityCancelled)(void *);

NSArray<NSDictionary *> *MDIdentityAccounts(NSString *directory, NSString **error);
NSString *MDIdentityError(int rc, MdSignerType backend);
BOOL MDIdentityLocalNode(char out[65], void *unused);
/* expected is the previous role's stable account ID, or the empty string for
 * unassigned. A nil account unbinds. The store and seams are borrowed. */
NSString *MDIdentityBind(NSString *directory, MdCredentialStore *store, MdAccountRole role,
    NSDictionary *account, NSString *expected, BOOL fips, MDIdentityConnect connect,
    MDIdentityNode node, MDIdentityCancelled cancelled, void *context);
BOOL MDIdentitySupportsBackend(MdSignerType backend);
NSString *MDIdentityAdd(NSString *directory, MdSignerType backend, NSString *publicKey, NSString *label);
NSString *MDIdentityLabel(NSString *directory, NSDictionary *account, NSString *label);
/* Pairs a remote signer (NIP-46) and saves the account it answers for, adding
 * it or replacing the pairing of one that is already saved. Assigns no role.
 * Worker-only: it waits for a person. With a link, that is a bunker:// link from
 * the signer; with nil, `show` gets a nostrconnect:// code for the signer to
 * scan (on the calling thread), exchanged over `relays`. Both contain one-time
 * secrets: never log them. `account` receives the saved account's ID. pair is
 * a test seam; NULL asks a real signer. */
typedef int (*MDIdentityPairer)(MdNip46Pairing *, const char *link, const char *const *relays, size_t count,
    MdNip46ShowCode show, void *data, MdNip46Credentials **out);
NSString *MDIdentityPair(NSString *directory, MdCredentialStore *store, MdNip46Pairing *pairing,
    NSString *link, NSArray<NSString *> *relays, NSString *label, void (^show)(NSString *code),
    MDIdentityPairer pair, NSString **account);
NSString *MDIdentityRemove(NSString *directory, MdCredentialStore *store, NSDictionary *account);
