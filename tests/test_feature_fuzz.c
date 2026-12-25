/* Deterministic, bounded fuzzing of the MD_PKT_FEATURE targets in
 * tests/fuzz/feature_fuzz.c. Every corpus seed runs unmutated, then a seeded
 * xorshift mutator runs a fixed number of iterations per target. Targets
 * abort() on an invariant violation, which fails the test with the seed and
 * iteration printed for replay:
 *   MD_FUZZ_SEED=<seed> MD_FUZZ_ITERATIONS=<n> test_feature_fuzz
 *   test_feature_fuzz --write-corpus DIR   (libFuzzer seed corpus) */
#include "fuzz/feature_fuzz.h"
#include "feature_wire.h"
#include "md_test.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define make_dir(path) _mkdir(path)
#else
#include <sys/stat.h>
#define make_dir(path) mkdir(path, 0700)
#endif

#define SEED_MAX 64
#define INPUT_MAX (MD_FEATURE_PAYLOAD_MAX + 4096)

typedef struct { uint8_t *data; size_t len; } Seed;
typedef struct { Seed seeds[SEED_MAX]; size_t count; } Corpus;

static void add(Corpus *c, const void *data, size_t len) {
    MD_CHECK(c->count < SEED_MAX);
    if (c->count >= SEED_MAX) return;
    c->seeds[c->count].data = malloc(len ? len : 1);
    MD_CHECK(c->seeds[c->count].data != NULL);
    if (len) memcpy(c->seeds[c->count].data, data, len);
    c->seeds[c->count++].len = len;
}

static void add_frame(Corpus *c, MdWireFeature feature, MdFeatureKind kind, uint64_t id, uint64_t position,
                      uint32_t value, const void *body, size_t len) {
    static uint8_t out[MD_FEATURE_PAYLOAD_MAX];
    MdFeatureFrame f = {.feature = feature, .kind = kind, .operation_id = id, .position = position,
                        .value = value, .body = body, .body_len = len};
    size_t n = md_feature_encode(&f, out, sizeof(out));
    MD_CHECK(n == MD_FEATURE_HEADER_SIZE + len);
    add(c, out, n);
}

static void envelope_seeds(Corpus *c) {
    static uint8_t data[MD_FEATURE_DATA_MAX];
    uint8_t audio[MD_FEATURE_AUDIO_HEADER + MD_FEATURE_OPUS_MAX] = {0x10, 0x27, 0, 0, 0, 0, 0, 0x80};
    const char *start = "{\"op\":\"read\",\"name\":\"a.txt\"}", *state = "{\"state\":\"open\"}";
    const char *command = "{\"op\":\"resize\",\"cols\":80,\"rows\":24}";
    add_frame(c, MD_WIRE_FILES_READ, MD_FEATURE_START, 1, 0, 0, start, strlen(start));
    add_frame(c, MD_WIRE_SCREENSHOT, MD_FEATURE_STATE, 2, 0, 0, state, strlen(state));
    add_frame(c, MD_WIRE_SHELL, MD_FEATURE_COMMAND, UINT64_MAX, 0, 0, command, strlen(command));
    add_frame(c, MD_WIRE_FILES_WRITE, MD_FEATURE_DATA, 3, 65536, 0, data, 1);
    add_frame(c, MD_WIRE_FILES_READ, MD_FEATURE_DATA, 4, 0, 0, data, sizeof(data));
    add_frame(c, MD_WIRE_AUDIO_LIVE, MD_FEATURE_DATA, 5, 7, 0, audio, MD_FEATURE_AUDIO_HEADER + 1);
    add_frame(c, MD_WIRE_AUDIO_LIVE, MD_FEATURE_DATA, 5, 8, 0, audio, sizeof(audio));
    add_frame(c, MD_WIRE_AUDIO_LIVE, MD_FEATURE_CREDIT, 5, 0, MD_FEATURE_AUDIO_WINDOW, NULL, 0);
    add_frame(c, MD_WIRE_SHELL, MD_FEATURE_CREDIT, 6, UINT64_MAX - MD_FEATURE_BYTE_WINDOW,
              MD_FEATURE_BYTE_WINDOW, NULL, 0);
    add_frame(c, MD_WIRE_AUDIO_RECORD, MD_FEATURE_CANCEL, 7, 0, 0, NULL, 0);
    static const uint8_t short_header[MD_FEATURE_HEADER_SIZE - 1] = {1, 1, 1};
    add(c, short_header, sizeof(short_header));
    uint8_t bad_version[MD_FEATURE_HEADER_SIZE + 2] = {2, 1, 1, 0, 1};
    memcpy(bad_version + MD_FEATURE_HEADER_SIZE, "{}", 2);
    add(c, bad_version, sizeof(bad_version));
}

