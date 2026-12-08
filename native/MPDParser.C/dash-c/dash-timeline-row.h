#ifndef MPD_DASH_TIMELINE_ROW_H
#define MPD_DASH_TIMELINE_ROW_H

#include "../mpd-dash-utf8.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-bytes.h"

static inline const uint8_t *dash_timeline_space(const uint8_t *cursor, const uint8_t *end)
{
    while (cursor != end && mpd_xml_space(*cursor))
        ++cursor;
    return cursor;
}

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline int32_t dash_decode_four_timeline_digits(uint32_t lanes)
{
    lanes ^= UINT32_C(0x30303030);
    if ((lanes & UINT32_C(0xf0f0f0f0)) ||
        ((lanes + UINT32_C(0x06060606)) & UINT32_C(0x10101010)))
        return -1;
    // The lanes are 0–9, so forming two decimal pairs cannot carry between bytes.
    const uint32_t pairs = (lanes * 10 + (lanes >> 8)) & UINT32_C(0x00ff00ff);
    return (int32_t)((pairs & 255) * 100 + (pairs >> 16));
}

static inline int32_t dash_read_four_timeline_digits(const uint8_t *digits)
{
    uint32_t lanes;
    __builtin_memcpy(&lanes, digits, sizeof lanes);
    return dash_decode_four_timeline_digits(lanes);
}
#endif

// Fold only complete self-closing S rows with unique unqualified numeric
// attributes. The normal lexer keeps all XML and namespace errors elsewhere.
[[gnu::noinline]] static const uint8_t *dash_read_timeline_row_attributes_general(const uint8_t *cursor, const uint8_t *end,
    mpd_dash_timeline_run *row)
{
    unsigned seen = 0;
    *row = (mpd_dash_timeline_run){0};
    // Implicit rows commonly start with a positive duration and no padding
    // around '='. Resume at the next attribute if there is another one.
    if (end - cursor >= 7 && cursor[0] == ' ' && cursor[1] == 'd' && cursor[2] == '=' &&
        (cursor[3] == '"' || cursor[3] == '\'')) {
        const uint8_t *digits = cursor + 4;
        const uint8_t *limit = end - digits > 18 ? digits + 18 : end;
        int64_t duration;
        const uint8_t *after = mpd_read_short_decimal_prefix(digits, limit, &duration);
        if (after != digits && after != end && *after == cursor[3]) {
            row->duration = duration;
            if (end - after >= 3 && after[1] == '/' && after[2] == '>')
                return after + 3;
            cursor = after + 1;
            seen = 2;
        }
    }
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (seen == 0 && end - cursor >= 17 && cursor[0] == ' ' && cursor[1] == 't' && cursor[2] == '=' &&
        (cursor[3] == '"' || cursor[3] == '\'')) {
        const uint8_t *digits = cursor + 4;
        const uint8_t *limit = end - digits > 18 ? digits + 18 : end;
        int64_t time;
        const uint8_t *after = mpd_read_short_decimal_prefix(digits, limit, &time);
        if (after != digits && end - after >= 12 && *after == cursor[3] &&
            after[1] == ' ' && after[2] == 'd' && after[3] == '=' &&
            (after[4] == '"' || after[4] == '\'') &&
            after[9] == after[4] && after[10] == '/' && after[11] == '>') {
            const int32_t duration = dash_read_four_timeline_digits(after + 5);
            if (duration >= 0) {
                row->time = time;
                row->duration = duration;
                return after + 12;
            }
        }
    }
#endif
    for (;;) {
        const uint8_t *name = dash_timeline_space(cursor, end);
        if (end - name >= 2 && name[0] == '/' && name[1] == '>')
            return name + 2;
        if (name == cursor || name == end)
            return NULL;

        const uint8_t attribute = *name++;
        unsigned bit;
        int64_t *value;
        switch (attribute) {
        case 't': bit = 1; value = &row->time; break;
        case 'd': bit = 2; value = &row->duration; break;
        case 'r': bit = 4; value = &row->count; break;
        default: return NULL;
        }
        if (seen & bit)
            return NULL;
        seen |= bit;

        cursor = dash_timeline_space(name, end);
        if (cursor == end || *cursor++ != '=')
            return NULL;
        cursor = dash_timeline_space(cursor, end);
        if (cursor == end || (*cursor != '\'' && *cursor != '"'))
            return NULL;

        const uint8_t quote = *cursor++;
        const uint8_t *digits = cursor;
        const bool negative = digits != end && *digits == '-';
        digits += negative;
        const uint8_t *short_end = end - digits > 18 ? digits + 18 : end;
        int64_t small;
        const uint8_t *after = mpd_read_short_decimal_prefix(digits, short_end, &small);
        if (after == digits || after == end)
            return NULL;
        int64_t number;
        if (*after == quote) {
            number = negative ? -small : small;
            digits = after;
        } else {
            uint64_t magnitude;
            if ((unsigned)(*after - '0') > 9 ||
                !mpd_read_decimal_prefix(&digits, end, (uint64_t)INT64_MAX + (unsigned)negative, &magnitude) ||
                digits == end || *digits != quote)
                return NULL;
            number = !negative ? (int64_t)magnitude :
                magnitude == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)magnitude;
        }
        if (attribute == 'r' && number > INT32_MAX)
            return NULL;
        *value = attribute == 'd' && number < 0 ? 0 : number;
        cursor = digits + 1;
    }
}

[[clang::always_inline]] static inline const uint8_t *dash_read_timeline_row_attributes(const uint8_t *cursor,
    const uint8_t *end, mpd_dash_timeline_run *row)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (end - cursor >= 11) {
        uint32_t head;
        __builtin_memcpy(&head, cursor, sizeof head);
        if ((head & UINT32_C(0x00ffffff)) == UINT32_C(0x003d6420)) {
            uint64_t value;
            __builtin_memcpy(&value, cursor + 3, sizeof value);
            const uint64_t delimiters = value & UINT64_C(0xffffff00000000ff);
            // Both quotes and the terminator are present in the same word as the digits.
            if (delimiters == UINT64_C(0x3e2f220000000022) || delimiters == UINT64_C(0x3e2f270000000027)) {
                const int32_t duration = dash_decode_four_timeline_digits((uint32_t)(value >> 8));
                if (duration >= 0) {
                    *row = (mpd_dash_timeline_run){.duration = duration};
                    return cursor + 11;
                }
            }
        }
    }
#endif
    return dash_read_timeline_row_attributes_general(cursor, end, row);
}

static inline const uint8_t *dash_read_plain_timeline_row(const uint8_t *cursor, const uint8_t *end,
    mpd_dash_timeline_run *row)
{
    if (end - cursor < 4 || cursor[0] != '<' || cursor[1] != 'S')
        return NULL;
    return dash_read_timeline_row_attributes(cursor + 2, end, row);
}

static inline const uint8_t *dash_read_prefixed_timeline_row(const uint8_t *cursor, const uint8_t *end,
    const uint8_t *prefix, int32_t prefix_bytes, mpd_dash_timeline_run *row)
{
    if (end - cursor < 4 || prefix_bytes > end - cursor - 4 || cursor[0] != '<' ||
        cursor[prefix_bytes + 1] != 'S' ||
        mpd_matching_prefix(cursor + 1, prefix, (size_t)prefix_bytes) != (size_t)prefix_bytes)
        return NULL;
    return dash_read_timeline_row_attributes(cursor + prefix_bytes + 2, end, row);
}

#endif
