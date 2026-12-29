#ifndef MPD_HLS_H
#define MPD_HLS_H

#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <stddef.h>
#include <stdint.h>

#include "mpd_hls_utf8.h"

static_assert(sizeof(mpd_hls_line) == 8, "HLS line ABI");
static_assert(sizeof(mpd_hls_event) == 20, "HLS event ABI");
static_assert(sizeof(mpd_hls_attribute) == 16, "HLS attribute ABI");
static_assert(sizeof(mpd_hls_byte_range) == 16, "HLS range ABI");

#include "../mpd-utf8.h"
#include "../mpd-decimal-integer.h"

// source through end was validated once. Both cursor and pending URI state
// continue across batches until the last complete line has been emitted.
enum { HLS_PLAYLIST_HAS_TARGET = 4 };
int32_t mpd_hls_playlist_markers(const uint8_t *source, int32_t length);

// Known events keep their value span. Other tags keep the full trimmed line.
typedef struct {
    int32_t kind, start, length;
} hls_media_event;

int32_t mpd_hls_read_media_event_batch(const uint8_t *source, const uint8_t *end,
    const uint8_t **cursor, bool *pending_uri, hls_media_event *events, int32_t capacity);
bool mpd_hls_read_media_event_line(const uint8_t *source, const uint8_t *end,
    bool *pending_uri, hls_media_event *event);

int32_t mpd_hls_read_master_event_batch(const uint8_t *source, const uint8_t *end,
    const uint8_t **cursor, mpd_hls_event *events, int32_t capacity);
bool mpd_hls_read_master_track_tag_at(const uint8_t *source, const uint8_t *end, const uint8_t *start,
    mpd_hls_event *event);
int32_t hls_scan_key_fields(const uint8_t *source, int32_t length, mpd_hls_line *fields, int32_t capacity);

enum {
    VARIABLE_DEFINITION = 1,
    VARIABLE_REFERENCE = 2,
    VARIABLE_INVALID_DECLARATION = 3,
    VARIABLE_UNTERMINATED_REFERENCE = 4
};
typedef int32_t (*mpd_hls_variable_token_sink)(void *state, variable_token token);

bool mpd_hls_next_variable_line_utf8(const uint8_t *source, const uint8_t *end,
    const uint8_t **cursor, mpd_hls_line *line, int32_t *first_reference);
int32_t mpd_hls_visit_variable_line_utf8(const uint8_t *source, mpd_hls_line line,
    int32_t first_reference, mpd_hls_variable_token_sink sink, void *state);
int32_t mpd_hls_measure_query_variable_value_utf8(const uint8_t *input, int32_t length);

static inline bool mpd_hls_read_sequence_utf8(const uint8_t *value, const uint8_t *end,
                                         int64_t maximum, int64_t *result)
{
    mpd_trim_utf8(&value, &end);
    uint64_t sequence;
    if (!mpd_read_decimal_prefix(&value, end, (uint64_t)maximum, &sequence) || value != end)
        return false;
    *result = (int64_t)sequence;
    return true;
}

typedef struct { uint64_t significand, scale; } hls_decimal;

int32_t hls_read_snapshot_with_decimal(const uint8_t *line, int32_t length, bool parse_skip,
    hls_snapshot_tag *output, hls_decimal *decimal);

static_assert(sizeof(double) == sizeof(uint64_t), "HLS duration storage stores exact double bits");

static inline uint64_t hls_duration_bits(double duration)
{
    uint64_t bits;
    __builtin_memcpy(&bits, &duration, sizeof bits);
    return bits;
}

static inline bool hls_read_decimal_digit(uint8_t value, double *result, hls_decimal *decimal)
{
    const unsigned digit = (unsigned)(value - '0');
    if (digit > 9)
        return false;
    *result = digit;
    if (decimal)
        *decimal = (hls_decimal){digit, 1};
    return true;
}

static inline bool hls_read_short_fraction(const uint8_t *value, const uint8_t *end, double *result,
    hls_decimal *decimal)
{
    const ptrdiff_t length = end - value;
    if (length < 3 || length > 9 || value[1] != '.')
        return false;
    const unsigned whole = (unsigned)(value[0] - '0');
    int64_t fraction;
    if (whole > 9 || !mpd_read_short_decimal(value + 2, end, &fraction))
        return false;
    static const uint32_t scales[] = {10, 100, 1000, 10000, 100000, 1000000, 10000000};
    const uint32_t scale = scales[length - 3];
    const uint32_t significand = whole * scale + (uint32_t)fraction;
    if (decimal)
        *decimal = (hls_decimal){significand, scale};
    *result = (double)significand / (double)scale;
    return true;
}

static inline bool hls_read_decimal_fields_short_fraction(const uint8_t *value, const uint8_t *end, double *result,
    hls_decimal *decimal, bool short_fraction)
{
    const ptrdiff_t length = end - value;
    if (length == 1)
        return hls_read_decimal_digit(*value, result, decimal);
    if (short_fraction && hls_read_short_fraction(value, end, result, decimal))
        return true;
    // Both operands are exact binary64 integers for at most 15 decimal digits.
    // A single division therefore rounds the decimal directly to binary64.
    if (length > 16)
        return false;
    uint64_t significand = 0;
    uint64_t scale = 1;
    bool has_digit = false;
    bool point = false;
    for (; value < end; ++value) {
        const unsigned digit = (unsigned)(*value - '0');
        if (digit <= 9) {
            has_digit = true;
            significand = significand * 10 + digit;
            if (point)
                scale *= 10;
        } else if (*value == '.' && !point) {
            point = true;
        } else {
            return false;
        }
    }
    if (!has_digit || (length == 16 && !point))
        return false;

    *result = (double)significand / (double)scale;
    if (decimal)
        *decimal = (hls_decimal){significand, scale};
    return true;
}

