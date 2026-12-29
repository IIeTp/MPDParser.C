#include "mpd_hls.h"
#include "../mpd-bytes.h"

enum {
    HLS_RANGE_VALID = 1,
    HLS_RANGE_EXPLICIT = 2
};

static int64_t read_general_integer(const uint8_t *begin, const uint8_t *end)
{
    int64_t value;
    return mpd_parse_decimal_integer_utf8(begin, end, &value) && value >= 0 ? value : -1;
}

static int64_t read_nonnegative_integer(const uint8_t *begin, const uint8_t *end)
{
    int64_t value;
    return mpd_read_short_decimal(begin, end, &value) ? value : read_general_integer(begin, end);
}

int32_t mpd_parse_hls_byte_range_utf8(const uint8_t *source, int32_t length, int64_t implicit_offset,
                                 mpd_hls_byte_range *output)
{
    if (source == NULL || length <= 0 || output == NULL) {
        mpd_profile_work("range.empty", 0);
        return 0;
    }

    mpd_profile_work(length <= 18 ? "range.short" : "range.long", length);
    const uint8_t *end = source + length;
    int64_t size = 0;
    int64_t offset = implicit_offset;
    int32_t status = 0;
    const uint8_t *digits_end = length <= 18 ? mpd_read_short_decimal_prefix(source, end, &size) : source;
    mpd_profile_work("range.prefix", digits_end - source);
    if (digits_end != end) {
        if (*digits_end == '@') {
            status = HLS_RANGE_EXPLICIT;
            const uint8_t *offset_start = digits_end + 1;
            mpd_profile_work("range.at", end - offset_start);
            if (size == 0 || offset_start == end) {
                mpd_profile_work("range.invalid", length);
                return status;
            }
            // Both fields fit in a span of at most 18 bytes when the prefix
            // produced a positive size. Their nonnegative sum fits in int64_t.
            if (mpd_read_short_decimal_prefix(offset_start, end, &offset) == end) {
                mpd_profile_work("range.size", digits_end - source);
                mpd_profile_work(end - offset_start >= 8 ? "range.wide" : "range.narrow", end - offset_start);
                *output = (mpd_hls_byte_range){offset, offset + size};
                return status | HLS_RANGE_VALID;
            }
            mpd_profile_work("range.retry", end - offset_start);
            offset = read_general_integer(offset_start, end);
        } else {
            mpd_profile_work("range.search", end - digits_end);
            const uint8_t *separator = mpd_find_either_byte(digits_end, end, '@', '@');
            if (separator == end) {
                mpd_profile_work("range.bare", length);
                size = read_general_integer(source, end);
            } else {
                mpd_profile_work("range.split", length);
                status = HLS_RANGE_EXPLICIT;
                size = read_nonnegative_integer(source, separator);
                if (size > 0)
                    offset = read_nonnegative_integer(separator + 1, end);
            }
        }
    } else {
        mpd_profile_work("range.whole", length);
    }

    int64_t end_offset;
    if (size <= 0 || !mpd_add_offset(offset, (uint64_t)size, &end_offset)) {
        mpd_profile_work("range.invalid", length);
        return status;
    }
    mpd_profile_work(status ? "range.explicit" : "range.implicit", length);
    output->start = offset;
    output->end = end_offset;
    return status | HLS_RANGE_VALID;
}

int32_t mpd_hls_has_map_byterange_utf8(const uint8_t *source, int32_t length)
{
    if (source == NULL || !mpd_hls_may_have_byterange(source, length))
        return 0;

    const uint8_t *end = source + length;
    const uint8_t *token = source;
    const uint8_t *equal = NULL;
    bool quoted = false;
    for (const uint8_t *read = source; ; ++read) {
        if (read == end || (*read == ',' && !quoted)) {
            const uint8_t *start = token;
            const uint8_t *name_end = equal != NULL ? equal : read;
            mpd_trim_utf8(&start, &name_end);
            if (name_end - start == 9 && mpd_match_ascii_prefix(start, 9, "byterange", 9, true))
                return 1;
            if (read == end)
                return 0;
            token = read + 1;
            equal = NULL;
        } else if (*read == '"') {
            quoted = !quoted;
        } else if (*read == '=' && equal == NULL) {
            equal = read;
        }
    }
}
