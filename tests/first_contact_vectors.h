#pragma once
#include "identity_resolver.h"
#include "md_test.h"
#include <nostr/nip19/nip19.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool cancel_contact(void *data) { return data != NULL; }

/* The same local corpus runs against both Managers' QR fixtures. No live DNS,
 * signer, saved-host mutation or relay is required to exercise these inputs. */
static void check_first_contact(const char *profile, const char *key) {
    char input[MD_IDENTITY_INPUT_MAX + 2], fp[MD_KEY_FINGERPRINT_SIZE];
    const char *valid[] = {"%s", "nostr:%s", MD_HOST_LINK_PREFIX "%s"};
    MdIdentity id;
    MD_CHECK(md_key_fingerprint(key, fp));
    for (size_t i = 0; i < sizeof(valid) / sizeof(*valid); ++i) {
        snprintf(input, sizeof(input), valid[i], profile);
        MD_CHECK(md_identity_parse(input, &id) == MD_RESOLVE_OK);
        MD_CHECK(id.hint_source == MD_HINT_NPROFILE && !strcmp(id.pubkey, key));
        md_identity_clear(&id);
        const char *unwrapped = md_identity_profile_input(input, false);
        MD_CHECK(unwrapped && !strcmp(unwrapped, profile));
        MD_CHECK((md_identity_profile_input(input, true) != NULL) == (i == 2));
        MD_CHECK(md_identity_resolve(unwrapped, key, &id) == MD_RESOLVE_OK);
        md_identity_clear(&id);
    }
    /* CLI resolution still takes identities, not app-handoff URLs. */
    MD_CHECK(md_identity_resolve(input, NULL, &id) == MD_RESOLVE_INVALID);
    char *hints[] = {"wss://relay.example.invalid/"};
    NostrProfilePointer ptr = {.public_key = (char *)key, .relays = hints, .relays_count = 1};
    char *hinted = NULL;
    MD_CHECK(!nostr_nip19_encode_nprofile(&ptr, &hinted) && hinted);
    if (hinted) {
        snprintf(input, sizeof(input), MD_HOST_LINK_PREFIX "%s", hinted);
        MD_CHECK(md_identity_parse(input, &id) == MD_RESOLVE_OK);
        MD_CHECK(id.hint_source == MD_HINT_NPROFILE && id.hint_count == 1 && !strcmp(id.hints[0], hints[0]));
        md_identity_clear(&id);
        free(hinted);
    }
    const char *invalid[] = {
        "metadesk://connect", "metadesk://connect/", "metadesk://other/%s",
        "metadesk://user@connect/%s", "metadesk://connect:42/%s",
        "metadesk://connect//%s", "metadesk://connect/%s/extra",
        "metadesk://connect/%s?token=secret", "metadesk://connect/%s#fragment",
        "metadesk://connect/%%6e%s", "metadesk://connect/nostr:%s",
        "metadesk://connect/https://example.invalid/%s", "metadesk://connect/%s ",
        "metadesk://connect/nprofile1invalid", "metadesk://connect/nsec1private",
        "metadesk://connect/desk@example.invalid", "nostr:metadesk://connect/%s",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        snprintf(input, sizeof(input), invalid[i], profile);
        MD_CHECK(md_identity_parse(input, &id) == MD_RESOLVE_INVALID);
        MD_CHECK(!md_identity_profile_input(input, true));
        MD_CHECK(!md_identity_profile_input(input, false));
    }
    memset(input, 'q', sizeof(input) - 1);
    memcpy(input, MD_HOST_LINK_PREFIX "nprofile1", sizeof(MD_HOST_LINK_PREFIX "nprofile1") - 1);
    input[sizeof(input) - 1] = 0;
    MD_CHECK(!md_identity_profile_input(input, true));

    const char *alias = "desk@example.invalid";
    MD_CHECK(md_identity_parse(alias, &id) == MD_RESOLVE_OK && id.hint_source == MD_HINT_NIP05 && !*id.pubkey);
    MD_CHECK(!md_identity_profile_input(alias, false));
    char json[128], wrong[65];
    snprintf(json, sizeof(json), "{\"names\":{\"desk\":\"%s\"}}", key);
    MD_CHECK(md_identity_from_nip05_json(alias, json, key, &id) == MD_RESOLVE_OK);
    MD_CHECK(id.hint_source == MD_HINT_NIP05 && !strcmp(id.pubkey, key));
    md_identity_clear(&id);
    memcpy(wrong, key, sizeof(wrong));
    wrong[63] = key[63] == '0' ? '1' : '0';
    MD_CHECK(md_identity_from_nip05_json(alias, json, wrong, &id) == MD_RESOLVE_PIN_MISMATCH && !*id.pubkey);
    MD_CHECK(md_identity_resolve_cancellable(alias, NULL, &id, cancel_contact, input) == MD_RESOLVE_CANCELLED);
}
