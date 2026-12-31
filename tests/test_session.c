/*
 * metadesk — test_session.c
 * Tests for session JSON serialization and state machine.
 */
#include "session.h"
#include "input_event.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "md_test.h"
#include "session_c7e38e2_request.inc"

/* ── Session request round-trip ──────────────────────────────── */

static void test_request_roundtrip(void) {
    MdSessionRequest req = {
        .capabilities = MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT,
        .tree_format  = MD_TREE_FORMAT_COMPACT,
    };
    strncpy(req.fips_addr, "npub1testaddr", sizeof(req.fips_addr) - 1);

    char *json = md_session_request_to_json(&req);
    MD_CHECK(json != NULL);
    MD_CHECK(strlen(json) > 0);

    /* Verify expected fields are present */
    MD_CHECK(strstr(json, "\"session_request\"") != NULL);
    MD_CHECK(strstr(json, "\"v\":1") != NULL);
    MD_CHECK(strstr(json, "\"video\"") != NULL);
    MD_CHECK(strstr(json, "\"agent\"") != NULL);
    MD_CHECK(strstr(json, "\"input\"") != NULL);
    MD_CHECK(strstr(json, "\"compact\"") != NULL);
    MD_CHECK(strstr(json, "npub1testaddr") != NULL);

    /* Parse back and verify all fields */
    MdSessionRequest out;
    int ret = md_session_request_from_json(json, &out);
    MD_CHECK(ret == 0);
    MD_CHECK(out.capabilities == (MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT));
    MD_CHECK(out.tree_format == MD_TREE_FORMAT_COMPACT);
    MD_CHECK(strcmp(out.fips_addr, "npub1testaddr") == 0);

    free(json);
    printf("  PASS: request round-trip\n");
}

/* ── Session accept round-trip ───────────────────────────────── */

static void test_accept_roundtrip(void) {
    MdSessionAccept acc = {
        .granted = MD_CAP_VIDEO | MD_CAP_AGENT,
        .tree_format = MD_TREE_FORMAT_COMPACT,
    };
    strncpy(acc.session_id, "a1b2c3d4-e5f6-7890-abcd-ef1234567890",
            sizeof(acc.session_id) - 1);

    char *json = md_session_accept_to_json(&acc);
    MD_CHECK(json != NULL);
    MD_CHECK(strlen(json) > 0);

    /* Verify expected fields */
    MD_CHECK(strstr(json, "\"session_accept\"") != NULL);
    MD_CHECK(strstr(json, "\"v\":1") != NULL);
    MD_CHECK(strstr(json, "a1b2c3d4-e5f6-7890-abcd-ef1234567890") != NULL);
    MD_CHECK(strstr(json, "\"video\"") != NULL);
    MD_CHECK(strstr(json, "\"agent\"") != NULL);
    /* input was NOT granted */
    MD_CHECK(strstr(json, "\"input\"") == NULL);
    /* tree_format confirmed as compact */
    MD_CHECK(strstr(json, "\"compact\"") != NULL);

    /* Parse back and verify */
    MdSessionAccept out;
    int ret = md_session_accept_from_json(json, &out);
    MD_CHECK(ret == 0);
    MD_CHECK(out.granted == (MD_CAP_VIDEO | MD_CAP_AGENT));
    MD_CHECK(strcmp(out.session_id, "a1b2c3d4-e5f6-7890-abcd-ef1234567890") == 0);
    MD_CHECK(out.tree_format == MD_TREE_FORMAT_COMPACT);

    free(json);
    printf("  PASS: accept round-trip\n");
}

/* ── Partial capabilities ────────────────────────────────────── */

static void test_single_capability(void) {
    MdSessionRequest req = { .capabilities = MD_CAP_VIDEO };

    char *json = md_session_request_to_json(&req);
    MD_CHECK(json != NULL);
    MD_CHECK(strstr(json, "\"video\"") != NULL);
    MD_CHECK(strstr(json, "\"agent\"") == NULL);
    MD_CHECK(strstr(json, "\"input\"") == NULL);

    MdSessionRequest out;
    MD_CHECK(md_session_request_from_json(json, &out) == 0);
    MD_CHECK(out.capabilities == MD_CAP_VIDEO);

    free(json);
    printf("  PASS: single capability\n");
}

static void test_no_capabilities(void) {
    MdSessionRequest req = { .capabilities = 0 };

    char *json = md_session_request_to_json(&req);
    MD_CHECK(json != NULL);

    MdSessionRequest out;
    MD_CHECK(md_session_request_from_json(json, &out) == 0);
    MD_CHECK(out.capabilities == 0);

    free(json);
    printf("  PASS: no capabilities\n");
}

/* ── Tree format variations ──────────────────────────────────── */

static void test_tree_format_json(void) {
    MdSessionRequest req = {
        .capabilities = MD_CAP_VIDEO,
        .tree_format  = MD_TREE_FORMAT_JSON,
    };

    char *json = md_session_request_to_json(&req);
    MD_CHECK(json != NULL);
    MD_CHECK(strstr(json, "\"json\"") != NULL);

    MdSessionRequest out;
    MD_CHECK(md_session_request_from_json(json, &out) == 0);
    MD_CHECK(out.tree_format == MD_TREE_FORMAT_JSON);

    free(json);
    printf("  PASS: tree format json\n");
}

/* ── Empty fips_addr ─────────────────────────────────────────── */

static void test_empty_fips_addr(void) {
    MdSessionRequest req = {
        .capabilities = MD_CAP_VIDEO,
        .tree_format  = MD_TREE_FORMAT_COMPACT,
    };
    /* fips_addr left empty (zeroed) */

    char *json = md_session_request_to_json(&req);
    MD_CHECK(json != NULL);

    MdSessionRequest out;
    MD_CHECK(md_session_request_from_json(json, &out) == 0);
    MD_CHECK(out.fips_addr[0] == '\0');

    free(json);
    printf("  PASS: empty fips_addr\n");
}

/* ── Empty session_id in accept ──────────────────────────────── */

static void test_empty_session_id(void) {
    MdSessionAccept acc = { .granted = MD_CAP_VIDEO };
    /* session_id left empty */

    char *json = md_session_accept_to_json(&acc);
    MD_CHECK(json != NULL);

    MdSessionAccept out;
    MD_CHECK(md_session_accept_from_json(json, &out) == 0);
    MD_CHECK(out.session_id[0] == '\0');
    MD_CHECK(out.granted == MD_CAP_VIDEO);

    free(json);
    printf("  PASS: empty session_id\n");
}

/* ── Wrong type field rejected ───────────────────────────────── */

