#ifndef MPD_DECIMAL_INTEGER_H
#define MPD_DECIMAL_INTEGER_H

#include <stddef.h>

#include "mpd-utf8.h"

static inline bool mpd_read_decimal_prefix(const uint8_t **cursor, const uint8_t *end,
    uint64_t maximum, uint64_t *result)
{
    const uint8_t *read = *cursor;
    if (read == end || (unsigned)(*read - '0') > 9)
        return false;

    const uint64_t quotient = maximum / 10;
    const unsigned remainder = (unsigned)(maximum % 10);
    uint64_t value = 0;
    do {
        const unsigned digit = (unsigned)(*read - '0');
        if (value > quotient || (value == quotient && digit > remainder))
            return false;
        value = value * 10 + digit;
        ++read;
    } while (read < end && (unsigned)(*read - '0') <= 9);

    *cursor = read;
    *result = value;
    return true;
}

// The span has at most 18 bytes, so each accumulated prefix fits in int64_t.
static inline const uint8_t *mpd_read_short_decimal_prefix(const uint8_t *begin, const uint8_t *end, int64_t *result)
{
    int64_t value = 0;
    for (; begin < end; ++begin) {
        const unsigned digit = (unsigned)(*begin - '0');
        if (digit > 9)
            break;
        value = value * 10 + digit;
    }
    *result = value;
    return begin;
}

static inline bool mpd_read_short_decimal(const uint8_t *begin, const uint8_t *end, int64_t *result)
{
    int64_t value;
    if (begin == end || end - begin > 18 || mpd_read_short_decimal_prefix(begin, end, &value) != end)
        return false;
    *result = value;
    return true;
}

static inline bool mpd_read_decimal_i64(const uint8_t *begin, const uint8_t *end, bool allow_plus, int64_t *result)
{
    if (begin == end)
        return false;
    const bool negative = *begin == '-';
    if (negative || (allow_plus && *begin == '+'))
        ++begin;
    if (end - begin <= 18) {
        int64_t value;
        if (!mpd_read_short_decimal(begin, end, &value))
            return false;
        *result = negative ? -value : value;
        return true;
    }
    uint64_t magnitude;
    if (!mpd_read_decimal_prefix(&begin, end, (uint64_t)INT64_MAX + (unsigned)negative, &magnitude) || begin != end)
        return false;
    *result = !negative ? (int64_t)magnitude :
        magnitude == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)magnitude;
    return true;
}

#define MPD_DIGIT_PAIRS(tens) \
    tens, '0', tens, '1', tens, '2', tens, '3', tens, '4', \
    tens, '5', tens, '6', tens, '7', tens, '8', tens, '9'

static const uint8_t mpd_decimal_pairs[] = {
    MPD_DIGIT_PAIRS('0'), MPD_DIGIT_PAIRS('1'), MPD_DIGIT_PAIRS('2'), MPD_DIGIT_PAIRS('3'), MPD_DIGIT_PAIRS('4'),
    MPD_DIGIT_PAIRS('5'), MPD_DIGIT_PAIRS('6'), MPD_DIGIT_PAIRS('7'), MPD_DIGIT_PAIRS('8'), MPD_DIGIT_PAIRS('9')
};

#undef MPD_DIGIT_PAIRS

static inline uint8_t *mpd_write_u64_decimal(uint8_t *end, uint64_t magnitude)
{
    while (magnitude > UINT32_MAX) {
        uint64_t quotient = magnitude / 10;
        *--end = (uint8_t)('0' + (magnitude - quotient * 10));
        magnitude = quotient;
    }

    uint32_t remaining = (uint32_t)magnitude;
    while (remaining >= 100) {
        uint32_t quotient = remaining / 100;
        uint32_t offset = (remaining - quotient * 100) * 2;
        end -= 2;
        end[0] = mpd_decimal_pairs[offset];
        end[1] = mpd_decimal_pairs[offset + 1];
        remaining = quotient;
    }

    if (remaining < 10) {
        *--end = (uint8_t)('0' + remaining);
    } else {
        end -= 2;
        end[0] = mpd_decimal_pairs[remaining * 2];
        end[1] = mpd_decimal_pairs[remaining * 2 + 1];
    }
    return end;
}

static inline unsigned mpd_integer_highest_bit(uint64_t value)
{
    return 63u - (unsigned)__builtin_clzll(value);
}

