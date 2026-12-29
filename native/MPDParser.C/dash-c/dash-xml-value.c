#include "../mpd-dash-utf8.h"
#include "../mpd-utf8.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

enum {
    XML_VALUE_TEXT = 0,
    XML_VALUE_ATTRIBUTE = 1,
    XML_VALUE_CDATA = 2,
    XML_VALUE_INVALID = -1,
    XML_VALUE_CAPACITY = -2
};

static int is_valid_scalar(uint32_t scalar)
{
    return scalar == '\t' || scalar == '\n' || scalar == '\r' ||
           (scalar >= 0x20 && scalar <= 0xd7ff) ||
           (scalar >= 0xe000 && scalar <= 0xfffd) ||
           (scalar >= 0x10000 && scalar <= 0x10ffff);
}

static int32_t take_entity(const uint8_t *source, int32_t length, int32_t *position,
                           const char *name, int32_t name_length, int32_t value)
{
    int32_t start = *position;
    if (name_length > length - start)
        return XML_VALUE_INVALID;

    for (int32_t i = 0; i < name_length; ++i) {
        if (source[start + i] != (uint8_t)name[i])
            return XML_VALUE_INVALID;
    }

    *position = start + name_length;
    return value;
}

static int32_t read_character_reference(const uint8_t *source, int32_t length,
                                        int32_t *position)
{
    int32_t cursor = *position + 1; // Skip '#'.
    unsigned radix = 10;
    if (cursor < length && source[cursor] == 'x') {
        radix = 16;
        ++cursor;
    }

    int32_t first_digit = cursor;
    uint32_t scalar = 0;
    while (cursor < length) {
        unsigned ch = source[cursor++];
        if (ch == ';') {
            if (cursor - 1 == first_digit || !is_valid_scalar(scalar))
                return XML_VALUE_INVALID;

            *position = cursor;
            return (int32_t)scalar;
        }

        unsigned digit = ch - '0';
        if (digit > 9) {
            const int hex = mpd_ascii_hex_value(ch);
            if (radix != 16 || hex < 0)
                return XML_VALUE_INVALID;
            digit = (unsigned)hex;
        }

        // Every intermediate scalar is bounded, so the next multiply is safe.
        scalar = scalar * radix + digit;
        if (scalar > 0x10ffff)
            return XML_VALUE_INVALID;
    }

    return XML_VALUE_INVALID;
}

// Keep reference parsing inline in the output decoder as well as in validation.
[[clang::always_inline]] static inline int32_t read_reference(const uint8_t *source, int32_t length, int32_t *position)
{
    if (*position == length)
        return XML_VALUE_INVALID;

    switch (source[*position]) {
    case '#':
        return read_character_reference(source, length, position);
    case 'a':
        if (take_entity(source, length, position, "amp;", 4, '&') >= 0)
            return '&';
        return take_entity(source, length, position, "apos;", 5, '\'');
    case 'q':
        return take_entity(source, length, position, "quot;", 5, '"');
    case 'l':
        return take_entity(source, length, position, "lt;", 3, '<');
    case 'g':
        return take_entity(source, length, position, "gt;", 3, '>');
    default:
        return XML_VALUE_INVALID;
    }
}

// Consume one already delimited literal or reference. Literal line endings
// fold before attribute-space normalization. Referenced whitespace stays intact.
static inline int32_t next_scalar_utf8(const uint8_t *source, int32_t length,
    int32_t *position, int32_t mode)
{
    int32_t start = *position;
    int32_t cursor = start + 1;
    uint32_t first = source[start];
    if (first < 32) {
        if (first == '\r') {
            if (cursor < length && source[cursor] == '\n')
                ++cursor;
            first = '\n';
        } else if (first != '\t' && first != '\n') {
            return XML_VALUE_INVALID;
        }

        if (mode == XML_VALUE_ATTRIBUTE)
            first = ' ';
    } else if (first == '&' && mode != XML_VALUE_CDATA) {
        int32_t scalar = read_reference(source, length, &cursor);
        if (scalar < 0)
            return XML_VALUE_INVALID;

        first = (uint32_t)scalar;
    } else if ((first == '<' && mode != XML_VALUE_CDATA) ||
               (first == ']' && mode != XML_VALUE_ATTRIBUTE &&
                length - cursor >= 2 && source[cursor] == ']' && source[cursor + 1] == '>')) {
        return XML_VALUE_INVALID;
    } else if (first >= 0x80) {
        int32_t width = mpd_read_utf8_scalar(source + start, length - start, &first);
        if (!width || first == 0xfffe || first == 0xffff)
            return XML_VALUE_INVALID;

        cursor = start + width;
    }

    *position = cursor;
    return (int32_t)first;
}