static void test_wrong_type_rejected(void) {
    /* session_accept JSON should not parse as session_request */
    MdSessionAccept acc = { .granted = MD_CAP_VIDEO };
    strncpy(acc.session_id, "test-id", sizeof(acc.session_id) - 1);

    char *json = md_session_accept_to_json(&acc);
    MD_CHECK(json != NULL);

    MdSessionRequest req_out;
    int ret = md_session_request_from_json(json, &req_out);
    MD_CHECK(ret == -1); /* wrong type → parse failure */

    free(json);

    /* And vice versa */
    MdSessionRequest req = { .capabilities = MD_CAP_VIDEO };
    json = md_session_request_to_json(&req);
    MD_CHECK(json != NULL);

    MdSessionAccept acc_out;
    ret = md_session_accept_from_json(json, &acc_out);
    MD_CHECK(ret == -1);

    free(json);
    printf("  PASS: wrong type rejected\n");
}

/* ── NULL and invalid input ──────────────────────────────────── */

static void test_null_args(void) {
    /* NULL request/accept → NULL json */
    MD_CHECK(md_session_request_to_json(NULL) == NULL);
    MD_CHECK(md_session_accept_to_json(NULL) == NULL);

    /* NULL json → error */
    MdSessionRequest req;
    MD_CHECK(md_session_request_from_json(NULL, &req) == -1);
    MD_CHECK(md_session_request_from_json("{}", NULL) == -1);

    MdSessionAccept acc;
    MD_CHECK(md_session_accept_from_json(NULL, &acc) == -1);
    MD_CHECK(md_session_accept_from_json("{}", NULL) == -1);

    /* Invalid JSON → error */
    MD_CHECK(md_session_request_from_json("not json", &req) == -1);
    MD_CHECK(md_session_accept_from_json("{broken", &acc) == -1);

    /* Valid JSON but missing type → error */
    MD_CHECK(md_session_request_from_json("{\"v\":1}", &req) == -1);
    MD_CHECK(md_session_accept_from_json("{\"v\":1}", &acc) == -1);

    printf("  PASS: null/invalid args\n");
}

/* ── Capability helpers ──────────────────────────────────────── */

static void test_caps_helpers(void) {
    const char *strs[] = {"video", "agent", "input"};
    uint32_t caps = md_caps_from_strings(strs, 3);
    MD_CHECK(caps == (MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT));

    /* Unknown capability name is ignored */
    const char *strs2[] = {"video", "unknown_cap", "input"};
    caps = md_caps_from_strings(strs2, 3);
    MD_CHECK(caps == (MD_CAP_VIDEO | MD_CAP_INPUT));

    /* Empty array */
    caps = md_caps_from_strings(NULL, 0);
    MD_CHECK(caps == 0);

    /* Round-trip through to_strings */
    caps = MD_CAP_VIDEO | MD_CAP_INPUT;
    const char *out[8];
    int n = md_caps_to_strings(caps, out, 8);
    MD_CHECK(n == 2);
    /* Verify both are present (order depends on cap_table) */
    bool found_video = false, found_input = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(out[i], "video") == 0) found_video = true;
        if (strcmp(out[i], "input") == 0) found_input = true;
    }
    MD_CHECK(found_video);
    MD_CHECK(found_input);

    printf("  PASS: capability helpers\n");
}

/* ── Session state machine ───────────────────────────────────── */

static void test_state_machine(void) {
    MdSession s;
    md_session_init(&s);
    MD_CHECK(s.state == MD_SESSION_IDLE);
    MD_CHECK(s.keepalive_ms == MD_SESSION_KEEPALIVE_DEFAULT_MS);

    /* Host side can accept an incoming session from IDLE */
    MD_CHECK(md_session_accept(&s, "host-side-id", MD_CAP_VIDEO) == 0);
    MD_CHECK(s.state == MD_SESSION_NEGOTIATING);
    MD_CHECK(strcmp(s.session_id, "host-side-id") == 0);

    /* Reset returns DISCONNECTING/NEGOTIATING sessions to IDLE */
    md_session_reset(&s);
    MD_CHECK(s.state == MD_SESSION_IDLE);
    MD_CHECK(s.keepalive_ms == MD_SESSION_KEEPALIVE_DEFAULT_MS);

    /* Can't activate from IDLE */
    MD_CHECK(md_session_activate(&s) == -1);

    /* Request transitions to REQUESTING */
    MD_CHECK(md_session_request(&s, "npub1abc", MD_CAP_VIDEO | MD_CAP_AGENT,
                              MD_TREE_FORMAT_COMPACT) == 0);
    MD_CHECK(s.state == MD_SESSION_REQUESTING);
    MD_CHECK(s.capabilities == (MD_CAP_VIDEO | MD_CAP_AGENT));
    MD_CHECK(s.tree_format == MD_TREE_FORMAT_COMPACT);
    MD_CHECK(strcmp(s.peer_npub, "npub1abc") == 0);

    /* Can't request again from REQUESTING */
    MD_CHECK(md_session_request(&s, "npub1xyz", MD_CAP_VIDEO, MD_TREE_FORMAT_JSON) == -1);

    /* Accept transitions to NEGOTIATING */
    MD_CHECK(md_session_accept(&s, "session-uuid-1", MD_CAP_VIDEO) == 0);
    MD_CHECK(s.state == MD_SESSION_NEGOTIATING);
    MD_CHECK(s.capabilities == MD_CAP_VIDEO); /* granted overrides requested */
    MD_CHECK(strcmp(s.session_id, "session-uuid-1") == 0);

    /* Activate transitions to ACTIVE */
    MD_CHECK(md_session_activate(&s) == 0);
    MD_CHECK(s.state == MD_SESSION_ACTIVE);

    /* Disconnect from ACTIVE */
    MD_CHECK(md_session_disconnect(&s) == 0);
    MD_CHECK(s.state == MD_SESSION_DISCONNECTING);

    /* Reset is the path from DISCONNECTING back to IDLE */
    md_session_reset(&s);
    MD_CHECK(s.state == MD_SESSION_IDLE);
    MD_CHECK(s.session_id[0] == '\0');

    /* Can't disconnect from IDLE */
    md_session_init(&s);
    MD_CHECK(md_session_disconnect(&s) == -1);

    printf("  PASS: state machine\n");
}

static void test_accept_from_idle_host_side(void) {
    MdSession s;
    md_session_init(&s);

    MD_CHECK(md_session_accept(&s, "host-side-session", MD_CAP_VIDEO | MD_CAP_AGENT) == 0);
    MD_CHECK(s.state == MD_SESSION_NEGOTIATING);
    MD_CHECK(s.capabilities == (MD_CAP_VIDEO | MD_CAP_AGENT));
    MD_CHECK(strcmp(s.session_id, "host-side-session") == 0);

    printf("  PASS: accept from IDLE host side\n");
}

