#ifndef MPD_UTF8_H
#define MPD_UTF8_H

#include <stddef.h>
#include <stdint.h>
#include "mpd-profile.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

// Returns the width of one scalar, or zero for an invalid or truncated sequence.
static inline int mpd_read_utf8_scalar(const uint8_t *source, int32_t available, uint32_t *scalar)
{
    if (available <= 0)
        return 0;

    uint32_t first = source[0];
    if (first < 0x80) {
        *scalar = first;
        return 1;
    }

    if (first < 0xc2 || first > 0xf4 || available < 2)
        return 0;

    uint32_t second = (uint32_t)source[1] - 0x80u;
    if (second > 0x3f)
        return 0;

    if (first < 0xe0) {
        *scalar = ((first & 0x1f) << 6) | second;
        return 2;
    }

    if (available < 3)
        return 0;

    uint32_t third = (uint32_t)source[2] - 0x80u;
    if (third > 0x3f)
        return 0;

    if (first < 0xf0) {
        if ((first == 0xe0 && second < 0x20) || (first == 0xed && second >= 0x20))
            return 0;

        *scalar = ((first & 0xf) << 12) | (second << 6) | third;
        return 3;
    }

    if (available < 4 || (first == 0xf0 && second < 0x10) || (first == 0xf4 && second >= 0x10))
        return 0;

    uint32_t fourth = (uint32_t)source[3] - 0x80u;
    if (fourth > 0x3f)
        return 0;

    *scalar = ((first & 7) << 18) | (second << 12) | (third << 6) | fourth;
    return 4;
}


static inline int mpd_ascii_hex_value(unsigned value)
{
    if (value - '0' <= 9)
        return (int)(value - '0');
    value = (value | 32u) - 'a';
    return value <= 5 ? (int)value + 10 : -1;
}

static inline bool mpd_match_ascii_prefix(const uint8_t *input, size_t length,
                                      const char *literal, size_t literal_length, bool fold)
{
    if (length < literal_length)
        return false;
    for (size_t i = 0; i < literal_length; ++i) {
        unsigned character = input[i];
        const unsigned expected = (unsigned char)literal[i];
        if (fold && expected >= 'a' && expected <= 'z')
            character |= 0x20;
        if (character != expected)
            return false;
    }
    return true;
}

static inline bool mpd_ascii_space(uint32_t c)
{
    return c == ' ' || (unsigned)(c - 9) <= 4;
}

static inline bool mpd_utf8_whitespace(uint32_t c)
{
    if (c <= 127)
        return mpd_ascii_space(c);

    return c == 0x85 || c == 0xa0 || c == 0x1680 ||
           (unsigned)(c - 0x2000) <= 10 || (unsigned)(c - 0x2028) <= 1 ||
           c == 0x202f || c == 0x205f || c == 0x3000;
}

static inline const uint8_t *mpd_skip_utf8_space(const uint8_t *begin, const uint8_t *end)
{
    while (begin < end) {
        if (*begin <= 127) {
            if (!mpd_ascii_space(*begin))
                break;
            ++begin;
            continue;
        }
        uint32_t scalar;
        const int32_t width = mpd_read_utf8_scalar(begin, (int32_t)(end - begin), &scalar);
        if (width <= 0 || !mpd_utf8_whitespace(scalar))
            break;
        begin += width;
    }
    return begin;
}

static inline void mpd_trim_utf8(const uint8_t **begin, const uint8_t **end)
{
    *begin = mpd_skip_utf8_space(*begin, *end);
    while (*begin < *end) {
        const uint8_t *last = *end - 1;
        if (*last <= 127) {
            if (!mpd_ascii_space(*last))
                break;
            *end = last;
            continue;
        }
        while (last > *begin && (last[0] & 0xc0) == 0x80 && *end - last < 4)
            --last;
        uint32_t scalar;
        const int32_t width = mpd_read_utf8_scalar(last, (int32_t)(*end - last), &scalar);
        if (width == 0 || width != *end - last || !mpd_utf8_whitespace(scalar))
            break;
        *end = last;
    }
}