static void add_json(Corpus *c, uint8_t selector, const char *body) {
    uint8_t buf[MD_FEATURE_JSON_MAX + 2];
    size_t len = strlen(body);
    MD_CHECK(len <= MD_FEATURE_JSON_MAX);
    buf[0] = selector;
    memcpy(buf + 1, body, len);
    add(c, buf, len + 1);
}

static void json_seeds(Corpus *c) {
    /* selector: kind = s % 3 (START, STATE, COMMAND), feature = 1 + (s / 3) % 6 */
    add_json(c, 0, "{}");
    add_json(c, 15, "{\"cols\":80,\"rows\":24}");
    add_json(c, 17, "{\"op\":\"resize\",\"cols\":132,\"rows\":43}");
    add_json(c, 17, "{\"op\":\"interrupt\"}");
    add_json(c, 17, "{\"op\":\"close\"}");
    add_json(c, 11, "{\"op\":\"read\",\"offset\":0,\"length\":16384}");
    add_json(c, 9, "{\"root\":\"export\",\"path\":\"sub/caf\\u00e9 \\ud83d\\ude00.txt\"}");
    add_json(c, 4, "{\"state\":\"ready\",\"size\":1.5e3,\"neg\":-0,\"list\":[true,false,null,[{}]]}");
    add_json(c, 1, "{\"error\":\"too_large\",\"width\":-1,\"height\":1e400}");
    add_json(c, 0, "{\"a\":1,\"a\":2}");
    add_json(c, 0, "{\"a\":01}");
    add_json(c, 0, "{\"a\":\"\\u0000\"}");
    add_json(c, 0, "{\"a\":\"\\udc00\"}");
    add_json(c, 0, "{\"a\":\"\xed\xa0\x80\"}");
    add_json(c, 2, "{\"op\":\"\"}");
    add_json(c, 0, "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]");
    add_json(c, 0, "{\"a\":[1,2,3]} ");
    add_json(c, 0, "\t{\"a\":true}\r\n");
}

