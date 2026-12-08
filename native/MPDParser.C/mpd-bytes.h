#ifndef MPD_BYTES_H
#define MPD_BYTES_H

#include <stddef.h>
#include <stdckdint.h>
#include <stdint.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

static inline size_t mpd_matching_prefix(const uint8_t *a, const uint8_t *b, size_t length)
{
    size_t i = 0;
#if defined(__SSE2__)
    while (length - i >= 16) {
        const __m128i left = _mm_loadu_si128((const __m128i_u *)(a + i));
        const __m128i right = _mm_loadu_si128((const __m128i_u *)(b + i));
        const unsigned differences = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(left, right)) ^ 0xffffu;
        if (differences)
            return i + (size_t)__builtin_ctz(differences);
        i += 16;
    }
#endif
    while (i < length && a[i] == b[i])
        ++i;
    return i;
}

static inline bool mpd_bytes_equal_short(const uint8_t *left, const uint8_t *right, size_t length)
{
    if (length >= 8) {
        uint64_t first_left, first_right, last_left, last_right;
        const size_t last = length - sizeof last_left;
        __builtin_memcpy(&first_left, left, sizeof first_left);
        __builtin_memcpy(&first_right, right, sizeof first_right);
        __builtin_memcpy(&last_left, left + last, sizeof last_left);
        __builtin_memcpy(&last_right, right + last, sizeof last_right);
        return ((first_left ^ first_right) | (last_left ^ last_right)) == 0;
    }
    if (length >= 4) {
        uint32_t first_left, first_right, last_left, last_right;
        const size_t last = length - sizeof last_left;
        __builtin_memcpy(&first_left, left, sizeof first_left);
        __builtin_memcpy(&first_right, right, sizeof first_right);
        __builtin_memcpy(&last_left, left + last, sizeof last_left);
        __builtin_memcpy(&last_right, right + last, sizeof last_right);
        return ((first_left ^ first_right) | (last_left ^ last_right)) == 0;
    }
    for (size_t i = 0; i < length; ++i) {
        if (left[i] != right[i])
            return false;
    }
    return true;
}

#if defined(__SSE2__)
__attribute__((noinline))
static bool mpd_bytes_equal_long(const uint8_t *left, const uint8_t *right, size_t length)
{
    do {
        const __m128i a = _mm_loadu_si128((const __m128i_u *)left);
        const __m128i b = _mm_loadu_si128((const __m128i_u *)right);
        if ((unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(a, b)) != 0xffffu)
            return false;
        left += 16;
        right += 16;
        length -= 16;
    } while (length >= 16);
    return mpd_bytes_equal_short(left, right, length);
}
#endif

static inline bool mpd_bytes_equal(const uint8_t *left, const uint8_t *right, size_t length)
{
    if (length >= 16) {
#if defined(__SSE2__)
        return mpd_bytes_equal_long(left, right, length);
#else
        return mpd_matching_prefix(left, right, length) == length;
#endif
    }
    return mpd_bytes_equal_short(left, right, length);
}


static inline size_t mpd_matching_suffix(const uint8_t *a_end, const uint8_t *b_end, size_t length)
{
    size_t i = 0;
#if defined(__SSE2__)
    while (length - i >= 16) {
        const __m128i left = _mm_loadu_si128((const __m128i_u *)(a_end - i - 16));
        const __m128i right = _mm_loadu_si128((const __m128i_u *)(b_end - i - 16));
        const unsigned differences = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(left, right)) ^ 0xffffu;
        if (differences)
            return i + (size_t)(__builtin_clz(differences) - 16);
        i += 16;
    }
#endif
    while (i < length && *(a_end - i - 1) == *(b_end - i - 1))
        ++i;
    return i;
}

static inline uint16_t mpd_be16(const uint8_t *input)
{
    uint16_t value;
    __builtin_memcpy(&value, input, sizeof value);
    return __builtin_bswap16(value);
}

static inline uint32_t mpd_be32(const uint8_t *input)
{
    uint32_t value;
    __builtin_memcpy(&value, input, sizeof value);
    return __builtin_bswap32(value);
}

static inline uint64_t mpd_be64(const uint8_t *input)
{
    uint64_t value;
    __builtin_memcpy(&value, input, sizeof value);
    return __builtin_bswap64(value);
}

static inline void mpd_write_be32(uint8_t *destination, uint32_t value)
{
    value = __builtin_bswap32(value);
    __builtin_memcpy(destination, &value, sizeof value);
}

// All isolated resource offsets are nonnegative. The result may equal INT64_MAX.
static inline int mpd_add_offset(int64_t start, uint64_t delta, int64_t *result)
{
    int64_t end;
    if (start < 0 || ckd_add(&end, start, delta))
        return 0;

    *result = end;
    return 1;
}

#endif
