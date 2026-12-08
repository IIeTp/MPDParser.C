#include "../mpd-dash-utf8.h"

#include <stdckdint.h>

static constexpr uint64_t ticks_per_second = UINT64_C(10000000);

static bool resolve_presentation_ticks(int64_t period_time, uint64_t timescale, int64_t period_start,
    int64_t *result)
{
    const uint64_t magnitude = period_time < 0 ? UINT64_C(0) - (uint64_t)period_time : (uint64_t)period_time;
    const unsigned _BitInt(128) numerator = (unsigned _BitInt(128))magnitude * ticks_per_second;
    const uint64_t lower = (uint64_t)numerator;
    uint64_t remainder = (uint64_t)(numerator >> 64);
    // At 2^64 ticks or above, even the most favorable signed epoch cannot fit the result.
    if (remainder >= timescale)
        return false;

    uint64_t quotient;
    if (remainder == 0) {
        quotient = lower / timescale;
        remainder = lower % timescale;
    } else if (timescale <= UINT32_MAX) {
        // A 32-bit divisor consumes each lower-word half with a native 64-bit divide.
        const uint64_t upper_digit = (remainder << 32) | (lower >> 32);
        const uint64_t lower_digit = ((upper_digit % timescale) << 32) | (uint32_t)lower;
        quotient = ((upper_digit / timescale) << 32) | (lower_digit / timescale);
        remainder = lower_digit % timescale;
    } else {
        // Consume the lower word from its high bit, appending one quotient bit per step.
        // The divisor is a positive int64_t, so doubling a smaller remainder fits uint64_t.
        quotient = lower;
        for (unsigned bit = 0; bit < 64; ++bit) {
            remainder = (remainder << 1) | (quotient >> 63);
            quotient <<= 1;
            if (remainder >= timescale) {
                remainder -= timescale;
                quotient |= 1;
            }
        }
    }

    const _BitInt(128) rounded = (_BitInt(128))quotient + (remainder >= timescale - remainder);
    const _BitInt(128) ticks = (period_time < 0 ? -rounded : rounded) + period_start;
    if (ticks < INT64_MIN || ticks > INT64_MAX)
        return false;

    *result = (int64_t)ticks;
    return true;
}

[[gnu::noinline]] static int32_t project_exact_times(const int64_t *source, int64_t *period,
    int64_t *presentation, int32_t count, int64_t offset, const int64_t *period_start, int64_t factor)
{
    for (int32_t index = 0; index < count; ++index) {
        int64_t time;
        if (ckd_sub(&time, source[index], offset))
            return 0;

        const int64_t epoch = *period_start;
        int64_t scaled, ticks;
        if (ckd_mul(&scaled, time, factor)) {
            // The epoch may bring an out-of-range intermediate product back into range.
            const _BitInt(128) exact = (_BitInt(128))time * factor + epoch;
            if (exact < INT64_MIN || exact > INT64_MAX)
                return 0;
            ticks = (int64_t)exact;
        } else if (ckd_add(&ticks, scaled, epoch)) {
            return 0;
        }

        presentation[index] = ticks;
        period[index] = time;
    }

    return 1;
}

[[gnu::noinline]] static int32_t project_power_of_two_times(const int64_t *source, int64_t *period,
    int64_t *presentation, int32_t count, int64_t offset, const int64_t *period_start, uint64_t scale)
{
    const unsigned shift = (unsigned)__builtin_ctzll(scale);
    const uint64_t mask = scale - 1;
    const uint64_t half = scale >> 1;
    for (int32_t index = 0; index < count; ++index) {
        int64_t time;
        if (ckd_sub(&time, source[index], offset))
            return 0;

        const uint64_t magnitude = time < 0 ? UINT64_C(0) - (uint64_t)time : (uint64_t)time;
        const unsigned _BitInt(128) numerator = (unsigned _BitInt(128))magnitude * ticks_per_second;
        const uint64_t remainder = (uint64_t)numerator & mask;
        const _BitInt(128) rounded = (_BitInt(128))(numerator >> shift) + (remainder >= half);
        const _BitInt(128) ticks = (time < 0 ? -rounded : rounded) + *period_start;
        if (ticks < INT64_MIN || ticks > INT64_MAX)
            return 0;

        presentation[index] = (int64_t)ticks;
        period[index] = time;
    }

    return 1;
}

// The caller owns all buffers. Presentation output is optional when no period start was declared.
int32_t mpd_dash_project_typed_times(const int64_t *source, int64_t *period, int64_t *presentation, int32_t count,
    int64_t timescale, int64_t presentation_time_offset, const int64_t *period_start_ticks)
{
    if (count < 0 || timescale <= 0 ||
        (count > 0 && (source == nullptr || period == nullptr || (period_start_ticks != nullptr && presentation == nullptr))))
        return 0;

    if (!period_start_ticks) {
        if (presentation_time_offset == 0) {
            if (source != period) {
                for (int32_t index = 0; index < count; ++index)
                    period[index] = source[index];
            }
        } else {
            for (int32_t index = 0; index < count; ++index) {
                int64_t time;
                if (ckd_sub(&time, source[index], presentation_time_offset))
                    return 0;
                period[index] = time;
            }
        }
        return 1;
    }

    const uint64_t scale = (uint64_t)timescale;
    if (ticks_per_second % scale == 0)
        return project_exact_times(source, period, presentation, count, presentation_time_offset,
            period_start_ticks, (int64_t)(ticks_per_second / scale));
    if ((scale & (scale - 1)) == 0)
        return project_power_of_two_times(source, period, presentation, count, presentation_time_offset,
            period_start_ticks, scale);

    for (int32_t index = 0; index < count; ++index) {
        int64_t time;
        if (ckd_sub(&time, source[index], presentation_time_offset))
            return 0;

        if (!resolve_presentation_ticks(time, scale, *period_start_ticks, &presentation[index]))
            return 0;

        period[index] = time;
    }

    return 1;
}