/* Flow script seeds; see the format in feature_fuzz.c. */
static void flow_seeds(Corpus *c) {
    static const uint8_t file_read[] = {
        0x3f, 0x3f,
        0, 3, 0, 0, 0,              /* START files-read id 1 from viewer */
        1, 0,                       /* adapter opened slot 0 */
        3, 0, 0, 0, 0,              /* viewer credits host: consumed=next, max window */
        2, 0, 1, 0, 1, 0xff, 0x3f,  /* host DATA at next, 16384 bytes */
        3, 0, 0, 0, 0,              /* credit the next window */
        2, 0, 1, 0, 1, 0xff, 0x3f,
        2, 0, 1, 1, 1, 0x00, 0x00,  /* DATA at consumed (stale offset) */
        3, 0, 0, 1, 0,              /* stale credit is ignored */
        4, 0, 0,                    /* viewer CANCEL */
        0, 3, 0, 0, 0,              /* START id 1 again: never reused */
    };
    static const uint8_t audio_live[] = {
        0x3f, 0x3f,
        0, 1, 1, 0, 0,              /* START audio-live, next fresh id */
        1, 0,
        3, 0, 0, 0, 0,              /* window of 8 packets */
        2, 0, 1, 0, 1, 0, 0,        /* packets at next */
        2, 0, 1, 3, 3, 1, 0, 0,     /* skip ahead by 3 */
        2, 0, 1, 2, 1, 0, 0,        /* at cap: refused */
        5, 0x3d,                    /* revoke audio-live locally */
        2, 0, 1, 0, 1, 0, 0,
        5, 0x3f,
        3, 0, 0, 0, 2,              /* window above the limit */
    };
    static const uint8_t shell_both[] = {
        0x20, 0x20,
        0, 5, 1, 0, 0, 1, 0,
        3, 0, 0, 0, 0, 3, 0, 1, 0, 0,  /* each side credits the other */
        2, 0, 0, 0, 1, 0x10, 0x00, 2, 0, 1, 0, 1, 0x10, 0x00,
        8, 0, 0, 0, 8, 0, 1, 0,        /* COMMAND then STATE */
        8, 0x80, 0, 0,                 /* wrong feature for the ID */
        9, 6, 4, 1, 0, 8, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 1, 0, 0,
    };
    static const uint8_t raw_and_bucket[] = {
        0, 0,
        6, 2, 0, 0xff, 0xff, 0x00,    /* byte credit */
        6, 0, 0, 0x00, 0x40,          /* byte DATA */
        6, 3, 5, 14, 8, 0, 0,         /* audio credit near UINT64_MAX */
        6, 1, 5, 13, 1, 0,
        7, 0, 0, 0, 0, 1,             /* drain the bucket */
        7, 0, 0, 0, 0, 1,
        7, 0x80, 4, 0x01, 0x00, 0x01, /* long gap refills to burst */
        7, 0x80, 14, 0, 0, 0,
    };
    add(c, file_read, sizeof(file_read));
    add(c, audio_live, sizeof(audio_live));
    add(c, shell_both, sizeof(shell_both));
    add(c, raw_and_bucket, sizeof(raw_and_bucket));
    uint8_t busy[2 + 17 * 5];
    busy[0] = busy[1] = 0x3f;
    for (unsigned i = 0; i < 17; ++i) {   /* 17 STARTs: the last one is BUSY */
        uint8_t *s = busy + 2 + i * 5;
        s[0] = 0; s[1] = (uint8_t)i; s[2] = 1; s[3] = 0; s[4] = 0;
    }
    add(c, busy, sizeof(busy));
}

static uint64_t rng;
static uint64_t next_rand(void) {
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * UINT64_C(2685821657736338717);
}

static size_t mutate(uint8_t *buf, size_t len, const Corpus *c) {
    static const uint64_t interesting[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x100, 0x3fff, 0x4000, 0x4001,
        0xffff, 0x10000, 0x10001, UINT64_MAX, UINT64_MAX - 1, UINT64_C(1) << 63, UINT32_MAX};
    unsigned rounds = 1 + (unsigned)(next_rand() % 8);
    for (unsigned r = 0; r < rounds; ++r) {
        uint64_t pick = next_rand();
        switch (pick % 9) {
        case 0: if (len) buf[next_rand() % len] ^= (uint8_t)(1u << (next_rand() % 8)); break;
        case 1: if (len) buf[next_rand() % len] = (uint8_t)interesting[next_rand() % 6]; break;
        case 2:
            if (len < INPUT_MAX) {
                size_t at = len ? next_rand() % (len + 1) : 0;
                memmove(buf + at + 1, buf + at, len - at);
                buf[at] = (uint8_t)next_rand();
                ++len;
            }
            break;
        case 3:
            if (len) {
                size_t at = next_rand() % len;
                memmove(buf + at, buf + at + 1, len - at - 1);
                --len;
            }
            break;
        case 4: if (len) len = next_rand() % len; break;
        case 5: {
            const Seed *s = &c->seeds[next_rand() % c->count];
            size_t at = len ? next_rand() % len : 0, from = s->len ? next_rand() % s->len : 0;
            size_t n = s->len - from;
            if (at + n > INPUT_MAX) n = INPUT_MAX - at;
            memcpy(buf + at, s->data + from, n);
            if (at + n > len) len = at + n;
            break;
        }
        case 6:
            if (len >= 8) {
                uint64_t v = interesting[next_rand() % (sizeof(interesting) / sizeof(*interesting))];
                size_t at = next_rand() % (len - 7);
                for (unsigned i = 0; i < 8; ++i) buf[at + i] = (uint8_t)(v >> (8 * i));
            }
            break;
        case 7:
            if (len) {
                size_t at = next_rand() % len, n = 1 + next_rand() % 64;
                if (at + n > len) n = len - at;
                if (len + n <= INPUT_MAX) {
                    memmove(buf + at + n, buf + at, len - at);
                    len += n;
                }
            }
            break;
        default: {
            size_t n = len < INPUT_MAX ? next_rand() % (INPUT_MAX - len + 1) : 0;
            if (n > 512) n = 512;
            for (size_t i = 0; i < n; ++i) buf[len + i] = (uint8_t)next_rand();
            len += n;
            break;
        }
        }
    }
    return len;
}