static void test_reset_after_disconnect(void) {
    MdSession s;
    md_session_init(&s);

    MD_CHECK(md_session_request(&s, "npub1peer", MD_CAP_VIDEO,
                              MD_TREE_FORMAT_COMPACT) == 0);
    MD_CHECK(md_session_accept(&s, "disconnect-reset-session", MD_CAP_VIDEO) == 0);
    MD_CHECK(md_session_activate(&s) == 0);
    MD_CHECK(md_session_disconnect(&s) == 0);
    MD_CHECK(s.state == MD_SESSION_DISCONNECTING);

    md_session_reset(&s);
    MD_CHECK(s.state == MD_SESSION_IDLE);
    MD_CHECK(s.capabilities == 0);
    MD_CHECK(s.tree_format == MD_TREE_FORMAT_JSON);
    MD_CHECK(s.session_id[0] == '\0');
    MD_CHECK(s.peer_npub[0] == '\0');
    MD_CHECK(s.keepalive_ms == MD_SESSION_KEEPALIVE_DEFAULT_MS);

    printf("  PASS: reset after disconnect\n");
}

static void test_invalid_capability_strings_rejected(void) {
    MdSessionRequest req;
    const char *bad_req = "{\"type\":\"session_request\",\"v\":1,"
                          "\"capabilities\":[\"video\",\"unknown_future_cap\"],"
                          "\"tree_format\":\"json\"}";
    MD_CHECK(md_session_request_from_json(bad_req, &req) == -1);

    const char *bad_req_type = "{\"type\":\"session_request\",\"v\":1,"
                               "\"capabilities\":[\"video\",42],"
                               "\"tree_format\":\"json\"}";
    MD_CHECK(md_session_request_from_json(bad_req_type, &req) == -1);

    MdSessionAccept acc;
    const char *bad_acc = "{\"type\":\"session_accept\",\"v\":1,"
                          "\"session_id\":\"sid\","
                          "\"granted\":[\"agent\",\"unknown_future_cap\"],"
                          "\"tree_format\":\"compact\"}";
    MD_CHECK(md_session_accept_from_json(bad_acc, &acc) == -1);

    printf("  PASS: invalid capability strings rejected\n");
}

/* ── Keepalive timeout ───────────────────────────────────────── */

static void test_keepalive_timeout(void) {
    MdSession s;
    md_session_init(&s);
    md_session_request(&s, "npub1test", MD_CAP_VIDEO, MD_TREE_FORMAT_JSON);
    md_session_accept(&s, "sid", MD_CAP_VIDEO);
    md_session_activate(&s);

    /* Not timed out when no pongs yet */
    MD_CHECK(!md_session_is_timed_out(&s, 100000));

    /* Record a pong */
    md_session_on_pong(&s, 1000);
    MD_CHECK(s.last_pong_ms == 1000);

    /* Not timed out shortly after pong */
    MD_CHECK(!md_session_is_timed_out(&s, 1000 + s.keepalive_ms));

    /* Clock rollback must not underflow into a false timeout */
    MD_CHECK(!md_session_is_timed_out(&s, 999));

    /* Timed out after keepalive * timeout_mult */
    uint64_t timeout = (uint64_t)s.keepalive_ms * MD_SESSION_KEEPALIVE_TIMEOUT_MULT;
    MD_CHECK(timeout == 6000);
    MD_CHECK(!md_session_is_timed_out(&s, 1000 + timeout - 1));
    MD_CHECK(md_session_is_timed_out(&s, 1000 + timeout));

    /* Ping returns true when ACTIVE */
    MD_CHECK(md_session_on_ping(&s, 2000) == true);
    MD_CHECK(s.last_ping_ms == 2000);

    printf("  PASS: keepalive timeout\n");
}

/* ── NULL session handling ───────────────────────────────────── */

static void test_null_session(void) {
    md_session_init(NULL);
    MD_CHECK(md_session_request(NULL, "npub", 0, MD_TREE_FORMAT_JSON) == -1);
    MD_CHECK(md_session_accept(NULL, "id", 0) == -1);
    MD_CHECK(md_session_activate(NULL) == -1);
    MD_CHECK(md_session_disconnect(NULL) == -1);
    md_session_reset(NULL);
    MD_CHECK(md_session_on_ping(NULL, 0) == false);
    md_session_on_pong(NULL, 0);
    MD_CHECK(md_session_is_timed_out(NULL, 0) == false);

    printf("  PASS: null session handling\n");
}

/* ── Tree format negotiation in accept ────────────────────────── */

static void test_accept_tree_format_negotiation(void) {
    /* Compact format round-trips through accept */
    MdSessionAccept acc = {
        .granted = MD_CAP_VIDEO,
        .tree_format = MD_TREE_FORMAT_COMPACT,
    };
    strncpy(acc.session_id, "fmt-test-1", sizeof(acc.session_id) - 1);

    char *json = md_session_accept_to_json(&acc);
    MD_CHECK(json != NULL);
    MD_CHECK(strstr(json, "\"compact\"") != NULL);

    MdSessionAccept out;
    MD_CHECK(md_session_accept_from_json(json, &out) == 0);
    MD_CHECK(out.tree_format == MD_TREE_FORMAT_COMPACT);
    free(json);

    /* JSON format round-trips through accept */
    acc.tree_format = MD_TREE_FORMAT_JSON;
    json = md_session_accept_to_json(&acc);
    MD_CHECK(json != NULL);
    MD_CHECK(strstr(json, "\"json\"") != NULL);

    MD_CHECK(md_session_accept_from_json(json, &out) == 0);
    MD_CHECK(out.tree_format == MD_TREE_FORMAT_JSON);
    free(json);

    /* Missing tree_format in accept defaults to JSON (backwards compat) */
    const char *no_tf = "{\"type\":\"session_accept\",\"v\":1,"
                        "\"session_id\":\"test\",\"granted\":[\"video\"]}";
    MD_CHECK(md_session_accept_from_json(no_tf, &out) == 0);
    MD_CHECK(out.tree_format == MD_TREE_FORMAT_JSON);

    /* Full negotiation flow: request compact → accept confirms compact */
    MdSessionRequest req = {
        .capabilities = MD_CAP_VIDEO | MD_CAP_AGENT,
        .tree_format = MD_TREE_FORMAT_COMPACT,
    };
    char *req_json = md_session_request_to_json(&req);
    MD_CHECK(req_json != NULL);

    MdSessionRequest parsed_req;
    MD_CHECK(md_session_request_from_json(req_json, &parsed_req) == 0);
    MD_CHECK(parsed_req.tree_format == MD_TREE_FORMAT_COMPACT);
    free(req_json);

    /* Host echoes back the format in accept */
    MdSessionAccept host_acc = {
        .granted = MD_CAP_VIDEO,
        .tree_format = parsed_req.tree_format,  /* honour client's preference */
    };
    strncpy(host_acc.session_id, "negotiated-1", sizeof(host_acc.session_id) - 1);

    char *acc_json = md_session_accept_to_json(&host_acc);
    MD_CHECK(acc_json != NULL);

    MdSessionAccept client_acc;
    MD_CHECK(md_session_accept_from_json(acc_json, &client_acc) == 0);
    MD_CHECK(client_acc.tree_format == MD_TREE_FORMAT_COMPACT);
    free(acc_json);

    printf("  PASS: accept tree format negotiation\n");
}