static inline bool mpd_xml_space(uint32_t value)
{
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

static inline int32_t mpd_utf8_bom_size(const uint8_t *source, int32_t length)
{
    return length >= 3 && source[0] == 0xef && source[1] == 0xbb && source[2] == 0xbf ? 3 : 0;
}

static inline const uint8_t *mpd_find_either_byte(const uint8_t *begin, const uint8_t *end,
    uint8_t first, uint8_t second)
{
#if defined(MPD_CORPUS_WORK)
    const uint8_t *initial = begin;
    mpd_profile_work("delimiter.search", end - begin);
#endif
#if defined(__SSE2__)
    const __m128i first_vector = _mm_set1_epi8((char)first);
    const __m128i second_vector = _mm_set1_epi8((char)second);
    while (end - begin >= 16) {
        mpd_profile_work("delimiter.vector", 16);
        const __m128i input = _mm_loadu_si128((const __m128i_u *)begin);
        const __m128i matches = _mm_or_si128(_mm_cmpeq_epi8(input, first_vector),
            _mm_cmpeq_epi8(input, second_vector));
        const unsigned mask = (unsigned)_mm_movemask_epi8(matches);
        if (mask != 0) {
#if defined(MPD_CORPUS_WORK)
            const uint8_t *hit = begin + __builtin_ctz(mask);
            mpd_profile_work("delimiter.ahead", 15 - __builtin_ctz(mask));
            mpd_profile_work(*hit == first ? "delimiter.first" : "delimiter.second", hit - initial + 1);
#endif
            return begin + __builtin_ctz(mask);
        }
        begin += 16;
    }
#endif
#if defined(MPD_CORPUS_WORK)
    const uint8_t *tail = begin;
#endif
    while (begin < end && *begin != first && *begin != second)
        ++begin;
    mpd_profile_work("delimiter.scalar", begin - tail + (begin != end));
    mpd_profile_work(begin == end ? "delimiter.miss" : *begin == first ? "delimiter.first" : "delimiter.second",
        begin - initial + (begin != end));
    return begin;
}

// The XML branch validates characters as well as their UTF-8 encoding.
[[clang::always_inline]] static inline bool mpd_utf8_valid(const uint8_t *read, const uint8_t *end, bool xml_chars)
{
    mpd_profile_work(xml_chars ? "xml.input" : "utf8.input", end - read);
#if defined(MPD_CORPUS_WORK)
#define MPD_UTF8_LABEL(suffix) (xml_chars ? "xml." suffix : "utf8." suffix)
    const uint8_t *previous_end = read;
    int previous_width = 0, pending = 0;
#endif
#if defined(__SSE2__)
    const __m128i minimum = _mm_set1_epi8(32);
#endif
    while (read < end) {
#if defined(__SSE2__)
        if (end - read >= 16) {
            mpd_profile_work(xml_chars ? "xml.vector" : "utf8.vector", 16);
            const __m128i block = _mm_loadu_si128((const __m128i_u *)read);
            unsigned exceptions = (unsigned)_mm_movemask_epi8(xml_chars ? _mm_cmplt_epi8(block, minimum) : block);
            if (xml_chars && exceptions) {
                mpd_profile_work("xml.filter", 16);
                const __m128i tabs = _mm_cmpeq_epi8(block, _mm_set1_epi8('\t'));
                const __m128i cr = _mm_cmpeq_epi8(block, _mm_set1_epi8('\r'));
                const __m128i lf = _mm_cmpeq_epi8(block, _mm_set1_epi8('\n'));
                exceptions &= ~(unsigned)_mm_movemask_epi8(_mm_or_si128(tabs, _mm_or_si128(cr, lf)));
                mpd_profile_work(!exceptions ? "xml.whitespace" : *read >= 0x80 ? "xml.leading" : "xml.other", 16);
            } else if (xml_chars) {
                mpd_profile_work("xml.clean", 16);
            }
            if (exceptions == 0) {
                mpd_profile_work(xml_chars ? "xml.ascii" : "utf8.ascii", 16);
                read += 16;
                continue;
            }
            mpd_profile_work(xml_chars ? "xml.prefix" : "utf8.prefix", __builtin_ctz(exceptions));
            read += __builtin_ctz(exceptions);
        }
#endif
        const uint32_t unit = *read;
        if (unit < 0x80) {
            if (xml_chars && unit < 32 && !mpd_xml_space(unit)) {
                mpd_profile_work("xml.rejected", end - read);
                return false;
            }
            mpd_profile_work(xml_chars ? "xml.tail" : "utf8.tail", 1);
            ++read;
        } else {
            uint32_t scalar;
            const int width = mpd_read_utf8_scalar(read, (int32_t)(end - read), &scalar);
            if (width == 0 || (xml_chars && (scalar == 0xfffe || scalar == 0xffff))) {
                mpd_profile_work(xml_chars ? "xml.rejected" : "utf8.rejected", end - read);
                return false;
            }
            mpd_profile_work(xml_chars ? "xml.scalar" : "utf8.scalar", width);
#if defined(MPD_CORPUS_WORK)
            // Count disjoint groups of equal-width scalars. A group of five
            // three-byte scalars needs one more available byte for a 16-byte load.
            const ptrdiff_t gap = read - previous_end;
            const bool adjacent = !gap && width == previous_width;
            mpd_profile_work(width == 2 ? MPD_UTF8_LABEL("two") :
                width == 3 ? MPD_UTF8_LABEL("three") :
                MPD_UTF8_LABEL("four"), width);
            mpd_profile_work(!previous_width ? MPD_UTF8_LABEL("first") :
                gap == 1 ? MPD_UTF8_LABEL("single") :
                gap > 1 ? MPD_UTF8_LABEL("gap") :
                adjacent ? MPD_UTF8_LABEL("same") :
                MPD_UTF8_LABEL("change"), gap);
            pending = adjacent ? pending + 1 : 1;
            previous_end = read + width;
            previous_width = width;
            if (pending == 16 / width && (width != 3 || previous_end < end)) {
                mpd_profile_work(width == 2 ? MPD_UTF8_LABEL("group2") :
                    width == 3 ? MPD_UTF8_LABEL("group3") :
                    MPD_UTF8_LABEL("group4"), pending * width);
                pending = 0;
            }
#undef MPD_UTF8_LABEL
#endif
            read += width;
        }
    }
    return true;
}


static inline const uint8_t *mpd_skip_utf8_bom(const uint8_t *source, int32_t length)
{
    const int32_t bom = mpd_utf8_bom_size(source, length);
    return bom ? source + bom : source;
}

static inline bool mpd_utf8_is_valid(const uint8_t *begin, const uint8_t *end)
{
    return mpd_utf8_valid(begin, end, false);
}

int32_t mpd_validate_utf8(const uint8_t *source, int32_t length);

#endif
