/* Viewer audio offer and native source start in each host launch mode (§2.9). */
#include "host_audio_offer.h"
#include "md_test.h"

#define SHOT MD_FEATURE_SCREENSHOT
#define LIVE MD_FEATURE_AUDIO_LIVE
#define RECORD MD_FEATURE_AUDIO_RECORD
#define FILES MD_FEATURE_FILES_READ

typedef struct {
    const char *name;
    uint32_t enabled;
    HostAudioMode mode;
    uint32_t offer;        /* before transports open */
    bool start;            /* open the Linux/Windows endpoint reader */
    uint32_t served;       /* after management, source armed */
} Case;

static void check(const Case *c) {
    md_test_name = c->name;
    HostAudioMode early = c->mode;
    early.management = false; /* not running yet when the offer is first set */
    uint32_t offer = host_audio_stream_offer(c->enabled, &early);
    MD_CHECK(offer == c->offer);
    MD_CHECK(!(offer & RECORD));
    MD_CHECK(host_audio_native_start(c->enabled, &c->mode) == c->start);
    MD_CHECK(host_audio_stream_served(offer, &c->mode, true) == c->served);
    /* Never offered once the source failed to arm, and never widened. */
    MD_CHECK(host_audio_stream_served(offer, &c->mode, false) == (offer & ~(uint32_t)LIVE));
    MD_CHECK(!(host_audio_stream_served(offer, &c->mode, true) & ~offer));
    /* Live audio is never served without a qualified local indicator. */
    if (!host_audio_live_indicator(&c->mode)) MD_CHECK(!(c->served & LIVE));
}

int main(void) {
    const uint32_t all = SHOT | LIVE | RECORD | FILES;
    const Case cases[] = {
        /* Stream-only: no MCP; the indicator is a watched management Stop. */
        { "stream-only background", all, { .source_built = true, .capture = true },
          SHOT | FILES, false, SHOT | FILES },
        { "stream-only bare management endpoint", all,
          { .source_built = true, .capture = true, .management = true },
          SHOT | FILES, false, SHOT | FILES },
        { "stream-only managed", all,
          { .source_built = true, .capture = true, .managed = true, .management = true },
          SHOT | LIVE | FILES, true, SHOT | LIVE | FILES },
        { "stream-only attended", all,
          { .source_built = true, .capture = true, .attended = true, .management = true },
          SHOT | LIVE | FILES, true, SHOT | LIVE | FILES },
        { "stream-only unattended capture with Stop", all,
          { .source_built = true, .capture = true, .capture_unattended = true, .management = true },
          SHOT | LIVE | FILES, true, SHOT | LIVE | FILES },
        { "stream-only unattended capture, management failed", all,
          { .source_built = true, .capture = true, .capture_unattended = true },
          SHOT | LIVE | FILES, false, SHOT | FILES },
        { "stream-only managed, live-only policy", LIVE,
          { .source_built = true, .capture = true, .managed = true, .management = true },
          LIVE, true, LIVE },
        { "stream-only managed, record-only policy", RECORD,
          { .source_built = true, .capture = true, .managed = true, .management = true },
          0, false, 0 },
        { "stream-only managed --no-capture", all,
          { .source_built = true, .managed = true, .management = true },
          SHOT | FILES, false, SHOT | FILES },
        { "stream-only managed, no native source built", all,
          { .capture = true, .managed = true, .management = true },
          SHOT | FILES, false, SHOT | FILES },
        /* Co-host: stdio qualifies; HTTP needs a watched management Stop. */
        { "co-host stdio", all,
          { .source_built = true, .capture = true, .co_host = true, .mcp_stdio = true },
          SHOT | LIVE | FILES, true, SHOT | LIVE | FILES },
        { "co-host stdio with management", all,
          { .source_built = true, .capture = true, .co_host = true, .mcp_stdio = true, .management = true },
          SHOT | LIVE | FILES, true, SHOT | LIVE | FILES },
        { "co-host HTTP with bare management records only", all,
          { .source_built = true, .capture = true, .co_host = true, .management = true },
          SHOT | FILES, true, SHOT | FILES },
        { "co-host HTTP with bare management, live-only policy", LIVE,
          { .source_built = true, .capture = true, .co_host = true, .management = true },
          0, false, 0 },
        { "co-host HTTP managed", all,
          { .source_built = true, .capture = true, .co_host = true, .managed = true, .management = true },
          SHOT | LIVE | FILES, true, SHOT | LIVE | FILES },
        { "co-host HTTP without management", all,
          { .source_built = true, .capture = true, .co_host = true },
          SHOT | FILES, false, SHOT | FILES },
        { "co-host stdio --no-capture", all,
          { .source_built = true, .co_host = true, .mcp_stdio = true },
          SHOT | FILES, false, SHOT | FILES },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) check(&cases[i]);
    return md_test_report();
}
