/* Reusable MD_PKT_FEATURE fuzz targets. Each takes arbitrary bytes, never
 * reads past them, and abort()s on an invariant violation, so the same code
 * runs under libFuzzer (-Dfuzz=true) and the seeded meson test. */
#ifndef MD_FEATURE_FUZZ_H
#define MD_FEATURE_FUZZ_H

#include <stddef.h>
#include <stdint.h>

/* Envelope decode/encode: bounds, canonical re-encoding, direction table. */
int md_fuzz_feature_envelope(const uint8_t *data, size_t size);
/* START/STATE/COMMAND JSON: strict parse, unique keys, exact-key schemas,
 * canonical round trip and the decode→JSON→admit receive pipeline.
 * data[0] selects kind and feature; the rest is the JSON body. */
int md_fuzz_feature_json(const uint8_t *data, size_t size);
/* Stateful admission script: START/open/DATA/CREDIT/CANCEL/revoke steps plus
 * raw flow and file-bucket transitions. Credit and offsets are monotonic and
 * bounded; rejected input changes no state; operation IDs are never reused. */
int md_fuzz_feature_flow(const uint8_t *data, size_t size);

#endif
