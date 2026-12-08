#ifndef MPD_DATE_TIME_H
#define MPD_DATE_TIME_H

#include "mpd-decimal-integer.h"

static constexpr int64_t mpd_ticks_per_second = INT64_C(10000000);
static constexpr int64_t mpd_max_utc_ticks = INT64_C(3155378975999999999);

static inline int mpd_date_digits(const uint8_t *value, int count)
{
    int64_t number;
    return mpd_read_short_decimal(value, value + count, &number) ? (int)number : -1;
}

// DASH additionally accepts a date without a clock, a space or lowercase
// separator, and truncates excess fractional digits. HLS keeps its own syntax.
static inline bool mpd_parse_iso_timestamp(const uint8_t *source, const uint8_t *end, bool dash, int64_t *result)
{
    if (end - source < 10 || source[4] != '-' || source[7] != '-')
        return false;

    const int year = mpd_date_digits(source, 4);
    const int month = mpd_date_digits(source + 5, 2);
    const int day = mpd_date_digits(source + 8, 2);
    if (year < 1 || month < 1 || month > 12 || day < 1)
        return false;

    static const int before_month[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    const int days_in_month = before_month[month] - before_month[month - 1] + (leap && month == 2);
    if (day > days_in_month)
        return false;

    const uint8_t *cursor = source + 10;
    int seconds_of_day = 0, fractional_ticks = 0;
    if (cursor < end && (*cursor == 'T' || (dash && (*cursor == 't' || *cursor == ' ')))) {
        if (end - cursor < 9 || cursor[3] != ':' || cursor[6] != ':')
            return false;
        const int hour = mpd_date_digits(cursor + 1, 2);
        const int minute = mpd_date_digits(cursor + 4, 2);
        const int second = mpd_date_digits(cursor + 7, 2);
        if ((unsigned)hour > 23 || (unsigned)minute > 59 || (unsigned)second > 59)
            return false;
        seconds_of_day = (hour * 60 + minute) * 60 + second;
        cursor += 9;
        if (cursor < end && *cursor == '.') {
            ++cursor;
            int digits = 0;
            while (cursor < end && (unsigned)(*cursor - '0') <= 9) {
                if (digits < 7) {
                    fractional_ticks = fractional_ticks * 10 + *cursor - '0';
                    ++digits;
                } else if (!dash) {
                    return false;
                }
                ++cursor;
            }
            if (digits == 0)
                return false;
            for (; digits < 7; ++digits)
                fractional_ticks *= 10;
        }
    } else if (!dash) {
        return false;
    }

    int utc_offset_seconds = 0;
    if (cursor != end && !(end - cursor == 1 && (*cursor == 'Z' || (dash && *cursor == 'z')))) {
        if (end - cursor != 6 || (*cursor != '+' && *cursor != '-') || cursor[3] != ':')
            return false;
        const int offset_hour = mpd_date_digits(cursor + 1, 2);
        const int offset_minute = mpd_date_digits(cursor + 4, 2);
        if ((unsigned)offset_hour > 14 || (unsigned)offset_minute > 59 || (offset_hour == 14 && offset_minute != 0))
            return false;
        utc_offset_seconds = (offset_hour * 60 + offset_minute) * (cursor[0] == '-' ? -60 : 60);
    }

    const int previous_year = year - 1;
    const int absolute_day = previous_year * 365 + previous_year / 4 - previous_year / 100 + previous_year / 400 +
        before_month[month - 1] + (leap && month > 2) + day - 1;
    const int64_t seconds = (int64_t)absolute_day * 86400 + seconds_of_day - utc_offset_seconds;
    const int64_t ticks = seconds * mpd_ticks_per_second + fractional_ticks;
    if ((uint64_t)ticks > (uint64_t)mpd_max_utc_ticks)
        return false;
    *result = ticks;
    return true;
}

#endif
