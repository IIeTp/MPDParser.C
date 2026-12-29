#ifndef MPD_URL_BASE64URL_H
#define MPD_URL_BASE64URL_H

#include <stdint.h>
#include "mpd-profile.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

// Bit 6 marks valid input. The low six bits are the URL alphabet value.
static const uint8_t mpd_url_base64url_values[256] = {
    ['A'] = 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76,
    77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89,
    ['a'] = 90, 91, 92, 93, 94, 95, 96, 97, 98, 99, 100, 101, 102,
    103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115,
    ['0'] = 116, 117, 118, 119, 120, 121, 122, 123, 124, 125,
    ['-'] = 126, ['_'] = 127
};

static inline bool mpd_url_base64url_char(uint8_t byte)
{
    return mpd_url_base64url_values[byte] != 0;
}

#if defined(__SSE2__)
static inline void mpd_url_base64url_pack16(uint8_t *output, __m128i symbols)
{
    // Four symbols in each lane become three bytes in little-endian order.
    __m128i bytes = _mm_and_si128(_mm_slli_epi32(symbols, 2), _mm_set1_epi32(0x000000fc));
    bytes = _mm_or_si128(bytes, _mm_and_si128(_mm_srli_epi32(symbols, 12), _mm_set1_epi32(0x00000003)));
    bytes = _mm_or_si128(bytes, _mm_and_si128(_mm_slli_epi32(symbols, 4), _mm_set1_epi32(0x0000f000)));
    bytes = _mm_or_si128(bytes, _mm_and_si128(_mm_srli_epi32(symbols, 10), _mm_set1_epi32(0x00000f00)));
    bytes = _mm_or_si128(bytes, _mm_and_si128(_mm_slli_epi32(symbols, 6), _mm_set1_epi32(0x00c00000)));
    bytes = _mm_or_si128(bytes, _mm_and_si128(_mm_srli_epi32(symbols, 8), _mm_set1_epi32(0x003f0000)));
    const uint32_t first = (uint32_t)_mm_cvtsi128_si32(bytes);
    const uint32_t second = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(bytes, 4));
    const uint32_t third = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(bytes, 8));
    const uint32_t fourth = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(bytes, 12));
    const uint64_t low = first | (uint64_t)second << 24 | (uint64_t)third << 48;
    const uint32_t high = third >> 16 | fourth << 8;
    __builtin_memcpy(output, &low, sizeof low);
    __builtin_memcpy(output + sizeof low, &high, sizeof high);
}

static inline void mpd_url_base64url_unpack12(uint8_t *destination, const uint8_t *input)
{
    uint64_t low;
    uint32_t high;
    __builtin_memcpy(&low, input, sizeof low);
    __builtin_memcpy(&high, input + sizeof low, sizeof high);
    const __m128i bytes = _mm_setr_epi32((int32_t)low & 0x00ffffff, (int32_t)(low >> 24) & 0x00ffffff,
        (int32_t)(low >> 48) | ((int32_t)high & 255) << 16, (int32_t)(high >> 8));
    __m128i symbols = _mm_and_si128(_mm_srli_epi32(bytes, 2), _mm_set1_epi32(0x0000003f));
    symbols = _mm_or_si128(symbols, _mm_and_si128(_mm_slli_epi32(bytes, 12), _mm_set1_epi32(0x00003000)));
    symbols = _mm_or_si128(symbols, _mm_and_si128(_mm_srli_epi32(bytes, 4), _mm_set1_epi32(0x00000f00)));
    symbols = _mm_or_si128(symbols, _mm_and_si128(_mm_slli_epi32(bytes, 10), _mm_set1_epi32(0x003c0000)));
    symbols = _mm_or_si128(symbols, _mm_and_si128(_mm_srli_epi32(bytes, 6), _mm_set1_epi32(0x00030000)));
    symbols = _mm_or_si128(symbols, _mm_and_si128(_mm_slli_epi32(bytes, 8), _mm_set1_epi32(0x3f000000)));

    __m128i ascii = _mm_add_epi8(symbols, _mm_set1_epi8('A'));
    ascii = _mm_add_epi8(ascii, _mm_and_si128(_mm_cmpgt_epi8(symbols, _mm_set1_epi8(25)), _mm_set1_epi8(6)));
    ascii = _mm_add_epi8(ascii, _mm_and_si128(_mm_cmpgt_epi8(symbols, _mm_set1_epi8(51)), _mm_set1_epi8(-75)));
    ascii = _mm_add_epi8(ascii, _mm_and_si128(_mm_cmpgt_epi8(symbols, _mm_set1_epi8(61)), _mm_set1_epi8(-13)));
    ascii = _mm_add_epi8(ascii, _mm_and_si128(_mm_cmpeq_epi8(symbols, _mm_set1_epi8(63)), _mm_set1_epi8(49)));
    _mm_storeu_si128((__m128i_u *)destination, ascii);
}
#endif