static inline bool hls_read_decimal_fields(const uint8_t *value, const uint8_t *end, double *result,
    hls_decimal *decimal)
{
    return hls_read_decimal_fields_short_fraction(value, end, result, decimal, decimal != NULL);
}

static inline bool mpd_hls_read_plain_decimal_utf8(const uint8_t *value, const uint8_t *end, double *result)
{
    return hls_read_decimal_fields(value, end, result, NULL);
}

static inline bool mpd_hls_trim_line_utf8(const uint8_t *source, const uint8_t *start,
                                        const uint8_t *end, mpd_hls_line *line)
{
    mpd_profile_work("line.input", end - start);
    if (start == end) {
        mpd_profile_work("line.empty", 0);
        return false;
    }
#if defined(MPD_CORPUS_WORK)
    const uint8_t *original_end = end;
#endif
    // Undo CRLF framing before checking whether the value needs trimming.
    if (end[-1] == '\r' && end - start > 1) {
        --end;
        mpd_profile_work("line.cr", 1);
    }
    if ((int8_t)*start <= ' ' || (int8_t)end[-1] <= ' ') {
#if defined(MPD_CORPUS_WORK)
        const uint8_t *begin = start, *limit = end;
        mpd_profile_work("line.trim", end - start);
#endif
        mpd_trim_utf8(&start, &end);
        if (start == end) {
            mpd_profile_work("line.blank", limit - begin);
            return false;
        }
        mpd_profile_work("line.left", start - begin);
        mpd_profile_work("line.right", limit - end);
    } else {
        mpd_profile_work(end == original_end ? "line.plain" : "line.stripped", end - start);
    }
    mpd_profile_work("line.kept", end - start);
    *line = (mpd_hls_line){(int32_t)(start - source), (int32_t)(end - start)};
    return true;
}

static inline bool mpd_hls_next_line_utf8(const uint8_t *source, const uint8_t *end,
                                     const uint8_t **cursor, mpd_hls_line *line)
{
    while (*cursor < end) {
        const uint8_t *start = *cursor;
        const uint8_t *raw_end = mpd_find_either_byte(start, end, '\n', '\n');
        *cursor = raw_end < end ? raw_end + 1 : end;
        if (mpd_hls_trim_line_utf8(source, start, raw_end, line))
            return true;
    }
    return false;
}

static inline bool mpd_hls_may_have_byterange(const uint8_t *value, int32_t length)
{
    // Include matches inside malformed pairs where the attribute lexer can resume.
    if (length < 9)
        return false;
    const uint8_t *const end = value + length;
    const uint8_t *const last = end - 8;
    for (const uint8_t *read = mpd_find_either_byte(value, last, 'B', 'b'); read != last;
         read = mpd_find_either_byte(read + 1, last, 'B', 'b')) {
        if (mpd_match_ascii_prefix(read, (size_t)(end - read), "byterange", 9, true))
            return true;
    }
    return false;
}

static inline bool mpd_hls_attribute_key(uint8_t c)
{
    if (__builtin_expect((unsigned)(c - 'A') <= 'Z' - 'A', true))
        return true;
    return (unsigned)(c - '0') <= 9 || c == '-';
}

[[clang::always_inline]] static inline bool mpd_hls_next_attribute_with_key(const uint8_t *source,
    const uint8_t *end, const uint8_t **cursor, mpd_hls_attribute *attribute, const uint8_t **key_pointer)
{
    const uint8_t *read = *cursor;
    mpd_profile_work("lexer.input", end - read);
    while (read < end) {
        const uint8_t *key = read;
        while (read < end && mpd_hls_attribute_key(*read))
            ++read;
        if (read == end)
            break;
        if (read == key) {
            ++read;
            continue;
        }
        if (*read != '=')
            continue;

        const uint8_t *value = read + 1;
        if (value == end)
            break;

        // Leave the cursor at the equals sign on failure, so an attribute
        // inside a rejected value is still a candidate.
        const uint8_t *value_end;
        const uint8_t *delimiter;
        if (*value == '"') {
            ++value;
            value_end = mpd_find_either_byte(value, end, '"', '"');
            if (value_end == end)
                continue;
            delimiter = value_end + 1;
        } else {
            value_end = mpd_find_either_byte(value, end, ',', '"');
            delimiter = value_end;
        }

        if (value == value_end || (delimiter != end && *delimiter != ','))
            continue;

        *attribute = (mpd_hls_attribute){
            (int32_t)(key - source), (int32_t)(read - key),
            (int32_t)(value - source), (int32_t)(value_end - value)
        };
        if (key_pointer)
            *key_pointer = key;
        mpd_profile_work("lexer.accepted", (delimiter == end ? end : delimiter + 1) - *cursor);
        mpd_profile_work("lexer.name", read - key);
        mpd_profile_work("lexer.value", value_end - value);
        *cursor = delimiter == end ? end : delimiter + 1;
        mpd_profile_work("lexer.rest", end - *cursor);
        return true;
    }
    mpd_profile_work(*cursor == end ? "lexer.empty" : "lexer.miss", end - *cursor);
    *cursor = end;
    return false;
}

static inline bool mpd_hls_next_attribute(const uint8_t *source, const uint8_t *end,
    const uint8_t **cursor, mpd_hls_attribute *attribute)
{
    return mpd_hls_next_attribute_with_key(source, end, cursor, attribute, NULL);
}

#endif
