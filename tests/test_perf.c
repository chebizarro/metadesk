#include "perf.h"

int main(void) {
    if (md_perf_bucket(0) || md_perf_bucket_max(0)) return 1;
    for (uint64_t n = 1; n < 65536; n++) {
        unsigned b = md_perf_bucket(n);
        uint64_t upper = md_perf_bucket_max(b);
        if (upper < n || upper - n > n / 8 || md_perf_bucket(upper) != b ||
            md_perf_bucket(upper + 1) <= b) return 1;
    }
    return md_perf_bucket_max(md_perf_bucket(UINT64_MAX)) != UINT64_MAX;
}
