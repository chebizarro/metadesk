/* libFuzzer entry point; MD_FUZZ_TARGET names one feature_fuzz.h target. */
#include "feature_fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    return MD_FUZZ_TARGET(data, size);
}
