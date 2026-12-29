#ifndef MPD_DASH_URL_BASE64URL_H
#define MPD_DASH_URL_BASE64URL_H

#include "../mpd-url-base64url.h"
#include "dash-x86-vector.h"

typedef void (*dash_base64url_unpack_fn)(uint8_t *destination, const uint8_t *input, int32_t bytes);
typedef int32_t (*dash_base64url_pack_fn)(const uint8_t *input, int32_t chars, uint8_t *destination);

// Keep one baseline tail. Inlining it into the target-specific functions
// otherwise duplicates the optimizer's vectorized scalar fallback.
[[gnu::noinline]] static void dash_base64url_unpack_tail(uint8_t *destination, const uint8_t *input, int32_t bytes)
{
    mpd_url_base64url_write(destination, input, bytes);
}

#if defined(__clang__) && defined(__x86_64__)
[[gnu::target("ssse3")]] static inline void dash_base64url_unpack_ssse3(uint8_t *destination,
    const uint8_t *input, int32_t bytes)
{
    const __m128i order = _mm_setr_epi8(1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
    const __m128i offsets = _mm_setr_epi8(65, 71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 0, 0);
    // Load only from a full readable vector. We consume its first 12 bytes.
    while (bytes >= 16) {
        const __m128i raw = _mm_loadu_si128((const __m128i_u *)input);
        const __m128i lanes = _mm_shuffle_epi8(raw, order);
        // [b,a,c,b] per lane arranges the first and third symbols in the
        // high halves of 16-bit products and the others in the low halves.
        const __m128i first = _mm_mulhi_epu16(_mm_and_si128(lanes, _mm_set1_epi32(0x0fc0fc00)),
            _mm_set1_epi32(0x04000040));
        const __m128i second = _mm_mullo_epi16(_mm_and_si128(lanes, _mm_set1_epi32(0x003f03f0)),
            _mm_set1_epi32(0x01000010));
        const __m128i symbols = _mm_or_si128(first, second);
        // Categories are 0 for A..Z, 1 for a..z, and 2..13 for 0..9, '-' and '_'.
        const __m128i category = _mm_sub_epi8(_mm_subs_epu8(symbols, _mm_set1_epi8(51)),
            _mm_cmpgt_epi8(symbols, _mm_set1_epi8(25)));
        _mm_storeu_si128((__m128i_u *)destination, _mm_add_epi8(symbols, _mm_shuffle_epi8(offsets, category)));
        input += 12;
        bytes -= 12;
        destination += 16;
    }
    dash_base64url_unpack_tail(destination, input, bytes);
}

[[gnu::target("avx2")]] static inline void dash_base64url_unpack_avx2(uint8_t *destination,
    const uint8_t *input, int32_t bytes)
{
    const __m256i order = _mm256_setr_epi8(
        1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10,
        5, 4, 6, 5, 8, 7, 9, 8, 11, 10, 12, 11, 14, 13, 15, 14);
    const __m128i ascii_offsets = _mm_setr_epi8(65, 71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 0, 0);
    const __m256i offsets = _mm256_broadcastsi128_si256(ascii_offsets);
    // Shift the high lane's starting index back to byte 8 within the
    // 32-byte load, then use its bytes 4..15 to read the second 12-byte block.
    while (bytes >= 32) {
        const __m256i raw = _mm256_loadu_si256((const __m256i_u *)input);
        const __m256i overlap = _mm256_permute4x64_epi64(raw, _MM_SHUFFLE(2, 1, 1, 0));
        const __m256i lanes = _mm256_shuffle_epi8(overlap, order);
        const __m256i first = _mm256_mulhi_epu16(_mm256_and_si256(lanes, _mm256_set1_epi32(0x0fc0fc00)),
            _mm256_set1_epi32(0x04000040));
        const __m256i second = _mm256_mullo_epi16(_mm256_and_si256(lanes, _mm256_set1_epi32(0x003f03f0)),
            _mm256_set1_epi32(0x01000010));
        const __m256i symbols = _mm256_or_si256(first, second);
        const __m256i category = _mm256_sub_epi8(_mm256_subs_epu8(symbols, _mm256_set1_epi8(51)),
            _mm256_cmpgt_epi8(symbols, _mm256_set1_epi8(25)));
        _mm256_storeu_si256((__m256i_u *)destination, _mm256_add_epi8(symbols, _mm256_shuffle_epi8(offsets, category)));
        input += 24;
        bytes -= 24;
        destination += 32;
    }
    dash_base64url_unpack_tail(destination, input, bytes);
}

[[gnu::target("avx2")]] static int32_t dash_base64url_pack_avx2(const uint8_t *input, int32_t chars,
    uint8_t *destination)
{
    enum { hyphen = 1, digit = 2, letter_first = 4, upper_last = 8, lower_last = 16, outside = 32 };
    enum { only_letter_first = outside | hyphen | digit | upper_last | lower_last };
    // The high nibble selects an ASCII class. The low nibble rejects classes
    // for which that byte is outside the alphabet.
    const __m256i classes = _mm256_broadcastsi128_si256(_mm_setr_epi8(outside, outside, hyphen, digit,
        letter_first, upper_last, letter_first, lower_last, outside, outside, outside, outside,
        outside, outside, outside, outside));
    const __m256i rejected = _mm256_broadcastsi128_si256(_mm_setr_epi8(outside | hyphen | letter_first,
        outside | hyphen, outside | hyphen, outside | hyphen, outside | hyphen,
        outside | hyphen, outside | hyphen, outside | hyphen, outside | hyphen,
        outside | hyphen, outside | hyphen | digit, only_letter_first, only_letter_first,
        outside | digit | upper_last | lower_last, only_letter_first, outside | hyphen | digit | lower_last));
    const __m256i offsets = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 62 - '-', 52 - '0',
        -'A', -'A', 26 - 'a', 26 - 'a', 0, 0, 0, 0, 0, 0, 0, 0));
    const __m256i nibble = _mm256_set1_epi8(15);
    const __m128i order = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    const __m256i shuffle = _mm256_broadcastsi128_si256(order);
    int32_t i = 0;
    for (; chars - i >= 32; i += 32, destination += 24) {
        const __m256i bytes = _mm256_loadu_si256((const __m256i_u *)(input + i));
        const __m256i high = _mm256_and_si256(_mm256_srli_epi16(bytes, 4), nibble);
        const __m256i low = _mm256_and_si256(bytes, nibble);
        if (!_mm256_testz_si256(_mm256_shuffle_epi8(classes, high), _mm256_shuffle_epi8(rejected, low)))
            break;

        const __m256i underscore = _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('_'));
        const __m256i adjusted = _mm256_add_epi8(bytes, _mm256_shuffle_epi8(offsets, high));
        const __m256i symbols = _mm256_add_epi8(adjusted, _mm256_and_si256(underscore, _mm256_set1_epi8(63 - ('_' - 'A'))));

        // Combine each quartet into one little-endian 24-bit lane, then put its bytes in URL order.
        const __m256i pairs = _mm256_maddubs_epi16(symbols, _mm256_set1_epi16(0x0140));
        const __m256i groups = _mm256_madd_epi16(pairs, _mm256_set1_epi32(0x00011000));
        const __m256i packed = _mm256_shuffle_epi8(groups, shuffle);
        const __m128i packed_low = _mm256_castsi256_si128(packed), packed_high = _mm256_extracti128_si256(packed, 1);
        const uint64_t first = (uint64_t)_mm_cvtsi128_si64(packed_low), third = (uint64_t)_mm_cvtsi128_si64(packed_high);
        const uint32_t second = (uint32_t)_mm_extract_epi32(packed_low, 2), fourth = (uint32_t)_mm_extract_epi32(packed_high, 2);
        __builtin_memcpy(destination, &first, sizeof first);
        __builtin_memcpy(destination + 8, &second, sizeof second);
        __builtin_memcpy(destination + 12, &third, sizeof third);
        __builtin_memcpy(destination + 20, &fourth, sizeof fourth);
        mpd_profile_work("encode.avx32", 32);
    }
    mpd_profile_work("encode.avx_input", chars);
    mpd_profile_work("encode.avx_tail", chars - i);
    return i + mpd_url_base64url_pack_prefix(input + i, chars - i, destination);
}

#endif

// Select once per visit, without storing CPU state in the plan.
static inline dash_base64url_unpack_fn dash_base64url_unpack_writer(void)
{
#if defined(__clang__) && defined(__x86_64__)
    switch (dash_x86_vectors()) {
    case dash_x86_vector_avx2: return dash_base64url_unpack_avx2;
    case dash_x86_vector_ssse3: return dash_base64url_unpack_ssse3;
    case dash_x86_vector_baseline: break;
    }
#endif
    return dash_base64url_unpack_tail;
}

static inline dash_base64url_pack_fn dash_base64url_pack_writer(void)
{
#if defined(__clang__) && defined(__x86_64__)
    if (dash_x86_vectors() == dash_x86_vector_avx2)
        return dash_base64url_pack_avx2;
#endif
    return mpd_url_base64url_pack_prefix;
}

#endif