/* ── Request correlation (md-6ns) ─────────────────────────────── */

static void test_request_correlation_roundtrip(void) {
    MdSessionRequest a = { .capabilities = MD_CAP_VIDEO }, b = a;
    MD_CHECK(md_session_request_prepare(&a, 1000000, 10) == 0);
    MD_CHECK(md_session_request_prepare(&b, 1000000, 10) == 0);
    MD_CHECK(strlen(a.request_id) == MD_SESSION_REQUEST_ID_LEN);
    MD_CHECK(strspn(a.request_id, "0123456789abcdef") == MD_SESSION_REQUEST_ID_LEN);
    MD_CHECK(strcmp(a.request_id, b.request_id) != 0); /* fresh per request */
    MD_CHECK(a.issued_at == 1000000 && a.expires_at == 1000010);
    MdSessionRequest c = {0};
    MD_CHECK(md_session_request_prepare(&c, 1000000, 0) == 0 && c.expires_at == 1000001);
    MD_CHECK(md_session_request_prepare(&c, 1000000, 100000) == 0 &&
             c.expires_at == 1000000 + MD_SESSION_REQUEST_MAX_LIFETIME_S);
    MD_CHECK(md_session_request_prepare(NULL, 1000000, 10) == -1);
    MD_CHECK(md_session_request_prepare(&c, 0, 10) == -1);

    char *json = md_session_request_to_json(&a);
    MD_CHECK(json && strstr(json, "\"request_id\"") && strstr(json, "\"expires_at\":1000010"));
    MdSessionRequest parsed;
    MD_CHECK(md_session_request_from_json(json, &parsed) == 0);
    MD_CHECK(strcmp(parsed.request_id, a.request_id) == 0);
    MD_CHECK(parsed.issued_at == a.issued_at && parsed.expires_at == a.expires_at);
    free(json);

    MdSessionAccept acc = { .granted = MD_CAP_VIDEO };
    strcpy(acc.session_id, "sid");
    memcpy(acc.request_id, a.request_id, sizeof(acc.request_id));
    json = md_session_accept_to_json(&acc);
    MdSessionAccept pacc;
    MD_CHECK(json && md_session_accept_from_json(json, &pacc) == 0);
    MD_CHECK(strcmp(pacc.request_id, a.request_id) == 0);
    free(json);
    /* Token-free stream ACK keeps its shape: no request_id unless set. */
    acc.request_id[0] = '\0';
    json = md_session_accept_to_json(&acc);
    MD_CHECK(json && !strstr(json, "request_id"));
    free(json);
}

static void test_request_correlation_strict_parse(void) {
    static const char *bad_requests[] = {
        "{\"type\":\"session_request\",\"request_id\":\"ABCDEF0123456789abcdef0123456789\"}",
        "{\"type\":\"session_request\",\"request_id\":\"abc\"}",
        "{\"type\":\"session_request\",\"request_id\":7}",
        "{\"type\":\"session_request\",\"issued_at\":\"1\"}",
        "{\"type\":\"session_request\",\"issued_at\":1.5}",
        "{\"type\":\"session_request\",\"expires_at\":-4}",
        "{\"type\":\"session_request\",\"expires_at\":1e300}",
    };
    MdSessionRequest req;
    for (size_t i = 0; i < sizeof(bad_requests) / sizeof(bad_requests[0]); i++)
        MD_CHECK(md_session_request_from_json(bad_requests[i], &req) == -1);
    MdSessionAccept acc;
    MD_CHECK(md_session_accept_from_json(
        "{\"type\":\"session_accept\",\"session_id\":\"x\",\"request_id\":\"zz\"}", &acc) == -1);
    /* Legacy (uncorrelated) messages still parse, so callers can report them. */
    MD_CHECK(md_session_request_from_json("{\"type\":\"session_request\"}", &req) == 0);
    MD_CHECK(!req.request_id[0] && req.issued_at == 0 && req.expires_at == 0);
}

static void test_request_freshness(void) {
    const int64_t now = 2000000;
    MdSessionRequest req = {0};
    MD_CHECK(md_session_request_freshness(&req, now, now) == MD_SESSION_REQUEST_UNCORRELATED);
    MD_CHECK(md_session_request_freshness(NULL, now, now) == MD_SESSION_REQUEST_UNCORRELATED);
    MD_CHECK(md_session_request_prepare(&req, now, 10) == 0);
    MD_CHECK(md_session_request_freshness(&req, now, now) == MD_SESSION_REQUEST_FRESH);
    MD_CHECK(md_session_request_freshness(&req, now + 10 + MD_SESSION_CLOCK_SKEW_S, now) ==
             MD_SESSION_REQUEST_FRESH);
    MD_CHECK(md_session_request_freshness(&req, now + 11 + MD_SESSION_CLOCK_SKEW_S, now) ==
             MD_SESSION_REQUEST_EXPIRED);
    MD_CHECK(md_session_request_freshness(&req, now - MD_SESSION_CLOCK_SKEW_S - 1, now) ==
             MD_SESSION_REQUEST_FUTURE);
    MD_CHECK(md_session_request_freshness(&req, now, now - MD_SESSION_CLOCK_SKEW_S - 1) ==
             MD_SESSION_REQUEST_RUMOR_SKEW);
    MD_CHECK(md_session_request_freshness(&req, now, now + MD_SESSION_CLOCK_SKEW_S + 1) ==
             MD_SESSION_REQUEST_RUMOR_SKEW);
    MdSessionRequest w = req;
    w.expires_at = w.issued_at;
    MD_CHECK(md_session_request_freshness(&w, now, now) == MD_SESSION_REQUEST_BAD_WINDOW);
    w.expires_at = w.issued_at + MD_SESSION_REQUEST_MAX_LIFETIME_S + 1;
    MD_CHECK(md_session_request_freshness(&w, now, now) == MD_SESSION_REQUEST_BAD_WINDOW);
    MD_CHECK(strcmp(md_session_request_freshness_name(MD_SESSION_REQUEST_EXPIRED), "expired") == 0);
}

