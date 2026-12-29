#ifndef MPD_BYTES_H
#define MPD_BYTES_H

#include <stddef.h>
#include <stdckdint.h>
#include <stdint.h>
#include "mpd-profile.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

static inline size_t mpd_matching_prefix(const uint8_t *a, const uint8_t *b, size_t length)
{
    size_t i = 0;
    mpd_profile_work(!length ? "prefix.empty" : length < 16 ? "prefix.short" : "prefix.long", length);
#if defined(__SSE2__)
    while (length - i >= 16) {
        mpd_profile_work("prefix.vector", 16);
        const __m128i left = _mm_loadu_si128((const __m128i_u *)(a + i));
        const __m128i right = _mm_loadu_si128((const __m128i_u *)(b + i));
        const unsigned differences = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(left, right)) ^ 0xffffu;
        if (differences) {
            mpd_profile_work("prefix.block_diff", i + (size_t)__builtin_ctz(differences));
            mpd_profile_work("prefix.ahead", 15 - __builtin_ctz(differences));
            mpd_profile_work("prefix.unused", length - i - 16);
            return i + (size_t)__builtin_ctz(differences);
        }
        i += 16;
    }
#endif
#if defined(MPD_CORPUS_WORK)
    const size_t tail = i;
#endif
    while (i < length && a[i] == b[i])
        ++i;
    mpd_profile_work("prefix.tail", i - tail + (i < length));
    mpd_profile_work(i == length ? "prefix.equal" : "prefix.tail_diff", i);
    mpd_profile_work("prefix.unused", length - i - (i < length));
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
#if defined(MPD_CORPUS_WORK)
static inline void profile_equality_mismatch(size_t input, size_t prefix, size_t examined)
{
    mpd_profile_work(prefix < 16 ? "equality.first" :
                     prefix >= input - 16 ? "equality.last" : "equality.middle", input);
    mpd_profile_work("equality.ahead", examined - prefix - 1);
    mpd_profile_work("equality.unused", input - examined);
}
#endif

__attribute__((noinline))
static bool mpd_bytes_equal_long(const uint8_t *left, const uint8_t *right, size_t length)
{
#if defined(MPD_CORPUS_WORK)
    const size_t input = length;
    mpd_profile_work(length < 32 ? "equality.small" : length < 64 ? "equality.medium" : "equality.large", length);
#endif
    do {
        mpd_profile_work("equality.block", 16);
        const __m128i a = _mm_loadu_si128((const __m128i_u *)left);
        const __m128i b = _mm_loadu_si128((const __m128i_u *)right);
        const unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(a, b));
        if (mask != 0xffffu) {
#if defined(MPD_CORPUS_WORK)
            const size_t prefix = input - length + (size_t)__builtin_ctz(mask ^ 0xffffu);
            mpd_profile_work("equality.block_diff", prefix);
            profile_equality_mismatch(input, prefix, input - length + 16);
#endif
            return false;
        }
        left += 16;
        right += 16;
        length -= 16;
    } while (length >= 16);
    const bool equal = mpd_bytes_equal_short(left, right, length);
#if defined(MPD_CORPUS_WORK)
    size_t tail = length;
    if (equal) {
        mpd_profile_work("equality.equal", input);
    } else {
        size_t i = 0;
        while (i < length && left[i] == right[i])
            ++i;
        if (length < 4)
            tail = i + 1;
        mpd_profile_work("equality.tail_diff", input - length + i);
        profile_equality_mismatch(input, input - length + i, input - length + tail);
    }
    // The short reader loads both ends for 4 to 15 bytes. Count the overlap once per operand.
    const size_t read = length >= 8 ? 16 : length >= 4 ? 8 : tail;
    mpd_profile_work("equality.tail", tail);
    mpd_profile_work("equality.read", read);
    mpd_profile_work("equality.overlap", read - tail);
#endif
    return equal;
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
    mpd_profile_work(!length ? "suffix.empty" : length < 16 ? "suffix.short" : "suffix.long", length);
#if defined(__SSE2__)
    while (length - i >= 16) {
        mpd_profile_work("suffix.vector", 16);
        const __m128i left = _mm_loadu_si128((const __m128i_u *)(a_end - i - 16));
        const __m128i right = _mm_loadu_si128((const __m128i_u *)(b_end - i - 16));
        const unsigned differences = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(left, right)) ^ 0xffffu;
        if (differences) {
            mpd_profile_work("suffix.block_diff", i + (size_t)(__builtin_clz(differences) - 16));
            mpd_profile_work("suffix.ahead", 31 - __builtin_clz(differences));
            mpd_profile_work("suffix.unused", length - i - 16);
            return i + (size_t)(__builtin_clz(differences) - 16);
        }
        i += 16;
    }
#endif
#if defined(MPD_CORPUS_WORK)
    const size_t tail = i;
#endif
    while (i < length && *(a_end - i - 1) == *(b_end - i - 1))
        ++i;
    mpd_profile_work("suffix.tail", i - tail + (i < length));
    mpd_profile_work(i == length ? "suffix.equal" : "suffix.tail_diff", i);
    mpd_profile_work("suffix.unused", length - i - (i < length));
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
