#ifndef MPD_HLS_URI_ATTRIBUTES_H
#define MPD_HLS_URI_ATTRIBUTES_H

#include "mpd_hls.h"

// Keep the last parsed value of each requested attribute. A missing span starts at -1.
static inline mpd_hls_line hls_read_uri_attributes(const uint8_t *attributes, int32_t length, mpd_hls_line *range)
{
    const uint8_t *cursor = attributes, *end = attributes + length;
    mpd_hls_line uri = {-1, 0};
    if (range)
        *range = (mpd_hls_line){-1, 0};
    mpd_hls_attribute attribute;
    while (mpd_hls_next_attribute(attributes, end, &cursor, &attribute)) {
        const uint8_t *name = attributes + attribute.key_start;
        if (attribute.key_length == 3 && mpd_match_ascii_prefix(name, 3, "URI", 3, false))
            uri = (mpd_hls_line){attribute.value_start, attribute.value_length};
        else if (range && attribute.key_length == 9 && mpd_match_ascii_prefix(name, 9, "BYTERANGE", 9, false))
            *range = (mpd_hls_line){attribute.value_start, attribute.value_length};
    }
    return uri;
}

static inline mpd_hls_line hls_uri_attribute(const uint8_t *source, int32_t start, int32_t length)
{
    mpd_hls_line uri = hls_read_uri_attributes(source + start, length, NULL);
    uri.start = uri.start < 0 ? 0 : start + uri.start;
    return uri;
}

typedef enum {
    HLS_MAP_RANGE_INVALID,
    HLS_MAP_RANGE_ABSENT,
    HLS_MAP_RANGE_PRESENT
} hls_map_range_status;

static inline hls_map_range_status hls_read_map_range(const uint8_t *attributes, int32_t length, mpd_hls_line range,
    mpd_hls_byte_range *output)
{
    enum { range_valid = 1 };
    if (range.start >= 0)
        return (mpd_parse_hls_byte_range_utf8(attributes + range.start, range.length, 0, output) & range_valid)
            ? HLS_MAP_RANGE_PRESENT : HLS_MAP_RANGE_INVALID;
    // Details such as a malformed value can keep the declaration out of the parsed spans.
    return mpd_hls_has_map_byterange_utf8(attributes, length) ? HLS_MAP_RANGE_INVALID : HLS_MAP_RANGE_ABSENT;
}

#endif
