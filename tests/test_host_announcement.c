#include "host_presence.h"
#include "management_ipc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define SK "0000000000000000000000000000000000000000000000000000000000000001"

static void dm(const char *author, const char *body, const MdNostrDmInfo *info, void *data) {
    (void)author; (void)body; (void)info; (void)data;
}

int main(int argc, char **argv) {
    CHECK(argc >= 4);
    char *pubkey = md_nostr_get_pubkey(SK);
    CHECK(pubkey);
    int64_t now = (int64_t)time(NULL);
    NostrEvent *event = md_host_announcement_event(pubkey, now);
    CHECK(event && !nostr_event_sign(event, SK));
    CHECK(md_host_announcement_valid(event, now + 179));
    CHECK(!md_host_announcement_valid(event, now + 180));
    CHECK(!md_host_announcement_valid(event, now - MD_HOST_ANNOUNCEMENT_SKEW - 1));
    nostr_event_set_content(event, "{\"v\":2}");
    CHECK(!md_host_announcement_valid(event, now));
    nostr_event_free(event);

    MdSigner *signer = md_signer_create_direct(SK);
    MdAccounts *accounts = NULL;
    CHECK(signer && !md_accounts_open(argv[1], NULL, &accounts));
    CHECK(!md_accounts_add(accounts, MD_SIGNER_DIRECT_KEY, pubkey, "fixture host"));
    CHECK(!md_accounts_bind_role(accounts, MD_ACCOUNT_HOST, MD_SIGNER_DIRECT_KEY, pubkey, signer));
    MdAccountBinding *owner = md_accounts_acquire_role(accounts, MD_ACCOUNT_HOST);
    CHECK(owner);
    MdNostrConfig cfg = {.owner=owner, .signer=signer, .relay_urls=(const char **)&argv[3],
        .relay_count=argc-3, .live_only_dms=true};
    MdNostrCallbacks callbacks = {.on_dm=dm};
    MdNostr *n = md_nostr_create(&cfg, &callbacks);
    CHECK(n);
    md_nostr_refresh_allowlist(n);
    CHECK(!md_nostr_wait_history(n, 10000));
    MdHostAccess access;
    CHECK(!md_host_access_init(&access));
    MdManagementIpc *management = md_management_start_host(&access, n, pubkey, argv[2],
        MD_HOST_ACCESS_CAPS, NULL, NULL, false, owner, true);
    CHECK(management);
    printf("READY %d %s\n", MD_HOST_ANNOUNCEMENT_KIND, pubkey);
    fflush(stdout);
    CHECK(getchar() == 'b');
    MdRelayPlan plan = {0};
    for (int i = 3; i < argc; ++i) CHECK(md_relay_plan_add(&plan, argv[i], MD_RELAY_CONFIGURED));
    for (size_t i = 0; i < 2; ++i) {
        MdPublicHosts hosts;
        md_host_announcement_browse(&plan, i ? pubkey : NULL, &hosts);
        CHECK(hosts.requested == (size_t)argc - 3 && hosts.complete == hosts.requested);
        CHECK(hosts.count == 1 && !strcmp(hosts.hosts[0].author, pubkey));
    }
    md_relay_plan_clear(&plan);
    CHECK(getchar() == '\n');
    md_nostr_stop(n);
    md_management_stop(management);
    md_nostr_destroy(n);
    md_host_access_destroy(&access);
    md_account_binding_release(owner);
    md_accounts_destroy(accounts);
    md_signer_destroy(signer);
    free(pubkey);
    return 0;
}