int32_t mpd_next_dash_xml_scalar_utf8(const uint8_t *source, int32_t length,
    int32_t *position, int32_t mode)
{
    if (!source || !position || length <= 0 ||
        (uint32_t)*position >= (uint32_t)length || (uint32_t)mode > XML_VALUE_CDATA)
        return XML_VALUE_INVALID;

    return next_scalar_utf8(source, length, position, mode);
}

static inline int32_t utf8_scalar_width(uint32_t scalar)
{
    if (scalar < 0x80)
        return 1;
    if (scalar < 0x800)
        return 2;
    return scalar < 0x10000 ? 3 : 4;
}

static inline void write_utf8_scalar(uint8_t *destination, uint32_t scalar, int32_t width)
{
    if (width == 1) {
        destination[0] = (uint8_t)scalar;
    } else if (width == 2) {
        destination[0] = (uint8_t)(0xc0 | (scalar >> 6));
        destination[1] = (uint8_t)(0x80 | (scalar & 0x3f));
    } else if (width == 3) {
        destination[0] = (uint8_t)(0xe0 | (scalar >> 12));
        destination[1] = (uint8_t)(0x80 | ((scalar >> 6) & 0x3f));
        destination[2] = (uint8_t)(0x80 | (scalar & 0x3f));
    } else {
        destination[0] = (uint8_t)(0xf0 | (scalar >> 18));
        destination[1] = (uint8_t)(0x80 | ((scalar >> 12) & 0x3f));
        destination[2] = (uint8_t)(0x80 | ((scalar >> 6) & 0x3f));
        destination[3] = (uint8_t)(0x80 | (scalar & 0x3f));
    }
}

// For an early exit, count only the prefix consumed by the scalar and vector readers.
#define profile_xml_tail(at) mpd_profile_work(last_entity ? \
    (materialize ? "decode.after" : "value.after") : \
    (materialize ? "decode.literal" : "value.literal"), (at) - last_entity)

