/* Throwaway-key crypto worker for the private NIP-5F fixture. No user keys. */
#include "signer.h"
#include <nostr/nip17/nip17.h>
#include <json.h>
#include <time.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int execute(MdSigner *s, const char *buffer, bool persistent) {
    cJSON *rpc = cJSON_Parse(buffer);
    cJSON *method = cJSON_GetObjectItemCaseSensitive(rpc, "method");
    cJSON *params = cJSON_GetObjectItemCaseSensitive(rpc, "params");
    cJSON *result = NULL;
    char *out = NULL;
    int rc = -1;
    if (s && cJSON_IsString(method)) {
        if (!strcmp(method->valuestring, "get_public_key")) {
            rc = md_signer_get_pubkey(s, &out);
        } else if (!strcmp(method->valuestring, "sign_event")) {
            char *event = cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(params, "event"));
            if (event) rc = md_signer_sign_event(s, event, &out);
            free(event);
            if (!rc) result = cJSON_Parse(out);
        } else {
            cJSON *peer = cJSON_GetObjectItemCaseSensitive(params, "peer_pub");
            bool encrypt = !strcmp(method->valuestring, "nip44_encrypt");
            cJSON *text = cJSON_GetObjectItemCaseSensitive(params, encrypt ? "plaintext" : "cipher_b64");
            if (cJSON_IsString(peer) && cJSON_IsString(text))
                rc = encrypt ? md_signer_nip44_encrypt(s, peer->valuestring, text->valuestring, &out)
                             : md_signer_nip44_decrypt(s, peer->valuestring, text->valuestring, &out);
        }
    }
    if (!rc && !result) result = cJSON_CreateString(out);
    char *json = result ? cJSON_PrintUnformatted(result) : NULL;
    if (json) puts(json);
    else if (persistent) puts("null");
    bool ok = !rc && json;
    free(json); free(out);
    cJSON_Delete(result); cJSON_Delete(rpc);
    return ok ? 0 : 1;
}

static int history(const char *key, MdSigner *signer) {
    const char *recipient = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
    char *author = NULL;
    if (md_signer_get_pubkey(signer, &author)) return 2;
    int rc = 0;
    for (int i = 0; i < 24; ++i) {
        char content[64];
        snprintf(content, sizeof(content), "{\"type\":\"fixture_history\",\"index\":%d}", i);
        NostrEvent *rumor = nostr_nip17_create_rumor(author, recipient, content, time(NULL) - 120);
        NostrEvent *seal = rumor ? nostr_nip17_create_seal(rumor, key, recipient) : NULL;
        NostrEvent *wrap = seal ? nostr_nip17_create_gift_wrap(seal, recipient) : NULL;
        char *json = wrap ? nostr_event_serialize_compact(wrap) : NULL;
        if (json) puts(json);
        else rc = 2;
        free(json);
        nostr_event_free(wrap);
        nostr_event_free(seal);
        nostr_event_free(rumor);
        if (rc) break;
    }
    free(author);
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3 || (strcmp(argv[1], "host") && strcmp(argv[1], "client"))) return 2;
    bool prefill = argc == 3 && !strcmp(argv[1], "host") && !strcmp(argv[2], "--history");
    bool persistent = argc == 3 && !strcmp(argv[2], "--persistent");
    if (argc == 3 && !prefill && !persistent) return 2;
    const char *key = !strcmp(argv[1], "host")
        ? "0000000000000000000000000000000000000000000000000000000000000001"
        : "0000000000000000000000000000000000000000000000000000000000000002";
    MdSigner *s = md_signer_create_direct(key);
    char buffer[131074];
    if (!s) return 2;
    int rc = 0;
    if (prefill) {
        rc = history(key, s);
    } else if (persistent) {
        while (fgets(buffer, sizeof(buffer), stdin)) {
            if (!strchr(buffer, '\n')) { rc = 2; break; }
            execute(s, buffer, true);
            if (fflush(stdout)) { rc = 2; break; }
        }
        if (ferror(stdin)) rc = 2;
    } else {
        size_t n = fread(buffer, 1, sizeof(buffer) - 1, stdin);
        buffer[n] = 0;
        rc = execute(s, buffer, false);
    }
    md_signer_destroy(s);
    return rc;
}