static void test_accept_matches_request(void) {
    const int64_t now = 3000000;
    MdSessionRequest req = { .capabilities = MD_CAP_VIDEO | MD_CAP_AGENT };
    MD_CHECK(md_session_request_prepare(&req, now, 10) == 0);
    MdSessionAccept acc = { .granted = MD_CAP_VIDEO };
    strcpy(acc.session_id, "sid");
    memset(acc.stream_token, 'b', 64);
    memcpy(acc.request_id, req.request_id, sizeof(acc.request_id));
    MD_CHECK(md_session_accept_matches_request(&acc, &req, now + 1));

    MdSessionAccept x = acc; /* another request's answer */
    x.request_id[0] = x.request_id[0] == 'a' ? 'b' : 'a';
    MD_CHECK(!md_session_accept_matches_request(&x, &req, now + 1));
    x = acc; x.request_id[0] = '\0'; /* legacy host / uncorrelated */
    MD_CHECK(!md_session_accept_matches_request(&x, &req, now + 1));
    x = acc; x.stream_token[0] = '\0'; /* token-free ACK is not an acceptance */
    MD_CHECK(!md_session_accept_matches_request(&x, &req, now + 1));
    x = acc; x.session_id[0] = '\0';
    MD_CHECK(!md_session_accept_matches_request(&x, &req, now + 1));
    x = acc; x.granted = 0;
    MD_CHECK(!md_session_accept_matches_request(&x, &req, now + 1));
    x = acc; x.granted = MD_CAP_INPUT; /* beyond the request */
    MD_CHECK(!md_session_accept_matches_request(&x, &req, now + 1));
    /* Rumor predating the request (beyond skew) is a replay. */
    MD_CHECK(!md_session_accept_matches_request(&acc, &req, now - MD_SESSION_CLOCK_SKEW_S - 1));
    MD_CHECK(md_session_accept_matches_request(&acc, &req, now - MD_SESSION_CLOCK_SKEW_S));
    MdSessionRequest idle = {0};
    MD_CHECK(!md_session_accept_matches_request(&acc, &idle, now));
    MD_CHECK(!md_session_accept_matches_request(NULL, &req, now));
}

static void test_session_reject(void) {
    MdSessionRequest req = {.capabilities = MD_CAP_VIDEO};
    MD_CHECK(md_session_request_prepare(&req, 1000, 30) == 0);
    MdSessionReject reject = {.reason = "capture_unavailable"}, parsed;
    memcpy(reject.request_id, req.request_id, sizeof(reject.request_id));
    char *json = md_session_reject_to_json(&reject);
    MD_CHECK(json && md_session_reject_from_json(json, &parsed) == 0);
    MD_CHECK(!strcmp(parsed.reason, reject.reason));
    MD_CHECK(md_session_reject_matches_request(&parsed, &req, 1000));
    MD_CHECK(!md_session_reject_matches_request(&parsed, &req, 900));
    MD_CHECK(md_session_request_prepare(&req, 1000, 30) == 0);
    MD_CHECK(!md_session_reject_matches_request(&parsed, &req, 1000));
    MD_CHECK(strstr(md_session_reject_message(&parsed), "authorize screen sharing"));
    char *invalid = malloc(strlen(json) + 3);
    sprintf(invalid, "%s{}", json);
    MD_CHECK(md_session_reject_from_json(invalid, &parsed) < 0);
    free(invalid); free(json);
    strcpy(reject.reason, "busy");
    json = md_session_reject_to_json(&reject);
    MD_CHECK(json && !md_session_reject_from_json(json, &parsed) && !strcmp(parsed.reason, "busy"));
    free(json);
    strcpy(reject.reason, "request_refused");
    json = md_session_reject_to_json(&reject);
    MD_CHECK(json && md_session_reject_from_json(json, &parsed) == 0); free(json);
    strcpy(reject.reason, "unknown");
    MD_CHECK(!md_session_reject_to_json(&reject));
    MD_CHECK(md_session_reject_from_json("{\"type\":\"session_reject\",\"v\":1,\"reason\":\"capture_unavailable\"}", &parsed) < 0);
    MD_CHECK(!parsed.request_id[0]);
    MD_CHECK(md_session_reject_from_json("{\"type\":\"session_accept\"}", &parsed) < 0);
}

static void test_tls_signaling(void) {
    MdSessionRequest req = {0}, parsed;
    MD_CHECK(md_session_request_prepare(&req, 1000, 30) == 0);
    MD_CHECK(req.stream_tls);
    char *json = md_session_request_to_json(&req);
    MD_CHECK(md_session_request_from_json(json, &parsed) == 0 && parsed.stream_tls);
    free(json);
    MD_CHECK(md_session_request_from_json("{\"type\":\"session_request\",\"capabilities\":[]}", &parsed) == 0);
    MD_CHECK(!parsed.stream_tls); /* parse legacy for explicit policy refusal */
    MD_CHECK(md_session_request_from_json("{\"type\":\"session_request\",\"stream_tls\":true}", &parsed) < 0);
    MdSessionAccept acc = {.session_id = "pin-test"}, answer;
    memset(acc.tls_cert_sha256, 'a', 64);
    json = md_session_accept_to_json(&acc);
    MD_CHECK(md_session_accept_from_json(json, &answer) == 0);
    MD_CHECK(!strcmp(answer.tls_cert_sha256, acc.tls_cert_sha256));
    free(json);
    const char *bad[] = {"null", "false", "123", "\"abcd\"",
        "\"gggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggg\""};
    for (unsigned i = 0; i < sizeof(bad)/sizeof(bad[0]); i++) {
        char input[256];
        snprintf(input, sizeof(input), "{\"type\":\"session_accept\",\"tls_cert_sha256\":%s}", bad[i]);
        MD_CHECK(md_session_accept_from_json(input, &answer) < 0);
    }
}

