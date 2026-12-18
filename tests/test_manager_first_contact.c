#include "host-qr.h"
#include "first_contact_vectors.h"
#include <nostr/nip19/nip19.h>
#include <stdlib.h>

int main(void) {
    char key[] = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
    NostrProfilePointer ptr = {.public_key = key};
    char *profile = NULL;
    MD_CHECK(!nostr_nip19_encode_nprofile(&ptr, &profile) && profile);
    if (!profile) return md_test_report();
    check_first_contact(profile, key);
    g_autofree char *uri = g_strconcat(MD_HOST_LINK_PREFIX, profile, NULL);
    g_autofree char *legacy = g_strconcat("nostr:", profile, NULL);
    const char *payloads[] = {profile, uri, legacy, "nostr:nsec1fixture-not-a-key", "desk@example.invalid"};
    for (size_t i = 0; i < G_N_ELEMENTS(payloads); ++i) {
        g_autoptr(GdkTexture) qr = md_manager_qr_texture(payloads[i]);
        MD_CHECK(qr != NULL);
        if (!qr) continue;
        g_autoptr(GBytes) png = gdk_texture_save_to_png_bytes(qr);
        g_autoptr(GError) error = NULL;
        g_autofree char *scan = md_manager_qr_scan(png, &error);
        MD_CHECK(i < 3 ? !error && scan && !strcmp(scan, profile) : error && !scan);
    }
    free(profile);
    return md_test_report();
}