// Consume one alphabet run and pack its complete groups. Strict mode
// accepts only complete groups and preserves one block's all-or-nothing write.
[[clang::always_inline]] static inline int32_t mpd_url_base64url_scan(const uint8_t *text,
    int32_t char_count, uint8_t *output, bool prefix)
{
    int32_t i = 0;
#if defined(__SSE2__)
    const __m128i upper_start = _mm_set1_epi8('A'), lower_start = _mm_set1_epi8('a');
    const __m128i digit_start = _mm_set1_epi8('0'), alphabet_span = _mm_set1_epi8(25);
    const __m128i digit_span = _mm_set1_epi8(9), dash = _mm_set1_epi8('-'), underscore = _mm_set1_epi8('_');
    for (; char_count - i >= 16; i += 16) {
        const __m128i input = _mm_loadu_si128((const __m128i_u *)(text + i));
        const __m128i upper = _mm_sub_epi8(input, upper_start);
        const __m128i lower = _mm_sub_epi8(input, lower_start);
        const __m128i digit = _mm_sub_epi8(input, digit_start);
        const __m128i upper_mask = _mm_cmpeq_epi8(upper, _mm_min_epu8(upper, alphabet_span));
        const __m128i lower_mask = _mm_cmpeq_epi8(lower, _mm_min_epu8(lower, alphabet_span));
        const __m128i digit_mask = _mm_cmpeq_epi8(digit, _mm_min_epu8(digit, digit_span));
        const __m128i dash_mask = _mm_cmpeq_epi8(input, dash), underscore_mask = _mm_cmpeq_epi8(input, underscore);
        const __m128i letters = _mm_or_si128(upper_mask, lower_mask);
        const __m128i other = _mm_or_si128(digit_mask, _mm_or_si128(dash_mask, underscore_mask));
        if ((unsigned)_mm_movemask_epi8(_mm_or_si128(letters, other)) != 0xffffu) {
            if (!prefix)
                return i;
            break;
        }
        if (output) {
            mpd_profile_work(prefix ? "encode.prefix16" : "encode.strict16", 16);
            __m128i symbols = _mm_and_si128(upper, upper_mask);
            symbols = _mm_or_si128(symbols, _mm_and_si128(_mm_add_epi8(lower, _mm_set1_epi8(26)), lower_mask));
            symbols = _mm_or_si128(symbols, _mm_and_si128(_mm_add_epi8(digit, _mm_set1_epi8(52)), digit_mask));
            symbols = _mm_or_si128(symbols, _mm_and_si128(dash_mask, _mm_set1_epi8(62)));
            symbols = _mm_or_si128(symbols, _mm_and_si128(underscore_mask, _mm_set1_epi8(63)));
            mpd_url_base64url_pack16(output, symbols);
            output += 12;
        }
    }
#endif
    for (; char_count - i >= 4; i += 4) {
        const uint32_t first = mpd_url_base64url_values[text[i]];
        const uint32_t second = mpd_url_base64url_values[text[i + 1]];
        const uint32_t third = mpd_url_base64url_values[text[i + 2]];
        const uint32_t fourth = mpd_url_base64url_values[text[i + 3]];
        if (!(first & second & third & fourth & 64)) {
            if (!prefix)
                return i;
            break;
        }
        if (output) {
            mpd_profile_work(prefix ? "encode.prefix4" : "encode.strict4", 4);
            *output++ = (uint8_t)((first << 2) | ((second >> 4) & 3));
            *output++ = (uint8_t)((second << 4) | ((third >> 2) & 15));
            *output++ = (uint8_t)((third << 6) | (fourth & 63));
        }
    }
    if (prefix)
        while (i < char_count && mpd_url_base64url_char(text[i]))
            ++i;
    return i;
}

// Encode independent four-character groups. Any trailing characters are
// handled by the surrounding URL layout.
static inline bool mpd_url_base64url_read(const uint8_t *text, int32_t char_count, uint8_t *output)
{
    return char_count >= 0 && char_count % 4 == 0 && (text || !char_count) &&
        mpd_url_base64url_scan(text, char_count, output, false) == char_count;
}

// Returns the alphabet-run length and writes three bytes per complete group.
// The caller provides enough space for char_count / 4 * 3 encoded bytes.
static inline int32_t mpd_url_base64url_pack_prefix(const uint8_t *text, int32_t char_count, uint8_t *output)
{
    const int32_t consumed = mpd_url_base64url_scan(text, char_count, output, true);
#if defined(MPD_CORPUS_WORK)
    if (output) {
        mpd_profile_work("encode.prefix", char_count);
        mpd_profile_work("encode.consumed", consumed);
        mpd_profile_work("encode.remainder", consumed % 4);
    }
#endif
    return consumed;
}

static inline void mpd_url_base64url_write(uint8_t *destination, const uint8_t *input, int32_t byte_count)
{
    static const uint8_t alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    int32_t i = 0;
#if defined(__SSE2__)
    for (; byte_count - i >= 12; i += 12, destination += 16)
        mpd_url_base64url_unpack12(destination, input + i);
#endif
    for (; byte_count - i >= 3; i += 3) {
        const uint32_t first = input[i], second = input[i + 1], third = input[i + 2];
        *destination++ = alphabet[first >> 2];
        *destination++ = alphabet[((first & 3) << 4) | (second >> 4)];
        *destination++ = alphabet[((second & 15) << 2) | (third >> 6)];
        *destination++ = alphabet[third & 63];
    }
}

#endif