/* fips_node (md-yqcl.7): optional, a bech32 npub, strict when present. */
static void test_fips_node_field(void) {
    const char *node = "npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6";
    MD_CHECK(md_session_fips_node_valid(node));
    MD_CHECK(!md_session_fips_node_valid(NULL) && !md_session_fips_node_valid(""));
    MD_CHECK(!md_session_fips_node_valid("npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w7"));
    MD_CHECK(!md_session_fips_node_valid(
        "3bf0c63fcb93463407af97a5e5ee64fa883d107ef9e558472c4eb9aaaefa459d"));

    MdSessionRequest req = {0}, parsed_req;
    MD_CHECK(md_session_request_prepare(&req, 1000, 30) == 0);
    char *json = md_session_request_to_json(&req);
    MD_CHECK(json && !strstr(json, "fips_node")); /* absent: the account's own node */
    MD_CHECK(md_session_request_from_json(json, &parsed_req) == 0 && !parsed_req.fips_node[0]);
    free(json);
    snprintf(req.fips_node, sizeof(req.fips_node), "%s", node);
    json = md_session_request_to_json(&req);
    MD_CHECK(json && md_session_request_from_json(json, &parsed_req) == 0);
    MD_CHECK(!strcmp(parsed_req.fips_node, node));
    MD_CHECK(!strcmp(parsed_req.request_id, req.request_id));
    free(json);
    snprintf(req.fips_node, sizeof(req.fips_node), "not-a-node");
    MD_CHECK(md_session_request_to_json(&req) == NULL); /* never sealed */

    MdSessionAccept acc = {.session_id = "node-test"}, parsed_acc;
    memset(acc.tls_cert_sha256, 'a', 64);
    json = md_session_accept_to_json(&acc);
    MD_CHECK(json && !strstr(json, "fips_node"));
    MD_CHECK(md_session_accept_from_json(json, &parsed_acc) == 0 && !parsed_acc.fips_node[0]);
    free(json);
    snprintf(acc.fips_node, sizeof(acc.fips_node), "%s", node);
    json = md_session_accept_to_json(&acc);
    MD_CHECK(json && md_session_accept_from_json(json, &parsed_acc) == 0);
    MD_CHECK(!strcmp(parsed_acc.fips_node, node));
    MD_CHECK(!strcmp(parsed_acc.tls_cert_sha256, acc.tls_cert_sha256));
    free(json);
    snprintf(acc.fips_node, sizeof(acc.fips_node), "npub1short");
    MD_CHECK(md_session_accept_to_json(&acc) == NULL);

    /* A present but malformed node fails the whole message: the dialled
     * peer is never guessed. */
    const char *bad[] = {"null", "true", "7", "\"\"", "\"npub1short\"",
        "\"3bf0c63fcb93463407af97a5e5ee64fa883d107ef9e558472c4eb9aaaefa459d\"",
        "\"npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w7\"",
        "[\"npub180cvv07tjdrrgpa0j7j7tmnyl2yr6yr7l8j4s3evf6u64th6gkwsyjh6w6\"]"};
    for (unsigned i = 0; i < sizeof(bad)/sizeof(bad[0]); i++) {
        char input[512];
        snprintf(input, sizeof(input),
                 "{\"type\":\"session_accept\",\"session_id\":\"x\",\"fips_node\":%s}", bad[i]);
        MD_CHECK(md_session_accept_from_json(input, &parsed_acc) < 0);
        MD_CHECK(!parsed_acc.session_id[0] && !parsed_acc.fips_node[0]);
        snprintf(input, sizeof(input),
                 "{\"type\":\"session_request\",\"capabilities\":[],\"fips_node\":%s}", bad[i]);
        MD_CHECK(md_session_request_from_json(input, &parsed_req) < 0);
        MD_CHECK(!parsed_req.fips_node[0]);
    }
}

static MdSessionGrantResult receive_grants(const char *json, bool live, MdSessionGrants *current) {
    cJSON *root = cJSON_Parse(json);
    MdSessionGrantResult result = md_session_grants_receive(root, live, "bound", current);
    cJSON_Delete(root);
    return result;
}

static void test_live_grants(void) {
    MdSessionRequest req;
    MdSessionAccept acc;
    MD_CHECK(!md_session_request_from_json("{\"type\":\"session_request\"}", &req) &&
        !req.live_grants && !req.file_credit_window && !req.audio_credit_window);
    req.file_credit_window = true;
    req.audio_credit_window = true;
    char *request = md_session_request_to_json(&req);
    MD_CHECK(request && !md_session_request_from_json(request, &req) && req.file_credit_window && req.audio_credit_window);
    free(request);
    MD_CHECK(md_session_request_from_json("{\"type\":\"session_request\",\"file_credit_window\":1}", &req) < 0);
    MD_CHECK(!md_session_accept_from_json("{\"type\":\"session_accept\"}", &acc) && !acc.live_grants);
    MD_CHECK(!md_session_request_from_json("{\"type\":\"session_request\",\"live_grants\":false}", &req) && !req.live_grants);
    MD_CHECK(md_session_request_from_json("{\"type\":\"session_request\",\"live_grants\":1}", &req) < 0);
    MD_CHECK(md_session_accept_from_json("{\"type\":\"session_accept\",\"live_grants\":true,\"live_grants\":false}", &acc) < 0);

    MdSessionGrants current = {.revision = 0, .granted = MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT};
    char *json = md_session_grants_json("bound", (MdSessionGrants){.revision = 2, .granted = MD_CAP_VIDEO | MD_CAP_AGENT});
    MD_CHECK(json && receive_grants(json, false, &current) == MD_GRANTS_INVALID);
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_REDUCED);
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_UNCHANGED);
    free(json);
    json = md_session_grants_json("bound", (MdSessionGrants){.revision = 1, .granted = MD_CAP_VIDEO | MD_CAP_AGENT | MD_CAP_INPUT});
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_UNCHANGED);
    free(json);
    json = md_session_grants_json("bound", (MdSessionGrants){.revision = 2, .granted = MD_CAP_VIDEO});
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_INVALID);
    free(json);
    json = md_session_grants_json("bound", (MdSessionGrants){.revision = 3, .granted = MD_CAP_VIDEO | MD_CAP_INPUT});
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_INVALID);
    free(json);

    const char *bad_revision[] = {"0", "-1", "1.25", "9007199254740992", "null", "\"3\"", "1e999"};
    char invalid[256];
    for (size_t i = 0; i < sizeof(bad_revision)/sizeof(*bad_revision); ++i) {
        snprintf(invalid, sizeof(invalid), "{\"type\":\"session_grants\",\"v\":1,"
                 "\"session_id\":\"bound\",\"revision\":%s,\"granted\":[\"video\"]}", bad_revision[i]);
        MD_CHECK(receive_grants(invalid, true, &current) == MD_GRANTS_INVALID);
    }
    const char *bad_masks[] = {"[]", "[\"video\",\"video\"]", "[\"unknown\"]", "[\"agent\",\"video\"]"};
    for (size_t i = 0; i < sizeof(bad_masks)/sizeof(*bad_masks); ++i) {
        snprintf(invalid, sizeof(invalid), "{\"type\":\"session_grants\",\"v\":1,"
                 "\"session_id\":\"bound\",\"revision\":3,\"granted\":%s}", bad_masks[i]);
        MD_CHECK(receive_grants(invalid, true, &current) == MD_GRANTS_INVALID);
    }
    json = md_session_grants_json("bound", (MdSessionGrants){.revision = UINT64_C(9007199254740991), .granted = MD_CAP_VIDEO});
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_REDUCED);
    MD_CHECK(current.granted == MD_CAP_VIDEO && current.revision == UINT64_C(9007199254740991));
    free(json);
    json = md_session_end_json("other");
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_INVALID);
    free(json);
    json = md_session_end_json("bound");
    MD_CHECK(json && receive_grants(json, false, &current) == MD_GRANTS_INVALID);
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_REVOKED);
    free(json);
}

