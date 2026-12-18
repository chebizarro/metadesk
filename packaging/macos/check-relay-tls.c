/* Standalone probe: check the exact public-relay transport shipped in the app
 * without loading an account, subscribing, or publishing. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/core/discovery_http.h"

/* Public libnostr SDK entry points. Opaque handles need no build-tree headers. */
typedef struct NostrRelay NostrRelay;
typedef struct GoContext GoContext;
typedef struct _Error Error;
extern NostrRelay *nostr_relay_new(GoContext *, const char *, Error **);
extern bool nostr_relay_connect(NostrRelay *, Error **);
extern bool nostr_relay_wait_established(NostrRelay *, uint32_t, Error **);
extern void nostr_relay_free(NostrRelay *);
extern void nostr_connection_shutdown(void);

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strncmp(argv[1], "https://", 8)) {
        char *document = md_discovery_http_get(argv[1], "application/nostr+json",
                                               true, 15000, NULL);
        if (!document) return 1;
        free(document);
        puts("verified HTTPS discovery response");
        return 0;
    }
    NostrRelay *relay = nostr_relay_new(NULL, argv[1], NULL);
    bool established = relay && nostr_relay_connect(relay, NULL) &&
                       nostr_relay_wait_established(relay, 15000, NULL);
    if (relay) nostr_relay_free(relay);
    nostr_connection_shutdown();
    if (!established) return 1;
    puts("verified WSS upgrade");
    return 0;
}
