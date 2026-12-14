/*
 * test_fips_addr.c — FIPS address derivation tests.
 *
 * Validates:
 *   1. npub → fd00::/8 IPv6 derivation matches the FIPS reference algorithm
 *   2. Hex pubkey → IPv6 derivation
 *   3. Bech32 decode correctness
 *   4. Validation helpers
 *   5. DNS name construction
 *   6. MTU constants
 */
#include "fips_addr.h"

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include "md_socket.h"
#include "md_test.h"
typedef struct FipsAddrVector {
    const char *name;
    const char *npub;
    const char *pk_hex;
    const char *fips_ipv6;
} FipsAddrVector;

/* Expected IPv6 outputs are derived from current FIPS identity rules:
 * NodeAddr = SHA-256(pubkey)[0..16], FipsAddress = 0xfd || NodeAddr[0..15]. */
static const FipsAddrVector FIPS_ADDR_VECTORS[] = {
    {
        "nostr test key",
        "npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6",
        "3bf0c63fcb93463407af97a5e5ee64fa883d107ef9e558472c4eb9aaaefa459d",
        "fd10:93b2:8586:6046:e42d:c089:3228:ccff",
    },
    {
        "alternate x-only key",
        "npub1az9xj85cmxv8e9j2k8y02n95nf9txmcv0wax3cqmxtkc6eldt82q8uf283",
        "e88a691e98d9987c964ab1c8f54cb49a4ab36f0c7bba68e01b32ed8d67ed59d4",
        "fd38:8c8c:5473:9616:4641:7f4c:44ac:832b",
    },
    {
        "FIPS test mesh host",
        "npub1qmc3cvfz0yu2hx96nq3gp55zdan2qclealn7xshgr448d3nh6lks7zel98",
        "06f11c31227938ab98ba982280d2826f66a063f9efe7e342e81d6a76c677d7ed",
        "fd00:dc7a:5def:9255:b47f:79a7:199:3d8e",
    },
};

/* ── Test: address derivation produces fd00::/8 prefix ─────── */

static void test_addr_has_fips_prefix(void) {
    TEST("address has fd00::/8 prefix");

    /* Use a well-known test npub — any valid npub will do.
     * npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6 is
     * a commonly used Nostr test key (Jack Dorsey). */
    const char *npub = "npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6";

    char ipv6[MD_FIPS_IPV6_STRLEN];
    int ret = md_fips_addr_from_npub(npub, ipv6, sizeof(ipv6));

    if (ret != 0) {
        FAIL("md_fips_addr_from_npub returned error");
        return;
    }

    /* Verify the address starts with fd */
    if (!md_fips_is_fips_addr(ipv6)) {
        FAIL("address not in fd00::/8 range");
        return;
    }

    /* Parse and check first byte */
    struct in6_addr in6;
    if (inet_pton(AF_INET6, ipv6, &in6) != 1) {
        FAIL("invalid IPv6 string");
        return;
    }

    if (in6.s6_addr[0] != 0xfd) {
        FAIL("first byte is not 0xfd");
        return;
    }

    printf("(%s) ", ipv6);
    PASS();
}

/* ── Test: FIPS identity/address vector compatibility ─────── */

static void test_fips_reference_vectors(void) {
    TEST("FIPS-derived address vectors");

    for (size_t i = 0; i < sizeof(FIPS_ADDR_VECTORS) / sizeof(FIPS_ADDR_VECTORS[0]); i++) {
        const FipsAddrVector *v = &FIPS_ADDR_VECTORS[i];
        char ipv6_npub[MD_FIPS_IPV6_STRLEN];
        char ipv6_hex[MD_FIPS_IPV6_STRLEN];

        int r1 = md_fips_addr_from_npub(v->npub, ipv6_npub, sizeof(ipv6_npub));
        int r2 = md_fips_addr_from_pubkey_hex(v->pk_hex, ipv6_hex, sizeof(ipv6_hex));

        if (r1 != 0) { printf("vector=%s ", v->name); FAIL("npub derivation failed"); return; }
        if (r2 != 0) { printf("vector=%s ", v->name); FAIL("hex derivation failed"); return; }

        if (strcmp(ipv6_npub, v->fips_ipv6) != 0) {
            printf("vector=%s npub=%s expected=%s ", v->name, ipv6_npub, v->fips_ipv6);
            FAIL("npub derivation does not match FIPS output");
            return;
        }

        if (strcmp(ipv6_hex, v->fips_ipv6) != 0) {
            printf("vector=%s hex=%s expected=%s ", v->name, ipv6_hex, v->fips_ipv6);
            FAIL("hex derivation does not match FIPS output");
            return;
        }
    }

    PASS();
}