/* Canonical base-only field order from c7e38e2:src/core/session.c;
 * the old stream ACK used the accept serializer without the token. */
static void test_legacy_wire(void) {
#define LEGACY_TOKEN "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define LEGACY_ACCEPT "{\"type\":\"session_accept\",\"v\":1,\"session_id\":\"bound\","
#define LEGACY_TAIL "\"granted\":[\"video\"],\"tree_format\":\"json\"}"
    static const char request[] = "{\"live_grants\":true,\"type\":\"session_request\",\"v\":1,"
        "\"capabilities\":[\"video\"],\"tree_format\":\"json\"}";
    static const char accept[] = LEGACY_ACCEPT "\"live_grants\":true,\"stream_token\":\""
        LEGACY_TOKEN "\"," LEGACY_TAIL;
    static const char bind[] = "{\"type\":\"session_bind\",\"v\":1,\"session_id\":\"bound\","
        "\"stream_token\":\"" LEGACY_TOKEN "\"}";
    static const char ack[] = LEGACY_ACCEPT LEGACY_TAIL;
    MdSessionRequest req;
    MD_CHECK(!md_session_request_from_json(request, &req));
    MD_CHECK(req.live_grants && req.capabilities == MD_CAP_VIDEO && !req.features);
    char *json = md_session_request_to_json(&req);
    MD_CHECK(json && !strcmp(json, request));
    free(json);

    MdSessionAccept acc;
    MD_CHECK(!md_session_accept_from_json(accept, &acc));
    MD_CHECK(acc.live_grants && acc.granted == MD_CAP_VIDEO && !acc.features);
    json = md_session_accept_to_json(&acc);
    MD_CHECK(json && !strcmp(json, accept));
    free(json);
    json = md_session_bind_to_json(&acc);
    MD_CHECK(json && !strcmp(json, bind));
    free(json);
    MdSession session;
    md_session_init(&session);
    MD_CHECK(!md_session_accept(&session, "bound", MD_CAP_VIDEO));
    strcpy(session.stream_token, LEGACY_TOKEN);
    session.stream_deadline_ms = 100;
    MD_CHECK(!md_session_consume_binding(&session, (const uint8_t *)bind, sizeof(bind)-1, 99));
    MD_CHECK(!md_session_accept_from_json(ack, &acc));
    MD_CHECK(acc.granted == MD_CAP_VIDEO && !acc.features && !acc.stream_token[0]);
    json = md_session_accept_to_json(&acc);
    MD_CHECK(json && !strcmp(json, ack));
    free(json);
#undef LEGACY_TAIL
#undef LEGACY_ACCEPT
#undef LEGACY_TOKEN
}

static void test_features(void) {
    const char *names[MD_FEATURE_COUNT];
    uint32_t features;
    MD_CHECK(md_features_to_strings(MD_FEATURE_ALL, names, MD_FEATURE_COUNT-1) == -1);
    MD_CHECK(md_features_to_strings(MD_FEATURE_ALL, names, MD_FEATURE_COUNT) == MD_FEATURE_COUNT);
    MD_CHECK(!strcmp(names[0], "screenshot") && !strcmp(names[5], "shell"));
    MD_CHECK(md_features_from_strings(names, MD_FEATURE_COUNT, &features) == 0 && features == MD_FEATURE_ALL);

    /* Before features_v1, the parser read known names and ignored extras.
     * Pin that behavior for unrecognized fields, even complex values. */
    MdSessionRequest req;
    MD_CHECK(!md_session_request_from_json("{\"type\":\"session_request\",\"capabilities\":[\"video\"],"
        "\"future_features_v2\":{\"tokens\":[\"x\"]}}", &req) && req.capabilities == MD_CAP_VIDEO && !req.features);
    req.live_grants = true;
    req.features = MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ;
    char *json = md_session_request_to_json(&req);
    MD_CHECK(json && !md_session_request_from_json(json, &req) &&
        req.features == (MD_FEATURE_SCREENSHOT | MD_FEATURE_FILES_READ) && req.capabilities == MD_CAP_VIDEO);
    MdSessionRequest legacy;
    MD_CHECK(!legacy_request_from_json(json, &legacy));
    MD_CHECK(legacy.live_grants && legacy.capabilities == MD_CAP_VIDEO && !legacy.features);
    free(json);
    MD_CHECK(legacy_request_from_json("{\"type\":\"session_request\",\"capabilities\":[\"video\","
        "\"screenshot\"]}", &legacy) < 0);
    const char *bad[] = {"[]", "true", "[7]", "[\"video\"]",
        "[\"screenshot\",\"screenshot\"]", "[\"shell\",\"screenshot\"]", "[\"screenshot\\u0000junk\"]"};
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i) {
        char request[256];
        snprintf(request, sizeof(request), "{\"type\":\"session_request\",\"live_grants\":true,"
            "\"capabilities\":[\"video\"],\"features_v1\":%s}", bad[i]);
        MD_CHECK(md_session_request_from_json(request, &req) == -1);
    }
    MD_CHECK(md_session_request_from_json("{\"type\":\"session_request\",\"capabilities\":[\"video\"],"
        "\"features_v1\":[\"screenshot\"]}", &req) == -1);

    MdSession s;
    md_session_init(&s);
    MD_CHECK(!md_session_accept(&s, "bound", MD_CAP_VIDEO));
    s.features = MD_FEATURE_SCREENSHOT;
    MdSessionAccept acc, parsed;
    MD_CHECK(!md_session_prepare_binding(&s, &acc, 100));
    acc.live_grants = true;
    json = md_session_accept_to_json(&acc);
    MD_CHECK(json && !md_session_accept_from_json(json, &parsed) && parsed.features == s.features);
    free(json);
    acc.features = 0;
    json = md_session_bind_to_json(&acc);
    MD_CHECK(json && md_session_consume_binding(&s, (const uint8_t *)json, strlen(json), 101) < 0);
    free(json);
    acc.features = MD_FEATURE_FILES_READ;
    json = md_session_bind_to_json(&acc);
    MD_CHECK(json && md_session_consume_binding(&s, (const uint8_t *)json, strlen(json), 101) < 0);
    free(json);
    acc.features = s.features;
    json = md_session_bind_to_json(&acc);
    MD_CHECK(json && !md_session_consume_binding(&s, (const uint8_t *)json, strlen(json), 101));
    free(json);

    MdSessionGrants base = {.granted = MD_CAP_VIDEO};
    MdSessionGrants current = {.granted = MD_CAP_VIDEO, .features = MD_FEATURE_ALL};
    MdSessionGrants update = {.revision = 1, .granted = MD_CAP_VIDEO, .features = MD_FEATURE_SCREENSHOT};
    json = md_session_grants_json("bound", update);
    MD_CHECK(json && receive_grants(json, true, &base) == MD_GRANTS_INVALID);
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_REDUCED);
    MD_CHECK(current.features == update.features && current.revision == 1);
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_UNCHANGED);
    free(json);
    update.revision = 2;
    update.features = 0;
    json = md_session_grants_json("bound", update);
    const char *old_grant = "{\"type\":\"session_grants\",\"v\":1,\"session_id\":\"bound\","
        "\"revision\":2,\"granted\":[\"video\"]}";
    MD_CHECK(json && !strcmp(json, old_grant));
    MD_CHECK(receive_grants(old_grant, true, &base) == MD_GRANTS_UNCHANGED && base.revision == 2);
    MD_CHECK(receive_grants(old_grant, true, &current) == MD_GRANTS_REDUCED && !current.features);
    free(json);
    update.revision = 3;
    update.features = MD_FEATURE_SCREENSHOT;
    json = md_session_grants_json("bound", update);
    MD_CHECK(json && receive_grants(json, true, &current) == MD_GRANTS_INVALID);
    free(json);
}

