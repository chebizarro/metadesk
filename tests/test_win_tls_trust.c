/* App-local TLS probe. The public chain is verified offline, with no OS store. */
#include <winsock2.h>
#include <windows.h>
#include <libwebsockets.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "windows_ca.h"
#include "discovery_http.h"

static int outcome;
static int relay_callback(struct lws *wsi, enum lws_callback_reasons reason,
                          void *user, void *in, size_t len) {
    (void)wsi; (void)user; (void)len;
    if (reason == LWS_CALLBACK_CLIENT_ESTABLISHED) outcome = 1;
    if (reason == LWS_CALLBACK_CLIENT_CONNECTION_ERROR) {
        fprintf(stderr, "WSS: %s\n", in ? (const char *)in : "connection error");
        if (in && strstr(in, "tls=invalidca")) outcome = -1;
        else outcome = -2;
    }
    return 0;
}

static int verify_chain(const char *path, const char *hostname) {
    BIO *bio = BIO_new_file(path, "r");
    STACK_OF(X509) *chain = sk_X509_new_null();
    SSL_CTX *tls = SSL_CTX_new(TLS_client_method());
    X509_STORE_CTX *ctx = X509_STORE_CTX_new();
    X509 *leaf = bio ? PEM_read_bio_X509(bio, NULL, NULL, NULL) : NULL;
    int ok = chain && tls && ctx && leaf;
    X509 *cert;
    while (ok && (cert = PEM_read_bio_X509(bio, NULL, NULL, NULL))) {
        if (!sk_X509_push(chain, cert)) { X509_free(cert); ok = 0; }
    }
    ok = ok && SSL_CTX_set_default_verify_file(tls) &&
        X509_STORE_CTX_init(ctx, SSL_CTX_get_cert_store(tls), leaf, chain) &&
        X509_STORE_CTX_set_purpose(ctx, X509_PURPOSE_SSL_SERVER) &&
        X509_VERIFY_PARAM_set1_host(X509_STORE_CTX_get0_param(ctx), hostname, 0) &&
        X509_verify_cert(ctx) == 1;
    if (!ok && ctx) fprintf(stderr, "offline chain rejected: %s\n",
                     X509_verify_cert_error_string(X509_STORE_CTX_get_error(ctx)));
    X509_STORE_CTX_free(ctx);
    SSL_CTX_free(tls);
    sk_X509_pop_free(chain, X509_free);
    X509_free(leaf);
    BIO_free(bio);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (!md_windows_ca_init()) return 2;
    if (argc == 4 && !strcmp(argv[1], "chain")) return verify_chain(argv[2], argv[3]);
    if (argc != 4) return 2;
    int trusted = !strcmp(argv[3], "trusted");
    if (!strcmp(argv[1], "https")) {
        char url[120];
        snprintf(url, sizeof(url), "https://localhost:%s/", argv[2]);
        char *body = md_discovery_http_get_cancellable(url, NULL, false, 5000, NULL, NULL, NULL);
        int ok = trusted ? body && !strcmp(body, "verified") : !body;
        free(body);
        return !ok;
    }

    static const struct lws_protocols protocols[] = {{.name = "test", .callback = relay_callback}, {0}};
    struct lws_context_creation_info info = {
        .port = CONTEXT_PORT_NO_LISTEN, .protocols = protocols,
        .options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT,
    };
    struct lws_context *ctx = lws_create_context(&info);
    if (!ctx) return 2;
    struct lws_client_connect_info dial = {
        .context = ctx, .address = "localhost", .port = atoi(argv[2]),
        .path = "/", .host = "localhost", .ssl_connection = LCCSCF_USE_SSL,
        .local_protocol_name = "test",
    };
    if (lws_client_connect_via_info(&dial)) {
        lws_cancel_service(ctx);
        while (!outcome && lws_service(ctx, 0) >= 0) {}
    }
    lws_context_destroy(ctx);
    return outcome != (trusted ? 1 : -1);
}
