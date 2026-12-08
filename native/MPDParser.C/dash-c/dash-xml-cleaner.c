#include "dash-xml-nesting.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

static int removed_control(uint8_t unit)
{
    return unit < 32 && unit != 9 && unit != 10 && unit != 13;
}

dash_c0_scan dash_check_c0_cleanup(const uint8_t *source, int32_t length, int32_t first_control)
{
    const uint8_t *read = source;
    const uint8_t *end = source + length;
    const uint8_t *known = source + first_control;
    bool valid_after_cleanup = true;
#if defined(__SSE2__)
    const __m128i minimum = _mm_set1_epi8(32);
#endif
    while (read < end) {
#if defined(__SSE2__)
        if (end - read >= 16) {
            const __m128i block = _mm_loadu_si128((const __m128i_u *)read);
            const unsigned exceptions = (unsigned)_mm_movemask_epi8(_mm_cmplt_epi8(block, minimum));
            if (exceptions == 0) {
                read += 16;
                continue;
            }
            read += __builtin_ctz(exceptions);
        }
#endif
        if (*read < 128) {
            if (read != known && removed_control(*read)) {
                // Multiple controls use the ordinary cleaner and lexer after UTF-8 validation.
                return mpd_utf8_is_valid(read + 1, end) ? dash_c0_multiple : dash_c0_invalid_utf8;
            }
            ++read;
        } else {
            uint32_t scalar;
            const int32_t width = mpd_read_utf8_scalar(read, (int32_t)(end - read), &scalar);
            if (width <= 0)
                return dash_c0_invalid_utf8;
            valid_after_cleanup &= (scalar | 1u) != 0xffff;
            read += width;
        }
    }
    return valid_after_cleanup ? dash_c0_single_valid_xml : dash_c0_single;
}

#if defined(__SSE2__)
static unsigned removed_mask(__m128i block)
{
    __m128i low = _mm_cmpeq_epi8(_mm_subs_epu8(block, _mm_set1_epi8(31)), _mm_setzero_si128());
    __m128i whitespace = _mm_or_si128(_mm_cmpeq_epi8(block, _mm_set1_epi8(9)),
        _mm_cmpeq_epi8(block, _mm_set1_epi8(10)));
    whitespace = _mm_or_si128(whitespace, _mm_cmpeq_epi8(block, _mm_set1_epi8(13)));
    return (unsigned)_mm_movemask_epi8(_mm_andnot_si128(whitespace, low));
}
#endif

int32_t mpd_find_dash_xml_control_utf8(const uint8_t *source, int32_t length)
{
    if (length <= 0 || !source)
        return length == 0 ? 0 : -1;

    const uint8_t *read = source;
    const uint8_t *end = source + length;
#if defined(__SSE2__)
    const __m128i threshold = _mm_set1_epi8(32);
    while (end - read >= 64) {
        const __m128i blocks[] = {
            _mm_loadu_si128((const __m128i_u *)read),
            _mm_loadu_si128((const __m128i_u *)(read + 16)),
            _mm_loadu_si128((const __m128i_u *)(read + 32)),
            _mm_loadu_si128((const __m128i_u *)(read + 48))
        };
        const __m128i minimum = _mm_min_epu8(_mm_min_epu8(blocks[0], blocks[1]), _mm_min_epu8(blocks[2], blocks[3]));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_max_epu8(minimum, threshold), minimum)) != 0xffff) {
            // Only blocks with a low byte need to distinguish XML whitespace.
            for (int32_t i = 0; i < 4; ++i) {
                const unsigned mask = removed_mask(blocks[i]);
                if (mask)
                    return (int32_t)(read - source) + 16 * i + __builtin_ctz(mask);
            }
        }
        read += 64;
    }
    while (end - read >= 16) {
        unsigned mask = removed_mask(_mm_loadu_si128((const __m128i_u *)read));
        if (mask)
            return (int32_t)(read - source) + __builtin_ctz(mask);

        read += 16;
    }
#endif

    while (read < end && !removed_control(*read))
        ++read;

    return (int32_t)(read - source);
}

// The caller checks UTF-8 before removing raw C0 controls. Forward copying
// permits input and output to start at the same address.
int32_t mpd_remove_dash_xml_controls_utf8(const uint8_t *source, int32_t length,
    uint8_t *output, int32_t capacity)
{
    if (length < 0 || capacity < 0 || (capacity > 0 && !output) ||
        (length > 0 && !source))
        return -1;

    if (length == 0)
        return 0;

    const uint8_t *read = source;
    const uint8_t *end = source + length;
    int32_t written = 0;
#if defined(__SSE2__)
    while (end - read >= 16 && capacity - written >= 16) {
        __m128i block = _mm_loadu_si128((const __m128i_u *)read);
        unsigned mask = removed_mask(block);
        if (!mask) {
            _mm_storeu_si128((__m128i_u *)(output + written), block);
            written += 16;
        } else if (mask != 0xffffu) {
            for (int32_t lane = 0; lane < 16; ++lane) {
                if (!(mask & (1u << lane)))
                    output[written++] = read[lane];
            }
        }

        read += 16;
    }
#endif

    for (; read < end; ++read) {
        uint8_t byte = *read;
        if (!removed_control(byte)) {
            if (written == capacity)
                return -2;

            output[written++] = byte;
        }
    }

    return written;
}