static void test_repeat_wire_extension(void) {
    /* Preserve the old edge IDs and add a distinct kind in the same envelope. */
    MD_CHECK(MD_INPUT_EV_KEY_DOWN == 8 && MD_INPUT_EV_KEY_UP == 9);
    MD_CHECK(MD_INPUT_EV_KEY_REPEAT == 10 && md_input_event_is_edge(10));
    uint8_t body[MD_INPUT_EVENT_MAX_LEN];
    size_t n = md_input_event_pack(body, sizeof(body), MD_INPUT_EV_KEY_REPEAT,
                                  0, 0, 0, "backspace", 9, 0, 0, 0);
    uint8_t kind, detail;
    int16_t x, y;
    const char *key;
    uint16_t len, w, h;
    uint32_t seq;
    MD_CHECK(n == 25 && body[0] == 10);
    MD_CHECK(!md_input_event_unpack(body, n, &kind, &detail, &x, &y,
                                    &key, &len, &w, &h, &seq));
    MD_CHECK(kind == 10 && !detail && !x && !y && len == 9 &&
             !memcmp(key, "backspace", len) && !w && !h && !seq);
}

static void test_input_edge_negotiation(void) {
    /* Legacy means no offer/echo, not a changed bind or packet version. */
    for (unsigned pair = 0; pair < 4; pair++) {
        bool new_viewer = pair & 1, new_host = pair & 2;
        MdSessionRequest req = {.capabilities = MD_CAP_INPUT, .input_edges = new_viewer};
        MD_CHECK(!md_session_request_prepare(&req, 100, 10));
        char *json = md_session_request_to_json(&req);
        MdSessionRequest received;
        MD_CHECK(json && !md_session_request_from_json(json, &received));
        free(json);
        MD_CHECK(received.input_edges == new_viewer);
        MdSessionAccept acc = {.session_id = "test", .granted = MD_CAP_INPUT,
                               .input_edges = new_host && received.input_edges};
        strcpy(acc.request_id, received.request_id);
        memset(acc.stream_token, 'a', 64);
        json = md_session_accept_to_json(&acc);
        MdSessionAccept answer;
        MD_CHECK(json && !md_session_accept_from_json(json, &answer));
        free(json);
        MD_CHECK(md_session_accept_matches_request(&answer, &req, 100));
        MD_CHECK(answer.input_edges == (new_host && new_viewer));
        answer.input_edges = true;
        MD_CHECK(md_session_accept_matches_request(&answer, &req, 100) == new_viewer);
        req.capabilities |= MD_CAP_VIDEO;
        answer.granted = MD_CAP_VIDEO;
        MD_CHECK(!md_session_accept_matches_request(&answer, &req, 100));
    }
    MdSessionRequest req;
    MdSessionAccept acc;
    MD_CHECK(md_session_request_from_json("{\"type\":\"session_request\",\"input_edges\":1}", &req) < 0);
    MD_CHECK(md_session_accept_from_json("{\"type\":\"session_accept\",\"input_edges\":true,"
                                         "\"input_edges\":false}", &acc) < 0);
}

static void test_video_chunk_negotiation(void) {
    for (unsigned pair = 0; pair < 4; ++pair) {
        bool offer = pair & 1, supports = pair & 2;
        MdSessionRequest req = {.capabilities = MD_CAP_VIDEO, .video_chunks = offer};
        MD_CHECK(!md_session_request_prepare(&req, 100, 10));
        char *json = md_session_request_to_json(&req);
        MdSessionRequest parsed = {0};
        MD_CHECK(json && !md_session_request_from_json(json, &parsed));
        MD_CHECK(parsed.video_chunks == offer);
        free(json);
        MdSessionAccept acc = {.session_id = "test", .granted = MD_CAP_VIDEO,
                               .video_chunks = supports && parsed.video_chunks};
        strcpy(acc.request_id, parsed.request_id);
        memset(acc.stream_token, 'a', 64);
        json = md_session_accept_to_json(&acc);
        MdSessionAccept answer = {0};
        MD_CHECK(json && !md_session_accept_from_json(json, &answer));
        free(json);
        MD_CHECK(answer.video_chunks == (offer && supports));
        MD_CHECK(md_session_accept_matches_request(&answer, &req, 100));
        answer.video_chunks = true;
        MD_CHECK(md_session_accept_matches_request(&answer, &req, 100) == offer);
        req.capabilities |= MD_CAP_AGENT;
        answer.granted = MD_CAP_AGENT;
        MD_CHECK(!md_session_accept_matches_request(&answer, &req, 100));
    }
}

int main(void) {
    test_video_chunk_negotiation();
    test_input_edge_negotiation();
    test_repeat_wire_extension();
    test_live_grants();
    test_legacy_wire();
    test_features();
    test_tls_signaling();
    test_fips_node_field();
    printf("test_session (JSON + state machine):\n");

    /* JSON serialization tests */
    test_session_reject();
    test_request_roundtrip();
    test_accept_roundtrip();
    test_single_capability();
    test_no_capabilities();
    test_tree_format_json();
    test_empty_fips_addr();
    test_empty_session_id();
    test_wrong_type_rejected();
    test_null_args();
    test_caps_helpers();
    test_request_correlation_roundtrip();
    test_request_correlation_strict_parse();
    test_request_freshness();
    test_accept_matches_request();

    /* State machine tests */
    test_state_machine();
    test_accept_from_idle_host_side();
    test_reset_after_disconnect();
    test_invalid_capability_strings_rejected();
    test_keepalive_timeout();
    test_null_session();
    test_accept_tree_format_negotiation();

    printf("All session tests passed.\n");
    return md_test_report();
}
