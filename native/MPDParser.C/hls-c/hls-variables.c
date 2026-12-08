#include "mpd_hls.h"

bool mpd_hls_next_variable_line_utf8(const uint8_t *source, const uint8_t *end,
    const uint8_t **cursor, mpd_hls_line *line, int32_t *first_reference)
{
    while (*cursor < end) {
        const uint8_t *marker = mpd_find_either_byte(*cursor, end, '{', 'D');
        if (marker == end)
            break;

        const bool reference = *marker == '{' && end - marker >= 2 && marker[1] == '$';
        const bool definition = *marker == 'D' && marker - source >= 7 &&
            mpd_match_ascii_prefix(marker - 7, (size_t)(end - marker + 7), "#EXT-X-DEFINE", 13, false);
        if (!reference && !definition) {
            *cursor = marker + 1;
            continue;
        }

        // A single record per line covers all its markers. Either CR or LF ends it.
        const uint8_t *begin = marker;
        while (begin > source && begin[-1] != '\r' && begin[-1] != '\n')
            --begin;
        const uint8_t *line_end = mpd_find_either_byte(marker, end, '\r', '\n');
        *line = (mpd_hls_line){(int32_t)(begin - source), (int32_t)(line_end - begin)};
        if (first_reference)
            *first_reference = reference ? (int32_t)(marker - source) : -1;
        *cursor = line_end < end ? line_end + 1 : end;
        return true;
    }
    *cursor = end;
    return false;
}

int32_t mpd_scan_hls_variable_lines_utf8(const uint8_t *source, int32_t length, mpd_hls_line *output,
                                    int32_t capacity)
{
    if (length < 0 || capacity < 0 || (capacity != 0 && output == NULL))
        return MPD_HLS_INVALID;
    if (length == 0)
        return 0;
    if (source == NULL)
        return MPD_HLS_INVALID;

    const uint8_t *end = source + length;
    const uint8_t *cursor = source;
    int32_t count = 0;
    mpd_hls_line line;
    while (mpd_hls_next_variable_line_utf8(source, end, &cursor, &line, NULL)) {
        if (count == capacity)
            return MPD_HLS_CAPACITY;
        output[count++] = line;
    }
    return count;
}


static int define_slot(const uint8_t *key, size_t length)
{
    switch (length) {
    case 4:
        return mpd_match_ascii_prefix(key, length, "NAME", 4, false) ? 0 : -1;
    case 5:
        return mpd_match_ascii_prefix(key, length, "VALUE", 5, false) ? 1 : -1;
    case 6:
        return mpd_match_ascii_prefix(key, length, "IMPORT", 6, false) ? 2 : -1;
    case 10:
        return mpd_match_ascii_prefix(key, length, "QUERYPARAM", 10, false) ? 3 : -1;
    default:
        return -1;
    }
}

int32_t mpd_parse_hls_define_utf8(const uint8_t *source, int32_t length, mpd_hls_line *fields)
{
    if (source == NULL || length <= 0 || fields == NULL)
        return 0;

    for (int i = 0; i < 4; ++i) {
        fields[i].start = -1;
        fields[i].length = -1;
    }

    const uint8_t *end = source + length;
    const uint8_t *key = source;
    bool known_invalid = false;
    while (key < end) {
        const uint8_t *equal = mpd_find_either_byte(key, end, '=', ',');
        if (equal == key || end - equal <= 1 || *equal != '=')
            return 0;

        const size_t key_length = (size_t)(equal - key);
        const int slot = define_slot(key, key_length);
        if (slot < 0 && mpd_match_ascii_prefix(key, key_length, "REQ-", 4, false))
            return 2;

        const uint8_t *value = equal + 1;
        const bool quoted = *value == '"';
        const uint8_t *value_end;
        const uint8_t *delimiter;
        if (quoted) {
            ++value;
            value_end = mpd_find_either_byte(value, end, '"', '"');
            if (value_end == end)
                return 0;
            delimiter = value_end + 1;
        } else {
            value_end = mpd_find_either_byte(value, end, ',', ',');
            if (value_end == value)
                return 0;
            delimiter = value_end;
        }

        if (slot >= 0) {
            if (!quoted || fields[slot].start != -1) {
                // A later required extension may make this whole definition irrelevant.
                known_invalid = true;
            } else {
                fields[slot].start = (int32_t)(value - source);
                fields[slot].length = (int32_t)(value_end - value);
            }
        }

        if (delimiter == end)
            return !known_invalid;
        if (*delimiter != ',' || delimiter + 1 == end)
            return 0;
        key = delimiter + 1;
    }
    return 0;
}
