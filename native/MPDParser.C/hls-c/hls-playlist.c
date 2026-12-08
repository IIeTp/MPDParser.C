#include "mpd_hls.h"

int32_t mpd_classify_hls_playlist_utf8(const uint8_t *source, int32_t length, int32_t flags)
{
    if (source == NULL || length <= 0)
        return 0;

    const uint8_t *end = source + length;
    int32_t result = 0;
    if ((flags & 1) != 0) {
        const uint8_t *header = mpd_skip_utf8_space(mpd_skip_utf8_bom(source, length), end);
        if (mpd_match_ascii_prefix(header, (size_t)(end - header), "#extm3u", 7, true))
            result = 1;
    }
    if ((flags & 2) == 0 || length < 8)
        return result;

    return result | (mpd_hls_playlist_markers(source, length) & MPD_HLS_CLASSIFY_MASTER);
}

int32_t mpd_hls_playlist_markers(const uint8_t *source, int32_t length)
{
    if (length < 8)
        return 0;
    const uint8_t *end = source + length;
    int32_t result = 0;
    // Playlist mode accepts embedded markers. TARGETDURATION overrides master markers.
    const uint8_t *last = end - 7;
    const uint8_t *match = mpd_find_either_byte(source, last, '#', '#');
    while (match < last) {
        if (mpd_match_ascii_prefix(match, (size_t)(end - match), "#ext-x-", 7, true)) {
            const uint8_t *suffix = match + 7;
            size_t remaining = (size_t)(end - suffix);
            if (mpd_match_ascii_prefix(suffix, remaining, "targetduration", 14, true))
                return HLS_PLAYLIST_HAS_TARGET;
            if ((result & 2) == 0 &&
                (mpd_match_ascii_prefix(suffix, remaining, "stream-inf", 10, true) ||
                 mpd_match_ascii_prefix(suffix, remaining, "i-frame-stream-inf", 18, true) ||
                 mpd_match_ascii_prefix(suffix, remaining, "media:", 6, true)))
                result |= 2;
        }
        match = mpd_find_either_byte(match + 1, last, '#', '#');
    }
    return result;
}

int32_t mpd_scan_hls_lines_from_utf8(const uint8_t *source, int32_t length, mpd_hls_line *output,
                               int32_t capacity, int32_t start)
{
    if (length < 0 || capacity < 0 || (uint32_t)start > (uint32_t)length ||
        (capacity != 0 && output == NULL))
        return MPD_HLS_INVALID;
    if (length == 0)
        return 0;
    if (source == NULL)
        return MPD_HLS_INVALID;

    const uint8_t *cursor = source + start;
    const uint8_t *end = source + length;
    if (start == 0)
        cursor = mpd_skip_utf8_bom(source, length);
    if (!mpd_utf8_is_valid(cursor, end))
        return MPD_HLS_INVALID;
    int32_t count = 0;
    mpd_hls_line line;
    while (mpd_hls_next_line_utf8(source, end, &cursor, &line)) {
        if (count == capacity)
            return MPD_HLS_CAPACITY;
        output[count].start = line.start;
        output[count].length = line.length;
        ++count;
    }
    return count;
}
