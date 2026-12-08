#include "mpd_hls.h"

int32_t mpd_parse_hls_attributes_utf8(const uint8_t *source, int32_t length,
                                      mpd_hls_attribute *output, int32_t capacity)
{
    if (length < 0 || capacity < 0 || (capacity != 0 && output == NULL))
        return MPD_HLS_INVALID;
    if (length == 0)
        return 0;
    if (source == NULL)
        return MPD_HLS_INVALID;

    const uint8_t *cursor = source;
    const uint8_t *end = source + length;
    int32_t count = 0;
    mpd_hls_attribute attribute;
    while (mpd_hls_next_attribute(source, end, &cursor, &attribute)) {
        if (count == capacity)
            return MPD_HLS_CAPACITY;
        output[count++] = attribute;
    }
    return count;
}