static unsigned long long env_u64(const char *name, unsigned long long fallback) {
    const char *v = getenv(name);
    if (!v || !*v) return fallback;
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(v, &end, 0);
    return errno || !end || *end ? fallback : parsed;
}

static void run(const char *name, int (*target)(const uint8_t *, size_t), const Corpus *c,
                unsigned long long seed, unsigned long long iterations) {
    for (size_t i = 0; i < c->count; ++i) target(c->seeds[i].data, c->seeds[i].len);
    uint8_t *buf = malloc(INPUT_MAX);
    MD_CHECK(buf != NULL);
    rng = seed ^ (uint64_t)(uintptr_t)name[0] * UINT64_C(0x9e3779b97f4a7c15);
    if (!rng) rng = 1;
    for (unsigned long long it = 0; it < iterations; ++it) {
        const Seed *s = &c->seeds[next_rand() % c->count];
        memcpy(buf, s->data, s->len);
        size_t len = mutate(buf, s->len, c);
        /* Printed before the call so an abort identifies the input. */
        if (getenv("MD_FUZZ_TRACE")) fprintf(stderr, "%s iteration %llu\n", name, it);
        target(buf, len);
    }
    free(buf);
    printf("PASS: %s fuzz: %zu seeds + %llu mutations (seed %llu)\n", name, c->count, iterations, seed);
}

static int write_corpus(const char *dir, const char *const *names, Corpus *corpora, size_t count) {
    if (make_dir(dir) && errno != EEXIST) return 1;
    for (size_t t = 0; t < count; ++t) {
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", dir, names[t]);
        if (make_dir(path) && errno != EEXIST) return 1;
        for (size_t i = 0; i < corpora[t].count; ++i) {
            snprintf(path, sizeof(path), "%s/%s/seed-%02zu", dir, names[t], i);
            FILE *f = fopen(path, "wb");
            if (!f || fwrite(corpora[t].seeds[i].data, 1, corpora[t].seeds[i].len, f) != corpora[t].seeds[i].len) {
                if (f) fclose(f);
                return 1;
            }
            fclose(f);
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    static const char *const names[] = {"envelope", "json", "flow"};
    int (*const targets[])(const uint8_t *, size_t) = {
        md_fuzz_feature_envelope, md_fuzz_feature_json, md_fuzz_feature_flow,
    };
    Corpus corpora[3] = {{0}};
    envelope_seeds(&corpora[0]);
    json_seeds(&corpora[1]);
    flow_seeds(&corpora[2]);
    int rc = 0;
    if (argc == 3 && !strcmp(argv[1], "--write-corpus")) {
        rc = write_corpus(argv[2], names, corpora, 3);
        if (rc) fprintf(stderr, "cannot write corpus under %s\n", argv[2]);
    } else {
        unsigned long long seed = env_u64("MD_FUZZ_SEED", 0x6d642d66757a7aULL);
        unsigned long long iterations = env_u64("MD_FUZZ_ITERATIONS", 50000);
        for (size_t t = 0; t < 3; ++t) run(names[t], targets[t], &corpora[t], seed, iterations);
        rc = md_test_report();
    }
    for (size_t t = 0; t < 3; ++t)
        for (size_t i = 0; i < corpora[t].count; ++i) free(corpora[t].seeds[i].data);
    return rc;
}