// Specialize once for output and once for counting to keep validation store-free.
[[clang::always_inline]] static inline int32_t scan_value_utf8(const uint8_t *source,
    int32_t length, uint8_t *output, int32_t capacity, int32_t mode, int materialize)
{
    int32_t cursor = 0;
    int32_t written = 0;
#if defined(MPD_CORPUS_WORK)
    int32_t last_entity = 0;
#endif
    mpd_profile_work(materialize ? "decode.input" : "value.input", length);
#if defined(__SSE2__)
    const __m128i ampersand = _mm_set1_epi8(mode == XML_VALUE_CDATA ? 0 : '&');
    const __m128i open = _mm_set1_epi8(mode == XML_VALUE_CDATA ? 0 : '<');
    const __m128i bracket = _mm_set1_epi8(mode == XML_VALUE_ATTRIBUTE ? 0 : ']');
    const __m128i controls = _mm_set1_epi8(31);
#endif
    while (cursor < length) {
#if defined(__SSE2__)
        if (length - cursor >= 16 && (!materialize || capacity - written >= 16)) {
            mpd_profile_work(materialize ? "decode.vector" : "value.vector", 16);
            const __m128i block = _mm_loadu_si128((const __m128i_u *)(source + cursor));
            const __m128i delimiters = _mm_or_si128(_mm_cmpeq_epi8(block, ampersand),
                _mm_or_si128(_mm_cmpeq_epi8(block, open), _mm_cmpeq_epi8(block, bracket)));
            const unsigned exceptions = (unsigned)_mm_movemask_epi8(
                _mm_andnot_si128(delimiters, _mm_cmpgt_epi8(block, controls))) ^ 0xffffu;
            if (exceptions == 0) {
                mpd_profile_work(materialize ? "decode.ascii" : "value.ascii", 16);
                if (materialize)
                    _mm_storeu_si128((__m128i_u *)(output + written), block);

                cursor += 16;
                written += 16;
                continue;
            }

            const int32_t literal = __builtin_ctz(exceptions);
            mpd_profile_work(materialize ? "decode.prefix" : "value.prefix", literal);
            // Copy from the loaded block so in-place decoding may shorten the value.
            if (materialize && literal != 0)
                __builtin_memcpy(output + written, &block, (size_t)literal);
            cursor += literal;
            written += literal;
        }
#endif
#if defined(MPD_CORPUS_WORK)
        const int32_t begin = cursor;
#endif
        int32_t scalar = next_scalar_utf8(source, length, &cursor, mode);
        if (scalar < 0) {
            profile_xml_tail(begin);
            mpd_profile_work(materialize ? "decode.invalid" : "value.invalid", length - begin);
            return scalar;
        }

        int32_t width = utf8_scalar_width((uint32_t)scalar);
#if defined(MPD_CORPUS_WORK)
        const uint8_t first = source[begin];
        if (first == '&' && mode != XML_VALUE_CDATA) {
            mpd_profile_work(materialize ? "decode.entity" : "value.entity", cursor - begin);
            mpd_profile_work(last_entity ? (materialize ? "decode.between" : "value.between") :
                (materialize ? "decode.before" : "value.before"), begin - last_entity);
            last_entity = cursor;
            // A successful reference is at least four bytes, including '&' and ';'.
            if (source[begin + 1] == '#') {
                mpd_profile_work(source[begin + 2] == 'x' ? (materialize ? "decode.hex" : "value.hex") :
                    (materialize ? "decode.decimal" : "value.decimal"), cursor - begin);
            } else if (scalar == '&') {
                mpd_profile_work(materialize ? "decode.amp" : "value.amp", cursor - begin);
            } else if (scalar == '<' || scalar == '>') {
                mpd_profile_work(materialize ? "decode.angle" : "value.angle", cursor - begin);
            } else {
                mpd_profile_work(materialize ? "decode.quote" : "value.quote", cursor - begin);
            }
        } else if (first >= 32 && first < 128 && first != '<' && first != '&' && first != ']')
            mpd_profile_work(materialize ? "decode.plain" : "value.plain", cursor - begin);
        else
            mpd_profile_work(materialize ? "decode.other" : "value.other", cursor - begin);
#endif
        if (materialize) {
            if (capacity - written < width) {
                profile_xml_tail(cursor);
                mpd_profile_work("decode.full", length - cursor);
                return XML_VALUE_CAPACITY;
            }

            write_utf8_scalar(output + written, (uint32_t)scalar, width);
        }

        written += width;
    }

    profile_xml_tail(cursor);
    mpd_profile_work(materialize ? "decode.done" : "value.done", written);
    return written;
}
#undef profile_xml_tail

int32_t mpd_decode_dash_xml_value_utf8(const uint8_t *source, int32_t length,
    uint8_t *output, int32_t capacity, int32_t mode)
{
    if ((uint32_t)mode > XML_VALUE_CDATA || capacity < 0 ||
        (capacity > 0 && !output) || length < 0 || (length > 0 && !source))
        return XML_VALUE_INVALID;

    return scan_value_utf8(source, length, output, capacity, mode, 1);
}

int32_t mpd_validate_dash_xml_value_utf8(const uint8_t *source, int32_t length, int32_t mode)
{
    if ((uint32_t)mode > XML_VALUE_CDATA || length < 0 || (length > 0 && !source))
        return XML_VALUE_INVALID;

    return scan_value_utf8(source, length, NULL, 0, mode, 0);
}
