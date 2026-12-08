#include "../mpd-dash-utf8.h"
#include "../mpd-decimal-integer.h"

static int read_offset(const uint8_t **cursor, const uint8_t *end, int64_t *value)
{
    const uint8_t *p = *cursor;
    while (p < end && mpd_ascii_space(*p))
        ++p;
    if (p < end && *p == '+')
        ++p;
    uint64_t number;
    if (!mpd_read_decimal_prefix(&p, end, INT64_MAX, &number))
        return 0;

    while (p < end && mpd_ascii_space(*p))
        ++p;
    *cursor = p;
    *value = (int64_t)number;
    return 1;
}

[[clang::always_inline]] static inline bool read_short_range(const uint8_t *input, int32_t length,
    int64_t *first, int64_t *last)
{
    enum { max_short_digits = 18 };
    if (length > 2 * max_short_digits + 1)
        return false;
    const uint8_t *end = input + length;
    // Both unchecked decimal scans consume at most 18 digits.
    const uint8_t *first_end = length <= max_short_digits + 2 ? end - 2 : input + max_short_digits;
    int64_t start_value, end_value;
    const uint8_t *separator = mpd_read_short_decimal_prefix(input, first_end, &start_value);
    if (separator == input || *separator != '-' || end - separator - 1 > max_short_digits ||
        mpd_read_short_decimal_prefix(separator + 1, end, &end_value) != end)
        return false;
    *first = start_value;
    *last = end_value;
    return true;
}

bool dash_read_short_range_utf8(const uint8_t *input, int32_t length, int64_t *first, int64_t *last)
{
    return length >= 3 && input && read_short_range(input, length, first, last);
}

int32_t mpd_parse_dash_range_utf8(const uint8_t *input, int32_t length, int64_t *first, int64_t *last)
{
    if (length < 3 || input == NULL || first == NULL || last == NULL)
        return 0;

    if (read_short_range(input, length, first, last))
        return 1;

    const uint8_t *end = input + length;
    int64_t start_value, end_value;
    if (!read_offset(&input, end, &start_value) || input == end || *input++ != '-' ||
        !read_offset(&input, end, &end_value) || input != end)
        return 0;

    *first = start_value;
    *last = end_value;
    return 1;
}
