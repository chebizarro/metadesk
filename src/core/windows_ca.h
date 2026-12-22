#ifndef MD_WINDOWS_CA_H
#define MD_WINDOWS_CA_H

#ifdef _WIN32
#include <windows.h>
#include <curl/curl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* Run once at product startup, before nostrc (including the NIP-46 pool
 * and the embedded FIPS copy) initializes any OpenSSL-backed LWS context.
 * These callers don't expose a per-context CA path. The shared UCRT
 * environment supplies OpenSSL's default file without changing user settings. */
static inline bool md_windows_ca_init(void) {
    const char *override = getenv("SSL_CERT_FILE");
    if (override && *override) return true;

    wchar_t path[32768];
    DWORD n = GetModuleFileNameW(NULL, path, ARRAYSIZE(path));
    wchar_t *name = n && n < ARRAYSIZE(path) ? wcsrchr(path, L'\\') : NULL;
    const wchar_t filename[] = L"cacert.pem";
    if (name && ARRAYSIZE(path) - (size_t)(name + 1 - path) >= ARRAYSIZE(filename)) {
        memcpy(name + 1, filename, sizeof(filename));
        DWORD attrs = GetFileAttributesW(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY) &&
            _wputenv_s(L"SSL_CERT_FILE", path) == 0)
            return true;
    }
    fputs("TLS: cannot configure cacert.pem beside the executable; rebuild or reinstall Metadesk\n",
          stderr);
    return false;
}

/* libcurl may set its own compiled-in CAINFO instead of OpenSSL defaults. */
static inline bool md_windows_ca_curl(CURL *curl) {
    const char *path = getenv("SSL_CERT_FILE");
    return !path || !*path || curl_easy_setopt(curl, CURLOPT_CAINFO, path) == CURLE_OK;
}
#endif

#endif