// Parse a plain integer exactly and otherwise cast the rounded
// binary64 value to an integer. Compare exact decimal digits with the binary
// rounding midpoint so neither libc nor a double-rounding approximation is needed.
static inline uint64_t mpd_integer_round_binary64(uint64_t integer, const uint8_t *fraction,
                                                const uint8_t *mantissa_end, const uint8_t *last_nonzero)
{
    if (integer >= (UINT64_C(1) << 52)) {
        const unsigned spacing = mpd_integer_highest_bit(integer) - 52;
        if (spacing != 0) {
            const uint64_t ulp = UINT64_C(1) << spacing;
            const uint64_t mask = ulp - 1;
            const uint64_t low_bits = integer & mask;
            const uint64_t midpoint = ulp >> 1;
            if (low_bits > midpoint || (low_bits == midpoint &&
                    (last_nonzero >= fraction || (integer & ulp) != 0)))
                integer += ulp;
            return integer & ~mask;
        }

        if (fraction < mantissa_end && *fraction == '.')
            ++fraction;
        if (fraction < mantissa_end &&
            (*fraction > '5' || (*fraction == '5' && (last_nonzero > fraction || (integer & 1) != 0))))
            ++integer;
        return integer;
    }

    if (last_nonzero < fraction)
        return integer;

    // Below 2^52 the truncated result is either the floor or floor+1.
    // Use the spacing immediately below floor+1, including at a binade edge.
    const uint64_t next = integer + 1;
    int exponent = (int)mpd_integer_highest_bit(next);
    if ((next & (next - 1)) == 0)
        --exponent;
    const unsigned shift = (unsigned)(53 - exponent);
    const uint64_t mask = (UINT64_C(1) << shift) - 1;
    uint64_t remainder = mask;

    while (fraction < mantissa_end) {
        const uint8_t c = *fraction++;
        if (c == '.')
            continue;
        const uint64_t scaled = remainder * 10;
        const unsigned midpoint_digit = (unsigned)(scaled >> shift);
        const unsigned digit = (unsigned)(c - '0');
        if (digit != midpoint_digit)
            return integer + (digit > midpoint_digit);
        remainder = scaled & mask;
        if (remainder == 0)
            return next;
    }
    return integer;
}

static inline bool mpd_parse_decimal_integer_utf8(const uint8_t *begin, const uint8_t *end, int64_t *result)
{
    mpd_trim_utf8(&begin, &end);
    if (begin == end)
        return false;

    const bool negative = *begin == '-';
    if (negative || *begin == '+')
        ++begin;

    int64_t total_digits = 0;
    int64_t digits_before_point = 0;
    int64_t leading_zeroes = 0;
    bool decimal_point = false;
    const uint8_t *first_nonzero = NULL;
    const uint8_t *last_nonzero = NULL;
    const uint8_t *read = begin;
    while (read < end) {
        const unsigned digit = (unsigned)(*read - '0');
        if (digit <= 9) {
            ++total_digits;
            if (digit != 0) {
                if (first_nonzero == NULL)
                    first_nonzero = read;
                last_nonzero = read;
            } else if (first_nonzero == NULL) {
                ++leading_zeroes;
            }
        } else if (*read == '.') {
            if (decimal_point)
                return false;
            decimal_point = true;
            digits_before_point = total_digits;
        } else {
            break;
        }
        ++read;
    }

    if (total_digits == 0)
        return false;
    if (!decimal_point)
        digits_before_point = total_digits;

    const uint8_t *mantissa_end = read;
    const bool has_exponent = read < end && (*read | 0x20) == 'e';
    if (has_exponent) {
        ++read;
        const bool negative_exponent = read < end && *read == '-';
        if (read < end && (negative_exponent || *read == '+'))
            ++read;

        const uint8_t *exponent_start = read;
        int64_t exponent = 0;
        while (read < end && (unsigned)(*read - '0') <= 9) {
            // A larger exponent is already beyond any input-relative shift.
            if (exponent < INT64_C(0x100000000))
                exponent = exponent * 10 + (*read - '0');
            ++read;
        }
        if (read == exponent_start)
            return false;
        digits_before_point += negative_exponent ? -exponent : exponent;
    }

    while (read < end && mpd_ascii_space(*read))
        ++read;
    while (read < end && *read == 0)
        ++read;
    if (read != end)
        return false;

    const int64_t integer_digits = digits_before_point - leading_zeroes;
    if (first_nonzero == NULL || integer_digits < 0) {
        *result = 0;
        return true;
    }
    if (integer_digits > 19)
        return false;

    uint64_t integer = 0;
    const uint8_t *fraction = first_nonzero;
    for (int64_t digit = 0; digit < integer_digits; ++digit) {
        if (fraction < mantissa_end && *fraction == '.')
            ++fraction;
        const unsigned value = fraction < mantissa_end ? (unsigned)(*fraction++ - '0') : 0;
        integer = integer * 10 + value;
    }
    if (decimal_point || has_exponent)
        integer = mpd_integer_round_binary64(integer, fraction, mantissa_end, last_nonzero);

    const uint64_t magnitude_limit = (uint64_t)INT64_MAX + (unsigned)negative;
    if (integer > magnitude_limit)
        return false;
    *result = !negative ? (int64_t)integer : integer == magnitude_limit ? INT64_MIN : -(int64_t)integer;
    return true;
}

#endif
