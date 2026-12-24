// Opt-in CPU-side pipeline trace. Timestamps are monotonic nanoseconds.
#pragma once
#include <stdint.h>

uint64_t rn_profile_now(void);
uint64_t rn_profile_start(void); // zero when tracing is disabled
void rn_profile_emit(const char *stage, const char *path, uint64_t duration,
                     uint64_t bytes, int result, int64_t depth);
static inline void rn_profile_end(const char *stage, const char *path, uint64_t start,
                                  uint64_t bytes, int result) {
    if (start) rn_profile_emit(stage, path, rn_profile_now() - start, bytes, result, -1);
}
