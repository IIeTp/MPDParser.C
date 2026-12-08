#ifndef MPD_URL_H
#define MPD_URL_H

#include <stdint.h>

enum {
    MPD_URL_HLS = 0,
    MPD_URL_DASH = 1,
    MPD_URL_INVALID = -1,
    MPD_URL_CAPACITY = -2
};

// Resolves an in-memory UTF-8 reference. A null output with zero capacity measures
// the result. The return value counts bytes without a terminating NUL. The input
// spans and output must not overlap. On failure the output remains untouched.
int32_t mpd_resolve_url_utf8(const uint8_t *base, int32_t base_length,
                             const uint8_t *reference, int32_t reference_length,
                             int32_t mode, uint8_t *output, int32_t capacity);

#endif