/* Exercise the bit accumulator with exact outputs, including all high bits. */
static void test_bech32_decode_vectors(void) {
    TEST("bech32 accumulator regression vectors");

    for (size_t i = 0; i < sizeof(FIPS_ADDR_VECTORS) / sizeof(FIPS_ADDR_VECTORS[0]); i++) {
        char hex[65];
        if (md_fips_npub_to_pubkey_hex(FIPS_ADDR_VECTORS[i].npub, hex, sizeof(hex)) != 0 ||
            strcmp(hex, FIPS_ADDR_VECTORS[i].pk_hex) != 0) {
            FAIL("known npub decoded incorrectly"); return;
        }
        /* And back: the encoder gives the very string, from either case. */
        char npub[64], upper[65];
        for (size_t j = 0; j < 65; j++) upper[j] = (char)toupper((unsigned char)hex[j]);
        if (md_fips_pubkey_hex_to_npub(hex, npub, sizeof(npub)) != 0 ||
            strcmp(npub, FIPS_ADDR_VECTORS[i].npub) != 0 ||
            md_fips_pubkey_hex_to_npub(upper, npub, sizeof(npub)) != 0 ||
            strcmp(npub, FIPS_ADDR_VECTORS[i].npub) != 0) {
            FAIL("known key encoded incorrectly"); return;
        }
    }
    {
        char npub[64], small[63];
        if (md_fips_pubkey_hex_to_npub(NULL, npub, sizeof(npub)) == 0 ||
            md_fips_pubkey_hex_to_npub("abcd", npub, sizeof(npub)) == 0 ||
            md_fips_pubkey_hex_to_npub("zz00000000000000000000000000000000000000000000000000000000000001",
                                       npub, sizeof(npub)) == 0 ||
            md_fips_pubkey_hex_to_npub(FIPS_ADDR_VECTORS[0].pk_hex, small, sizeof(small)) == 0) {
            FAIL("bad key or short buffer encoded"); return;
        }
    }

    static const struct {
        const char *npub;
        const char *hex;
    } vectors[] = {
        {
            "npub1qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqzqujme",
            "0000000000000000000000000000000000000000000000000000000000000000",
        },
        {
            "npub1lllllllllllllllllllllllllllllllllllllllllllllllllllsq7lrjw",
            "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
        },
    };
    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
        char hex[65];
        if (md_fips_npub_to_pubkey_hex(vectors[i].npub, hex, sizeof(hex)) != 0 ||
            strcmp(hex, vectors[i].hex) != 0) {
            FAIL("boundary npub decoded incorrectly"); return;
        }
    }

    /* Valid bech32 checksum, 79 all-one data words: maximum 90-char input,
     * but too much payload for a 32-byte npub. Must reject without overflow. */
    const char *max_input =
        "npub1lllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllmnhkce";
    char hex[65];
    if (strlen(max_input) != 90 ||
            md_fips_npub_to_pubkey_hex(max_input, hex, sizeof(hex)) == 0) {
        FAIL("maximal-length oversized npub accepted"); return;
    }

    PASS();
}

/* ── Test: raw pubkey derivation ───────────────────────────── */

static void test_raw_pubkey(void) {
    TEST("raw pubkey derivation");

    uint8_t pubkey[32] = {
        0x3b, 0xf0, 0xc6, 0x3f, 0xcb, 0x93, 0x46, 0x34,
        0x07, 0xaf, 0x97, 0xa5, 0xe5, 0xee, 0x64, 0xfa,
        0x88, 0x3d, 0x10, 0x7e, 0xf9, 0xe5, 0x58, 0x47,
        0x2c, 0x4e, 0xb9, 0xaa, 0xae, 0xfa, 0x45, 0x9d,
    };

    uint8_t addr[16];
    int ret = md_fips_addr_from_pubkey(pubkey, 32, addr);
    if (ret != 0) { FAIL("derivation failed"); return; }

    if (addr[0] != 0xfd) {
        FAIL("first byte not 0xfd");
        return;
    }

    /* Format as string and verify */
    char ipv6[MD_FIPS_IPV6_STRLEN];
    ret = md_fips_addr_to_string(addr, ipv6, sizeof(ipv6));
    if (ret != 0) { FAIL("string format failed"); return; }

    if (!md_fips_is_fips_addr(ipv6)) {
        FAIL("formatted address not FIPS");
        return;
    }

    printf("(%s) ", ipv6);
    PASS();
}

/* ── Test: DNS name construction ───────────────────────────── */

static void test_dns_name(void) {
    TEST("DNS name construction");

    const char *npub = "npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6";
    char dns[256];

    int ret = md_fips_dns_name(npub, dns, sizeof(dns));
    if (ret != 0) { FAIL("dns_name returned error"); return; }

    /* Should end with .fips */
    const char *suffix = strstr(dns, ".fips");
    if (!suffix || suffix[5] != '\0') {
        FAIL("missing .fips suffix");
        return;
    }

    /* Should start with the npub */
    if (strncmp(dns, npub, strlen(npub)) != 0) {
        FAIL("doesn't start with npub");
        return;
    }

    PASS();
}

/* ── Test: validation helpers ──────────────────────────────── */

static void test_validation(void) {
    TEST("validation helpers");

    /* md_fips_is_npub */
    if (!md_fips_is_npub("npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6")) {
        FAIL("valid npub not recognized"); return;
    }
    if (md_fips_is_npub("nsec1abc")) {
        FAIL("nsec accepted as npub"); return;
    }
    if (md_fips_is_npub(NULL)) {
        FAIL("NULL accepted as npub"); return;
    }
    if (md_fips_is_npub("short")) {
        FAIL("short string accepted as npub"); return;
    }

    /* md_fips_is_fips_addr */
    if (!md_fips_is_fips_addr("fd00::1")) {
        FAIL("fd00::1 not recognized"); return;
    }
    if (md_fips_is_fips_addr("::1")) {
        FAIL("::1 accepted as FIPS addr"); return;
    }
    if (md_fips_is_fips_addr(NULL)) {
        FAIL("NULL accepted as FIPS addr"); return;
    }

    PASS();
}

/* ── Test: error handling ──────────────────────────────────── */

static void test_error_handling(void) {
    TEST("error handling");

    char ipv6[MD_FIPS_IPV6_STRLEN];

    /* NULL inputs */
    if (md_fips_addr_from_npub(NULL, ipv6, sizeof(ipv6)) == 0) {
        FAIL("NULL npub accepted"); return;
    }

    /* Invalid npub */
    if (md_fips_addr_from_npub("not-an-npub", ipv6, sizeof(ipv6)) == 0) {
        FAIL("invalid npub accepted"); return;
    }

    /* Checksum must be verified before using npub bytes for address/auth. */
    if (md_fips_addr_from_npub(
            "npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w7",
            ipv6, sizeof(ipv6)) == 0) {
        FAIL("bad checksum npub accepted"); return;
    }

    char pk_hex[65];
    if (md_fips_npub_to_pubkey_hex(
            "npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w7",
            pk_hex, sizeof(pk_hex)) == 0) {
        FAIL("bad checksum npub decoded to hex"); return;
    }

    /* Buffer too small */
    char tiny[5];
    if (md_fips_addr_from_npub(
            "npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6",
            tiny, sizeof(tiny)) == 0) {
        FAIL("tiny buffer accepted"); return;
    }

    /* Invalid hex */
    if (md_fips_addr_from_pubkey_hex("not-hex", ipv6, sizeof(ipv6)) == 0) {
        FAIL("invalid hex accepted"); return;
    }

    /* Wrong length hex */
    if (md_fips_addr_from_pubkey_hex("abcd", ipv6, sizeof(ipv6)) == 0) {
        FAIL("short hex accepted"); return;
    }

    PASS();
}

/* ── Main ────────────────────────────────────────────────────── */

int main(void) {
    printf("test_fips_addr:\n");

    test_addr_has_fips_prefix();
    test_fips_reference_vectors();
    test_bech32_decode_vectors();
    test_raw_pubkey();
    test_dns_name();
    test_validation();
    test_error_handling();

    return md_test_report();
}
