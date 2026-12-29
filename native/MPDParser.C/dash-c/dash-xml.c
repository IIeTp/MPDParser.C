#include "../mpd-dash-utf8.h"
#include "../mpd-utf8.h"
#include "dash-xml-view.h"
#include "dash-xml-nesting.h"
#include "dash-file.h"
#include "../mpd-bytes.h"
#include "dash-timeline-row.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

enum {
    XML_INVALID = -1,
    XML_CAPACITY = -2,
    XML_DTD = -3
};

// Validation of the complete input precedes name scanning. The resume
// flag means that this validation has already succeeded for the same buffer.
// ASCII NameChar is bit 0 and NameStartChar is bit 1.
static const uint8_t ascii_name_chars[128] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 0x00..0x0f
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 0x10..0x1f
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, // 0x20..0x2f
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 3, 0, 0, 0, 0, 0, // 0x30..0x3f
    0, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, // 0x40..0x4f
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 3, // 0x50..0x5f
    0, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, // 0x60..0x6f
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 0 // 0x70..0x7f
};

static inline int unicode_bmp_name_character(uint32_t unit, int first)
{
    if ((unit >= 0xc0 && unit <= 0xd6) || (unit >= 0xd8 && unit <= 0xf6) ||
        (unit >= 0xf8 && unit <= 0x2ff) || (unit >= 0x370 && unit <= 0x37d) ||
        (unit >= 0x37f && unit <= 0x1fff) || (unit >= 0x200c && unit <= 0x200d) ||
        (unit >= 0x2070 && unit <= 0x218f) || (unit >= 0x2c00 && unit <= 0x2fef) ||
        (unit >= 0x3001 && unit <= 0xd7ff) || (unit >= 0xf900 && unit <= 0xfdcf) ||
        (unit >= 0xfdf0 && unit <= 0xfffd)) {
        return 1;
    }

    return !first && (unit == 0xb7 || unit - 0x300u <= 0x6fu ||
        unit - 0x203fu <= 1u);
}

[[clang::always_inline]] static inline int validate_chars(const uint8_t *source, int32_t length)
{
    return mpd_utf8_valid(source, source + length, true);
}
static __attribute__((noinline)) int unicode_name_width(const uint8_t *read,
    const uint8_t *end, int first)
{
    uint32_t scalar;
    int width = mpd_read_utf8_scalar(read, (int32_t)(end - read), &scalar);
    if (!width)
        return 0;

    if (scalar > 0xffff)
        return scalar <= 0xeffff ? width : 0;

    return unicode_bmp_name_character(scalar, first) ? width : 0;
}

static void write_token(mpd_xml_token *token, int32_t kind, int32_t offset,
    int32_t end, int32_t name_offset, int32_t name_length)
{
    token->kind = kind;
    token->offset = offset;
    token->length = end - offset;
    token->name_offset = name_offset;
    token->name_length = name_length;
    token->flags = 0;
}

static int32_t read_name(const uint8_t *source, int32_t length, int32_t start)
{
    const uint8_t *read = source + start;
    const uint8_t *end = source + length;
    mpd_profile_work("name.input", 0);
    if (read == end) {
        mpd_profile_work("name.empty", 0);
        return start;
    }

    unsigned first = *read;
    mpd_profile_work("name.range", 1);
    if (first < sizeof ascii_name_chars) {
        if (!(ascii_name_chars[first] & 2)) {
            mpd_profile_work("name.rejected", 0);
            return start;
        }

        mpd_profile_work("name.ascii", 1);
        ++read;
    } else {
        int width = unicode_name_width(read, end, 1);
        if (!width) {
            mpd_profile_work("name.rejected", 0);
            return start;
        }

        mpd_profile_work("name.unicode", width);
        read += width;
    }

    while (read < end) {
        unsigned unit = *read;
        mpd_profile_work("name.range", 1);
        if (unit < sizeof ascii_name_chars) {
            if (!ascii_name_chars[unit]) {
                break;
            }

            mpd_profile_work("name.ascii", 1);
            ++read;
            continue;
        }

        int width = unicode_name_width(read, end, 0);
        if (!width) {
            break;
        }

        mpd_profile_work("name.unicode", width);
        read += width;
    }

    mpd_profile_work(read == end ? "name.end" : "name.stop", read - (source + start));
    return (int32_t)(read - source);
}

static int32_t skip_space(const uint8_t *source, int32_t length, int32_t cursor)
{
    // At this point XML 1.0 character validation has excluded other C0 controls.
    while (cursor < length && source[cursor] <= 32) {
        ++cursor;
    }

    return cursor;
}

[[clang::always_inline]]
static inline int32_t scan_attribute_value(const uint8_t *source, int32_t length, int32_t cursor, uint8_t quote)
{
    mpd_profile_work(quote == '"' ? "attribute.double" : "attribute.single", length - cursor);
    if (cursor == length || source[cursor] == quote || source[cursor] == '<') {
        mpd_profile_work(cursor == length ? "attribute.truncated" :
            source[cursor] == quote ? "attribute.empty" : "attribute.invalid", length - cursor);
        return cursor;
    }

    int32_t stop;
    [[clang::always_inline]]
    stop = (int32_t)(mpd_find_either_byte(source + cursor + 1, source + length, quote, '<') - source);
#if defined(MPD_CORPUS_WORK)
    const int32_t bytes = stop - cursor;
    mpd_profile_work(stop == length ? "attribute.end" :
        source[stop] == quote ? "attribute.quote" : "attribute.less", bytes);
    mpd_profile_work(bytes == 1 ? "attribute.one" : bytes <= 4 ? "attribute.tiny" :
        bytes < 16 ? "attribute.short" : bytes == 16 ? "attribute.block" :
        bytes < 64 ? "attribute.medium" : "attribute.long", bytes);
#endif
    return stop;
}

[[clang::always_inline]]
static inline int32_t scan_open(const uint8_t *source, int32_t length, int32_t start,
    mpd_xml_token *output, int32_t capacity, int32_t *written)
{
    int32_t name = start + 1;
    int32_t cursor = read_name(source, length, name);
    if (cursor == name) {
        return XML_INVALID;
    }

    if (*written == capacity) {
        return XML_CAPACITY;
    }

    mpd_xml_token *opening = &output[(*written)++];
    write_token(opening, MPD_XML_OPEN, start, cursor, name, cursor - name);

    while (cursor < length) {
        uint8_t next = source[cursor];
        if (next != '>' && next != '/') {
            if (next > 32) {
                return XML_INVALID;
            }

            cursor = skip_space(source, length, cursor);
            if (cursor == length) {
                return XML_INVALID;
            }

            next = source[cursor];
        }

        if (next == '/') {
            if (length - cursor < 2 || source[cursor + 1] != '>') {
                return XML_INVALID;
            }

            ++cursor;
            opening->flags = MPD_XML_EMPTY;
            next = '>';
        }

        if (next == '>') {
            opening->length = ++cursor - start;
            return cursor;
        }

        name = cursor;
        int32_t name_end = read_name(source, length, name);
        mpd_profile_work("assignment.input", name_end - name);
        if (name_end == name) {
            mpd_profile_work("assignment.invalid", 0);
            return XML_INVALID;
        }

        cursor = skip_space(source, length, name_end);
        mpd_profile_work("assignment.before", cursor - name_end);
        if (cursor == length || source[cursor] != '=') {
            mpd_profile_work("assignment.no_equal", cursor - name);
            return XML_INVALID;
        }

#if defined(MPD_CORPUS_WORK)
        const int32_t equal = cursor;
#endif
        cursor = skip_space(source, length, cursor + 1);
        mpd_profile_work("assignment.after", cursor - equal - 1);
        if (cursor == length || (source[cursor] != '"' && source[cursor] != '\'')) {
            mpd_profile_work("assignment.no_quote", cursor - name);
            return XML_INVALID;
        }

        uint8_t quote = source[cursor++];
#if defined(MPD_CORPUS_WORK)
        const bool spaced = cursor - name_end != 2;
        const bool single = quote == '\'';
        mpd_profile_work(spaced ? (single ? "assignment.spaced_single" : "assignment.spaced_double") :
            name_end - name == 1 ? (single ? "assignment.one_single" : "assignment.one_double") :
            (single ? "assignment.long_single" : "assignment.long_double"), cursor - name);
#endif
        int32_t value = cursor;
        cursor = scan_attribute_value(source, length, cursor, quote);
        if (cursor == length || source[cursor] == '<') {
            return XML_INVALID;
        }

        // A tag with partial attribute output is retried from its opening '<'.
        if (*written == capacity) {
            return XML_CAPACITY;
        }

        write_token(&output[(*written)++], MPD_XML_ATTRIBUTE, value, cursor, name, name_end - name);
        ++cursor;
    }

    return XML_INVALID;
}

static int32_t scan_text(const uint8_t *source, int32_t length, int32_t cursor)
{
    mpd_profile_work("xmltext.input", length - cursor);
#if defined(__SSE2__)
    const __m128i open = _mm_set1_epi8('<');
    const __m128i bracket = _mm_set1_epi8(']');
    const __m128i close = _mm_set1_epi8('>');
    while (length - cursor >= 18) {
        mpd_profile_work("xmltext.vector", 16);
        const uint8_t *read = source + cursor;
        const __m128i block = _mm_loadu_si128((const __m128i_u *)read);
        unsigned matches = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(block, open));
        const __m128i brackets = _mm_cmpeq_epi8(block, bracket);
        const unsigned positions = (unsigned)_mm_movemask_epi8(brackets);
        // A trailing bracket may begin a delimiter that crosses the vector boundary.
        if (positions & ((positions >> 1) | 0x8000u)) {
            mpd_profile_work("xmltext.extra", 32);
            const __m128i next = _mm_loadu_si128((const __m128i_u *)(read + 1));
            const __m128i last = _mm_loadu_si128((const __m128i_u *)(read + 2));
            matches |= (unsigned)_mm_movemask_epi8(_mm_and_si128(brackets,
                _mm_and_si128(_mm_cmpeq_epi8(next, bracket), _mm_cmpeq_epi8(last, close))));
        }
        if (matches) {
            mpd_profile_work("xmltext.ahead", 15 - __builtin_ctz(matches));
            cursor += __builtin_ctz(matches);
            mpd_profile_work(source[cursor] == '<' ? "xmltext.open" : "xmltext.close", length - cursor);
            return source[cursor] == '<' ? cursor : XML_INVALID;
        }
        cursor += 16;
    }
#endif
    while (cursor < length && source[cursor] != '<') {
        mpd_profile_work("xmltext.scalar", 1);
        if (source[cursor] == ']' && length - cursor >= 3 &&
            source[cursor + 1] == ']' && source[cursor + 2] == '>') {
            mpd_profile_work("xmltext.close", length - cursor);
            return XML_INVALID;
        }

        ++cursor;
    }

    if (cursor < length)
        mpd_profile_work("xmltext.scalar", 1);
    mpd_profile_work(cursor < length ? "xmltext.open" : "xmltext.end", length - cursor);
    return cursor;
}

#if defined(__SSE2__)
// Keep the vector loop shared by XML dispatch and the lexical hints.
[[gnu::noinline]]
#endif
static int32_t find_pair(const uint8_t *source, int32_t length, int32_t cursor, uint8_t first, uint8_t second)
{
    ptrdiff_t position = cursor;
    const ptrdiff_t end = length;
#if defined(__SSE2__)
    const __m128i first_marker = _mm_set1_epi8((char)first);
    const __m128i second_marker = _mm_set1_epi8((char)second);
    for (; position < end - 16; position += 16) {
        const uint8_t *read = source + position;
        const __m128i starts = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)read), first_marker);
        if (_mm_movemask_epi8(starts)) {
            const __m128i followers = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)(read + 1)), second_marker);
            const unsigned pairs = (unsigned)_mm_movemask_epi8(_mm_and_si128(starts, followers));
            if (pairs)
                return (int32_t)position + __builtin_ctz(pairs);
        }
    }
#endif

    for (; position < end - 1; ++position) {
        if (source[position] == first && source[position + 1] == second)
            return (int32_t)position;
    }

    return XML_INVALID;
}

static int32_t scan_cdata(const uint8_t *source, int32_t length, int32_t cursor)
{
    mpd_profile_work("cdata.input", length - cursor);
    while (length - cursor >= 3) {
        mpd_profile_work("cdata.scalar", 1);
        if (source[cursor] == ']' && source[cursor + 1] == ']' && source[cursor + 2] == '>') {
            mpd_profile_work("cdata.close", length - cursor);
            return cursor + 3;
        }

        ++cursor;
    }

    mpd_profile_work("cdata.end", length - cursor);
    return XML_INVALID;
}

static bool markup_at(const uint8_t *source, int32_t length, int32_t cursor,
                      const char *literal, int32_t size)
{
    if (size > length - cursor)
        return false;
    for (int32_t i = 0; i < size; ++i) {
        if (source[cursor + i] != (uint8_t)literal[i])
            return false;
    }
    return true;
}

// A lexical hint can skip the streaming pass. The scanner still decides validity.
bool mpd_dash_xml_has_timeline_hint(const uint8_t *source, int32_t length)
{
    int32_t cursor = 8; // Eight bytes in "<Segment" before "Timeline".
    while (cursor < length) {
        int32_t marker = find_pair(source, length, cursor, 'T', 'i');
        if (marker < 0)
            return false;
        if (markup_at(source, length, marker - 8, "<SegmentTimeline", 16))
            return true;
        cursor = marker + 2;
    }
    return false;
}

bool dash_xml_has_sparse_hint(const uint8_t *source, int32_t length)
{
    for (int32_t cursor = 1; cursor < length;) {
        const int32_t marker = find_pair(source, length, cursor, 'S', 'e');
        if (marker < 0)
            break;
        if ((source[marker - 1] == '<' || source[marker - 1] == ':') &&
            (markup_at(source, length, marker, "SegmentList", 11) ||
             markup_at(source, length, marker, "SegmentTimeline", 15)))
            return true;
        cursor = marker + 2;
    }
    return false;
}

static int32_t prolog_quoted(const uint8_t *source, int32_t length, int32_t cursor, bool public_id)
{
    if (cursor >= length || (source[cursor] != '\'' && source[cursor] != '"'))
        return XML_INVALID;
    uint8_t quote = source[cursor++];
    static const char public_punctuation[] = " -'()+,./:=?;!*#@$_%";
    while (cursor < length) {
        uint8_t ch = source[cursor++];
        if (ch == quote)
            return cursor;
        if (public_id && (unsigned)((ch | 32) - 'a') > 25 && (unsigned)(ch - '0') > 9 &&
            ch != '\r' && ch != '\n') {
            size_t i = 0;
            while (i < sizeof public_punctuation - 1 && ch != public_punctuation[i])
                ++i;
            if (i == sizeof public_punctuation - 1)
                return XML_INVALID;
        }
    }
    return XML_INVALID;
}

static int32_t skip_subset(const uint8_t *source, int32_t length, int32_t cursor)
{
    for (;;) {
        cursor = skip_space(source, length, cursor);
        if (cursor == length)
            return XML_INVALID;
        if (source[cursor] == ']')
            return cursor + 1;
        if (markup_at(source, length, cursor, "<!--", 4)) {
            int32_t end = find_pair(source, length, cursor + 4, '-', '-');
            if (end < 0 || length - end < 3 || source[end + 2] != '>')
                return XML_INVALID;
            cursor = end + 3;
        } else if (markup_at(source, length, cursor, "<?", 2)) {
            int32_t end = find_pair(source, length, cursor + 2, '?', '>');
            if (end < 0)
                return XML_INVALID;
            cursor = end + 2;
        } else if (source[cursor] == '%') {
            int32_t start = cursor + 1;
            int32_t end = read_name(source, length, start);
            if (end == start || end == length || source[end] != ';')
                return XML_INVALID;
            cursor = end + 1;
        } else {
            static const char *const declarations[] = {"<!ELEMENT", "<!ATTLIST", "<!ENTITY", "<!NOTATION"};
            static const int32_t sizes[] = {9, 9, 8, 10};
            int32_t name_end = 0;
            for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
                if (length - cursor > sizes[i] && source[cursor + sizes[i]] <= 32 &&
                    markup_at(source, length, cursor, declarations[i], sizes[i])) {
                    name_end = cursor + sizes[i];
                    break;
                }
            }
            if (!name_end)
                return XML_INVALID;
            cursor = name_end;
            while (cursor < length && source[cursor] != '>') {
                if (source[cursor] == '<')
                    return XML_INVALID;
                if (source[cursor] == '\'' || source[cursor] == '"') {
                    cursor = prolog_quoted(source, length, cursor, false);
                    if (cursor < 0)
                        return cursor;
                } else {
                    ++cursor;
                }
            }
            if (cursor == length)
                return XML_INVALID;
            ++cursor;
        }
    }
}

static int32_t scan_doctype(const uint8_t *source, int32_t length, int32_t cursor)
{
    int32_t name = skip_space(source, length, cursor);
    if (name == cursor)
        return XML_INVALID;
    int32_t after_name = read_name(source, length, name);
    if (after_name == name)
        return XML_INVALID;
    cursor = skip_space(source, length, after_name);
    bool public_id = markup_at(source, length, cursor, "PUBLIC", 6);
    if (cursor != after_name && (public_id || markup_at(source, length, cursor, "SYSTEM", 6))) {
        int32_t quoted = skip_space(source, length, cursor + 6);
        if (quoted == cursor + 6)
            return XML_INVALID;
        cursor = prolog_quoted(source, length, quoted, public_id);
        if (cursor < 0)
            return cursor;
        if (public_id) {
            quoted = skip_space(source, length, cursor);
            if (quoted == cursor)
                return XML_INVALID;
            cursor = prolog_quoted(source, length, quoted, false);
            if (cursor < 0)
                return cursor;
        }
        cursor = skip_space(source, length, cursor);
    }
    if (cursor < length && source[cursor] == '[') {
        cursor = skip_subset(source, length, cursor + 1);
        if (cursor < 0)
            return cursor;
        cursor = skip_space(source, length, cursor);
    }
    return cursor < length && source[cursor] == '>' ? cursor + 1 : XML_INVALID;
}

static int32_t declaration_attribute(const uint8_t *source, int32_t end, int32_t cursor,
                                     const char *name, int32_t length, int32_t *value_start, int32_t *value_length)
{
    if (!markup_at(source, end, cursor, name, length))
        return XML_INVALID;
    cursor = skip_space(source, end, cursor + length);
    if (cursor >= end || source[cursor] != '=')
        return XML_INVALID;
    int32_t quote = skip_space(source, end, cursor + 1);
    cursor = prolog_quoted(source, end, quote, false);
    if (cursor < 0)
        return cursor;
    *value_start = quote + 1;
    *value_length = cursor - quote - 2;
    return cursor;
}

static bool xml_declaration(const uint8_t *source, int32_t begin, int32_t end)
{
    int32_t cursor = skip_space(source, end, begin);
    if (cursor == begin)
        return false;
    int32_t start, size;
    cursor = declaration_attribute(source, end, cursor, "version", 7, &start, &size);
    if (cursor < 0 || size != 3 || !markup_at(source, cursor, start, "1.0", 3))
        return false;
    int32_t next = skip_space(source, end, cursor);
    if (next != cursor && markup_at(source, end, next, "encoding", 8)) {
        cursor = declaration_attribute(source, end, next, "encoding", 8, &start, &size);
        if (cursor < 0 || size == 0 || (unsigned)((source[start] | 32) - 'a') > 25)
            return false;
        for (int32_t i = 1; i < size; ++i) {
            const unsigned ch = source[start + i];
            const unsigned letter = ch | 32;
            if (!((letter >= 'a' && letter <= 'z') || (ch >= '0' && ch <= '9') ||
                ch == '.' || ch == '_' || ch == '-'))
                return false;
        }
        next = skip_space(source, end, cursor);
    }
    if (next != cursor && markup_at(source, end, next, "standalone", 10)) {
        cursor = declaration_attribute(source, end, next, "standalone", 10, &start, &size);
        if (cursor < 0 || !((size == 3 && markup_at(source, cursor, start, "yes", 3)) ||
                             (size == 2 && markup_at(source, cursor, start, "no", 2))))
            return false;
        next = skip_space(source, end, cursor);
    }
    return next == end;
}

static int32_t skip_sparse_list_space(const uint8_t *source, int32_t end, int32_t position)
{
    while (position < end && mpd_xml_space(source[position]))
        ++position;
    return position;
}

#if defined(__SSE2__)
static inline __m128i projected_attribute_exceptions(const uint8_t *text, __m128i quote,
    __m128i open, __m128i ampersand, __m128i minimum)
{
    const __m128i block = _mm_loadu_si128((const __m128i_u *)text);
    const __m128i markup = _mm_or_si128(_mm_cmpeq_epi8(block, quote), _mm_cmpeq_epi8(block, open));
    const __m128i special = _mm_or_si128(_mm_cmpeq_epi8(block, ampersand), _mm_cmplt_epi8(block, minimum));
    return _mm_or_si128(markup, special);
}
#endif

[[clang::always_inline]]
static inline const uint8_t *scan_ascii_attribute_prefix(const uint8_t *read, const uint8_t *end, uint8_t quote)
{
#if defined(__SSE2__)
    const __m128i quote_bytes = _mm_set1_epi8((char)quote);
    const __m128i open = _mm_set1_epi8('<');
    const __m128i ampersand = _mm_set1_epi8('&');
    const __m128i minimum = _mm_set1_epi8(32);
    // First keep the short-attribute path on the exact vector scan.
    const uint8_t *prefix_end = end - read >= 128 ? read + 64 : end;
    while (prefix_end - read >= 16) {
        const unsigned mask = (unsigned)_mm_movemask_epi8(
            projected_attribute_exceptions(read, quote_bytes, open, ampersand, minimum));
        if (mask)
            return read + __builtin_ctz(mask);
        read += 16;
    }
    while (end - read >= 64) {
        const __m128i low = _mm_or_si128(projected_attribute_exceptions(read, quote_bytes, open, ampersand, minimum),
            projected_attribute_exceptions(read + 16, quote_bytes, open, ampersand, minimum));
        const __m128i high = _mm_or_si128(projected_attribute_exceptions(read + 32, quote_bytes, open, ampersand, minimum),
            projected_attribute_exceptions(read + 48, quote_bytes, open, ampersand, minimum));
        if (_mm_movemask_epi8(_mm_or_si128(low, high)))
            break;
        read += 64;
    }
    while (end - read >= 16) {
        const unsigned mask = (unsigned)_mm_movemask_epi8(
            projected_attribute_exceptions(read, quote_bytes, open, ampersand, minimum));
        if (mask)
            return read + __builtin_ctz(mask);
        read += 16;
    }
#endif
    while (read < end && *read >= 32 && *read < 128 && *read != quote && *read != '<' && *read != '&')
        ++read;
    return read;
}

const uint8_t *dash_scan_ascii_attribute_prefix(const uint8_t *read, const uint8_t *end, uint8_t quote)
{
    return scan_ascii_attribute_prefix(read, end, quote);
}

// Projection has to validate bytes that disappear from the projected XML.
// Scan the ASCII prefix once, then let the existing reader handle exceptions.
static int32_t scan_projected_attribute_value(const uint8_t *source, int32_t limit, int32_t value,
    uint8_t quote, int32_t position, int32_t *prefix)
{
    const uint8_t *read = source + (*prefix > value - position && *prefix <= limit - position ?
        position + *prefix : value);
    const uint8_t *end = source + limit;
    const uint8_t *first_entity = NULL;
scan_printable:
    read = scan_ascii_attribute_prefix(read, end, quote);
    if (read != end && *read == '&' && markup_at(source, limit, (int32_t)(read - source), "&amp;", 5)) {
        if (!first_entity)
            first_entity = read;
        read += 5;
        goto scan_printable;
    }

    *prefix = (int32_t)((first_entity ? first_entity : read) - (source + position));
    if (read == end || *read == quote || *read == '<')
        return (int32_t)(read - source);

    const int32_t suffix = (int32_t)(read - source);
    const int32_t close = scan_attribute_value(source, limit, suffix, quote);
    if (close < limit && source[close] == quote &&
        mpd_validate_dash_xml_value_utf8(read, close - suffix, 1) < 0)
        return dash_projected_row_invalid;
    return close;
}

static inline int32_t sparse_list_value_end(const uint8_t *source, int32_t end, int32_t value, uint8_t quote,
    int32_t maximum, int32_t position, int32_t *prefix, int32_t *literal, bool validate)
{
    const int32_t limit = end - value > maximum ? value + maximum + 1 : end;
    int32_t close;
    if (validate) {
        if (!prefix)
            return dash_projected_row_invalid;
        close = scan_projected_attribute_value(source, limit, value, quote, position, prefix);
    } else {
        int32_t resume = prefix && *prefix > value - position && *prefix <= limit - position ?
            position + *prefix : value;
        if (literal && *literal == dash_replay_literal_pending) {
            resume = (int32_t)(scan_ascii_attribute_prefix(source + resume, source + limit, quote) - source);
            if (resume < limit) {
                const uint8_t stop = source[resume];
                // Other exceptions do not establish that the planner would decode.
                *literal = stop == quote || stop == '&' || stop == '\r' || stop == '\n' || stop == '\t' ?
                    resume - value : -1;
            }
        }
        close = scan_attribute_value(source, limit, resume, quote);
        if (prefix)
            *prefix = close - position;
    }
    if (close < 0)
        return close;
    if (validate && close == end)
        return dash_projected_row_incomplete;
    return close < limit && source[close] == quote ? close : 0;
}

[[clang::always_inline]]
static inline int32_t scan_list_row(const uint8_t *source, int32_t end, int32_t position,
    mpd_xml_token *media, mpd_xml_token *range, int32_t name_prefix, int32_t maximum,
    dash_projected_row_prefix *prefix, bool validate, bool opener_checked)
{
    if (!source || !media || !range || media == range || position < 0 || end < position)
        return 0;
    media->kind = range->kind = 0;
    int32_t cursor;
    if (name_prefix == 0 && end - position > 18 &&
        (opener_checked ? mpd_bytes_equal_short(source + position + 2, (const uint8_t *)"egmentURL media=", 16) :
            markup_at(source, end, position, "<SegmentURL media=", 18)) &&
        (source[position + 18] == '"' || source[position + 18] == '\'')) {
        const int32_t value = position + 19;
        const int32_t close = sparse_list_value_end(source, end, value, source[value - 1],
            maximum, position, prefix ? &prefix->media : NULL, prefix ? &prefix->literal : NULL, validate);
        if (close <= 0)
            return close;
        write_token(media, MPD_XML_ATTRIBUTE, value, close, position + 12, 5);
        cursor = close + 1;
        if (end - cursor >= 2 && source[cursor] == '/' && source[cursor + 1] == '>')
            return cursor + 2;
        if (end - cursor > 12 && markup_at(source, end, cursor, " mediaRange=", 12) &&
            (source[cursor + 12] == '"' || source[cursor + 12] == '\'')) {
            const int32_t range_value = cursor + 13;
            const int32_t range_close = sparse_list_value_end(source, end, range_value, source[range_value - 1],
                maximum, position, prefix ? &prefix->range : NULL, NULL, validate);
            if (range_close <= 0)
                return range_close;
            write_token(range, MPD_XML_ATTRIBUTE, range_value, range_close, cursor + 1, 10);
            cursor = range_close + 1;
            if (end - cursor >= 2 && source[cursor] == '/' && source[cursor + 1] == '>')
                return cursor + 2;
        }
    } else {
        if (opener_checked ? !mpd_bytes_equal_short(source + position + 2 + name_prefix, (const uint8_t *)"egmentURL", 9) :
            (end - position <= name_prefix || source[position] != '<' ||
             !markup_at(source, end, position + 1 + name_prefix, "SegmentURL", 10)))
            return 0;
        cursor = position + 11 + name_prefix;
    }
    for (;;) {
        int32_t name = skip_sparse_list_space(source, end, cursor);
        if (end - name >= 2 && source[name] == '/' && source[name + 1] == '>')
            return media->kind == MPD_XML_ATTRIBUTE ? name + 2 : 0;
        if (validate) {
            const int32_t left = end - name;
            if (left == 0 || (left == 1 && source[name] == '/' && media->kind == MPD_XML_ATTRIBUTE) ||
                (name > cursor && left < 10 && markup_at(source, end, name, "mediaRange", left)))
                return dash_projected_row_incomplete;
        }
        if (name == cursor || !markup_at(source, end, name, "media", 5))
            return 0;

        bool ranged = markup_at(source, end, name + 5, "Range", 5);
        mpd_xml_token *attribute = ranged ? range : media;
        int32_t name_length = ranged ? 10 : 5;
        if (attribute->kind == MPD_XML_ATTRIBUTE)
            return 0;
        cursor = skip_sparse_list_space(source, end, name + name_length);
        if (validate && cursor == end)
            return dash_projected_row_incomplete;
        if (cursor >= end || source[cursor] != '=')
            return 0;
        cursor = skip_sparse_list_space(source, end, cursor + 1);
        if (validate && cursor == end)
            return dash_projected_row_incomplete;
        if (cursor >= end || (source[cursor] != '"' && source[cursor] != '\''))
            return 0;

        uint8_t quote = source[cursor++];
        const int32_t value = cursor;
        cursor = sparse_list_value_end(source, end, value, quote, maximum, position,
            prefix ? (ranged ? &prefix->range : &prefix->media) : NULL,
            prefix && !ranged ? &prefix->literal : NULL, validate);
        if (cursor <= 0)
            return cursor;
        write_token(attribute, MPD_XML_ATTRIBUTE, value, cursor, name, name_length);
        ++cursor;
    }
}

int32_t mpd_dash_sparse_list_row_utf8(const uint8_t *source, int32_t end, int32_t position,
    mpd_xml_token *media, mpd_xml_token *range)
{
    return scan_list_row(source, end, position, media, range, 0, MPD_XML_DASH_LIST_VALUE_MAX, NULL, false, false);
}

int32_t dash_buffered_list_prefix(const uint8_t *source, int32_t end, int32_t position)
{
    if (!source || position < 0 || end < position || end - position < 11)
        return -1;
    if (markup_at(source, end, position, "<SegmentURL", 11))
        return 0;
    const int32_t name = position + 1;
    const int32_t prefix = read_name(source, end, name) - name - 10;
    return prefix >= 2 && source[name + prefix - 1] == ':' ? prefix : -1;
}

int32_t dash_scan_buffered_list_row(const uint8_t *source, int32_t end, int32_t position,
    const uint8_t *expected_prefix, int32_t prefix_bytes, mpd_xml_token *media, mpd_xml_token *range)
{
    if (!source || position < 0 || end < position || end - position < 11)
        return 0;
    if (prefix_bytes > 0 && prefix_bytes <= end - position - 11 &&
        mpd_matching_prefix(source + position + 1, expected_prefix, (size_t)prefix_bytes) == (size_t)prefix_bytes) {
        const int32_t after = scan_list_row(source, end, position, media, range, prefix_bytes, INT32_MAX, NULL, false, false);
        if (after > position)
            return after;
    }
    int32_t prefix = dash_buffered_list_prefix(source, end, position);
    return prefix >= 0 ? scan_list_row(source, end, position, media, range, prefix, INT32_MAX, NULL, false, false) : 0;
}

int32_t dash_scan_stream_list_row(const uint8_t *source, int32_t end, int32_t position,
    mpd_xml_token *media, mpd_xml_token *range, dash_projected_row_prefix *scanned)
{
    return scan_list_row(source, end, position, media, range, 0, INT32_MAX, scanned, false, true);
}

int32_t dash_scan_projected_list_row(const uint8_t *source, int32_t end, int32_t position,
    mpd_xml_token *media, mpd_xml_token *range, dash_projected_row_prefix *prefix)
{
    return scan_list_row(source, end, position, media, range, 0, INT32_MAX, prefix, true, true);
}

int32_t dash_scan_prefixed_stream_list_row(const uint8_t *source, int32_t end, int32_t position,
    int32_t name_prefix, mpd_xml_token *media, mpd_xml_token *range,
    dash_projected_row_prefix *scanned, bool validate)
{
    return scan_list_row(source, end, position, media, range, name_prefix, INT32_MAX, scanned, validate, true);
}

static bool sparse_attribute_valid(const uint8_t *source, const mpd_xml_token *attribute)
{
    if (attribute->kind != MPD_XML_ATTRIBUTE)
        return true;
    const uint8_t *begin = source + attribute->offset;
    const uint8_t *end = begin + attribute->length;
    return mpd_find_either_byte(begin, end, '&', '&') == end ||
        mpd_validate_dash_xml_value_utf8(begin, attribute->length, 1) >= 0;
}

static int32_t scan_sparse_list_run(const uint8_t *source, int32_t length, int32_t start,
    int32_t prefix_offset, int32_t prefix_bytes, int32_t maximum, mpd_xml_token *token)
{
    int32_t count = 0;
    int32_t after = start;
    bool has_range = false;
    for (int32_t position = start; position < length;) {
        mpd_xml_token media, range;
        if (prefix_bytes && (length - position <= prefix_bytes || source[position] != '<' ||
            mpd_matching_prefix(source + position + 1, source + prefix_offset, (size_t)prefix_bytes) !=
                (size_t)prefix_bytes))
            break;
        int32_t end = scan_list_row(source, length, position, &media, &range, prefix_bytes, maximum, NULL, false, false);
        // Keep the entire first unsupported row in the ordinary lexer and
        // name resolver. Their malformed-document error ordering still applies.
        if (end == 0 || !sparse_attribute_valid(source, &media) || !sparse_attribute_valid(source, &range))
            break;
        ++count;
        has_range |= range.kind == MPD_XML_ATTRIBUTE;
        after = end;
        position = skip_sparse_list_space(source, length, end);
    }
    if (count < 2)
        return 0;

    write_token(token, MPD_XML_OPEN, start, after, start + 1, 10 + prefix_bytes);
    // The shortest possible row is more than eight bytes, so this fits int32_t.
    token->flags = MPD_XML_EMPTY | MPD_XML_DASH_LIST_RUN |
        (has_range ? MPD_XML_DASH_LIST_RANGE : 0) | (count << MPD_XML_DASH_LIST_RUN_SHIFT);
    return after;
}

static inline const uint8_t *skip_short_timeline_digits(const uint8_t *cursor, const uint8_t *end)
{
    const uint8_t *limit = end - cursor > 18 ? cursor + 18 : end;
    while (cursor < limit && (unsigned)(*cursor - '0') <= 9)
        ++cursor;
    return cursor;
}

static inline const uint8_t *scan_short_explicit_timeline_row(const uint8_t *row, const uint8_t *end)
{
    if (end - row < 16 || !mpd_bytes_equal(row, (const uint8_t *)"<S t=", 5) ||
        (row[5] != '"' && row[5] != '\''))
        return NULL;

    // Both digit spans fit in int64_t. The lexer only needs their boundaries.
    const uint8_t *time = row + 6;
    const uint8_t *after = time;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    // The minimum row length ensures eight readable bytes after the quote.
    // Short fields use the scalar scan. A long numeric field starts with a full word of digits.
    if ((unsigned)(time[3] - '0') <= 9 && (unsigned)(time[7] - '0') <= 9) {
        uint64_t block;
        __builtin_memcpy(&block, time, sizeof block);
        // Earlier digits cannot carry or borrow into the first non-digit lane.
        const uint64_t mask = (block | (block - UINT64_C(0x3030303030303030)) |
            (block + UINT64_C(0x4646464646464646))) & UINT64_C(0x8080808080808080);
        if (mask)
            return NULL;
        after += 8;
    }
#endif
    after = skip_short_timeline_digits(after, end - time > 18 ? time + 18 : end);
    if (after == time || end - after < 9 || *after != row[5] ||
        after[1] != ' ' || after[2] != 'd' || after[3] != '=' ||
        (after[4] != '"' && after[4] != '\''))
        return NULL;

    const uint8_t *duration = after + 5;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (end - duration >= 7 && duration[4] == duration[-1] && duration[5] == '/' && duration[6] == '>') {
        uint32_t lanes;
        __builtin_memcpy(&lanes, duration, sizeof lanes);
        lanes ^= UINT32_C(0x30303030);
        if (!(lanes & UINT32_C(0xf0f0f0f0)) &&
            !((lanes + UINT32_C(0x06060606)) & UINT32_C(0x10101010)))
            return duration + 7;
    }
#endif
    after = skip_short_timeline_digits(duration, end);
    if (after == duration || end - after < 3 || *after != duration[-1] || after[1] != '/' || after[2] != '>')
        return NULL;
    return after + 3;
}

static int32_t scan_sparse_timeline_run(const uint8_t *source, int32_t length, int32_t start,
    int32_t prefix_offset, int32_t prefix_bytes, mpd_xml_token *token)
{
    const uint8_t *begin = source + start, *end = source + length, *after = begin;
    int32_t count = 0;
    while (count < (INT32_MAX >> MPD_XML_DASH_TIMELINE_RUN_SHIFT)) {
        const uint8_t *position = dash_timeline_space(after, end);
        const uint8_t *next = prefix_bytes ? NULL : scan_short_explicit_timeline_row(position, end);
        if (!next) {
            mpd_dash_timeline_run row;
            next = prefix_bytes ?
                dash_read_prefixed_timeline_row(position, end, source + prefix_offset, prefix_bytes, &row) :
                dash_read_plain_timeline_row(position, end, &row);
        }
        if (!next)
            break;
        after = next;
        ++count;
    }
    if (count < 2)
        return 0;

    const int32_t finish = (int32_t)(after - source);
    write_token(token, MPD_XML_OPEN, start, finish, start + 1, 1 + prefix_bytes);
    token->flags = MPD_XML_EMPTY | MPD_XML_DASH_TIMELINE_RUN | (count << MPD_XML_DASH_TIMELINE_RUN_SHIFT);
    return finish;
}

enum { sparse_short_lists = 1, sparse_buffered_lists = 2 };

[[clang::always_inline]]
static inline int32_t scan_xml_impl(const uint8_t *source, int32_t length, mpd_xml_token *output, int32_t capacity,
    uint32_t resume, mpd_xml_progress *progress, bool document, bool sparse, int32_t sparse_lists,
    const uint8_t *repeat_records, int32_t remaining_repeats)
{
    if (capacity < 0 || (capacity > 0 && !output) || length < 0) {
        return XML_INVALID;
    }

    if (length == 0) {
        return 0;
    }

    int32_t cursor = (int32_t)(resume & UINT32_C(0x7fffffff));
    if (!source || cursor > length ||
        ((resume & UINT32_C(0x80000000)) == 0 && !validate_chars(source, length))) {
        return XML_INVALID;
    }

    // Keep offsets relative to the original input, including a leading BOM.
    if (cursor == 0)
        cursor = mpd_utf8_bom_size(source, length);

    int32_t written = 0, depth = 0, list_depth = 0, timeline_depth = 0;
    int32_t list_prefix_offset = 0, list_prefix_bytes = 0;
    int32_t timeline_prefix_offset = 0, timeline_prefix_bytes = 0;
    while (cursor < length) {
        int32_t start = cursor;
        int32_t name = -1;
        int32_t name_length = 0;
        int32_t kind;
        int32_t complete = written;
        if (source[start] != '<') {
            kind = MPD_XML_TEXT;
            cursor = scan_text(source, length, start);
        } else {
            if (length - start < 2) {
                return XML_INVALID;
            }

            switch (source[start + 1]) {
            case '/': {
                kind = MPD_XML_CLOSE;
                name = start + 2;
                int32_t end = read_name(source, length, name);
                if (end == name) {
                    return XML_INVALID;
                }

                name_length = end - name;
                cursor = skip_space(source, length, end);
                if (cursor == length || source[cursor] != '>') {
                    return XML_INVALID;
                }

                ++cursor;
                if (sparse && depth > 0) {
                    if (depth == list_depth)
                        list_depth = 0;
                    if (depth == timeline_depth)
                        timeline_depth = 0;
                    --depth;
                }
                break;
            }
            case '?': {
                kind = MPD_XML_PI;
                name = start + 2;
                int32_t end = read_name(source, length, name);
                if (end == name || end == length) {
                    return XML_INVALID;
                }

                name_length = end - name;
                if (source[end] > 32) {
                    if (length - end < 2 || source[end] != '?' || source[end + 1] != '>') {
                        return XML_INVALID;
                    }

                    cursor = end + 2;
                } else {
                    int32_t terminator = find_pair(source, length, end, '?', '>');
                    cursor = terminator < 0 ? XML_INVALID : terminator + 2;
                }
                if (document && cursor >= 0 && name_length == 3 && markup_at(source, length, name, "xml", 3) &&
                    !xml_declaration(source, end, cursor - 2))
                    return XML_INVALID;

                break;
            }
            case '!': {
                cursor = start + 2;
                int32_t remaining = length - cursor;
                if (remaining >= 2 && source[cursor] == '-' && source[cursor + 1] == '-') {
                    kind = MPD_XML_COMMENT;
                    int32_t terminator = find_pair(source, length, cursor + 2, '-', '-');
                    if (terminator < 0 || length - terminator < 3 || source[terminator + 2] != '>') {
                        return XML_INVALID;
                    }

                    cursor = terminator + 3;
                } else if (remaining >= 7 && source[cursor] == '[' && source[cursor + 1] == 'C' &&
                    source[cursor + 2] == 'D' && source[cursor + 3] == 'A' && source[cursor + 4] == 'T' &&
                    source[cursor + 5] == 'A' && source[cursor + 6] == '[') {
                    kind = MPD_XML_CDATA;
                    cursor = scan_cdata(source, length, cursor + 7);
                } else if (remaining >= 7 && source[cursor] == 'D' && source[cursor + 1] == 'O' &&
                    source[cursor + 2] == 'C' && source[cursor + 3] == 'T' && source[cursor + 4] == 'Y' &&
                    source[cursor + 5] == 'P' && source[cursor + 6] == 'E') {
                    if (!document)
                        return XML_DTD;
                    kind = MPD_XML_DOCTYPE;
                    cursor = scan_doctype(source, length, cursor + 7);
                } else {
                    return XML_INVALID;
                }

                break;
            }
            default:
                if (sparse && depth != 0 && ((sparse_lists && list_depth == depth) || timeline_depth == depth) &&
                    (source[start + 1] == 'S' || (timeline_depth == depth && timeline_prefix_bytes &&
                      source[start + 1] == source[timeline_prefix_offset]) ||
                     (sparse_lists && list_depth == depth && list_prefix_bytes &&
                      source[start + 1] == source[list_prefix_offset])) &&
                    written < capacity) {
                    int32_t after;
                    if (timeline_depth == depth) {
                        int32_t limit = length;
                        while (remaining_repeats > 0) {
                            int32_t marker;
                            __builtin_memcpy(&marker, repeat_records +
                                (size_t)(remaining_repeats - 1) * sizeof(dash_projected_timeline_run), sizeof marker);
                            if (marker >= start) {
                                if (marker < limit)
                                    limit = marker;
                                break;
                            }
                            --remaining_repeats;
                        }
                        // The repeat row needs its own token. Leave it for the ordinary lexer.
                        after = limit > start ? scan_sparse_timeline_run(source, limit, start,
                            timeline_prefix_offset, timeline_prefix_bytes, &output[written]) : 0;
                    } else {
                        after = scan_sparse_list_run(source, length, start, list_prefix_offset, list_prefix_bytes,
                            sparse_lists == sparse_buffered_lists ? INT32_MAX : MPD_XML_DASH_LIST_VALUE_MAX,
                            &output[written]);
                    }
                    if (after > 0) {
                        cursor = after;
                        ++written;
                        continue;
                    }
                }
                cursor = scan_open(source, length, start, output, capacity, &written);
                if (cursor >= 0) {
                    const mpd_xml_token *open = &output[complete];
                    if (sparse && !(open->flags & MPD_XML_EMPTY)) {
                        ++depth;
                        const int32_t prefix = open->name_length - 11;
                        if (sparse_lists && list_depth == 0 &&
                            (prefix == 0 || (sparse_lists == sparse_buffered_lists && prefix >= 2 &&
                             source[open->name_offset + prefix - 1] == ':')) &&
                            markup_at(source, length, open->name_offset + prefix, "SegmentList", 11)) {
                            list_depth = depth;
                            list_prefix_offset = open->name_offset;
                            list_prefix_bytes = prefix;
                        } else if (timeline_depth == 0) {
                            const int32_t timeline_prefix = open->name_length - 15;
                            if ((timeline_prefix == 0 || (sparse_lists != sparse_short_lists &&
                                 timeline_prefix >= 2 && source[open->name_offset + timeline_prefix - 1] == ':')) &&
                                markup_at(source, length, open->name_offset + timeline_prefix, "SegmentTimeline", 15)) {
                                timeline_depth = depth;
                                timeline_prefix_offset = open->name_offset;
                                timeline_prefix_bytes = timeline_prefix;
                            }
                        }
                    }
                    continue;
                }

                if (cursor == XML_CAPACITY && progress) {
                    progress->offset = start;
                    progress->written = complete;
                }

                return cursor;
            }
        }

        if (cursor < 0) {
            return cursor;
        }

        if (written == capacity) {
            if (progress) {
                progress->offset = start;
                progress->written = written;
            }

            return XML_CAPACITY;
        }

        write_token(&output[written++], kind, start, cursor, name, name_length);
    }

    return written;
}

// Keep the ordinary lexer specialized without sparse state or checks.
#if defined(__x86_64__)
[[gnu::aligned(64)]]
#endif
__attribute__((noinline))
static int32_t scan_xml(const uint8_t *source, int32_t length, mpd_xml_token *output, int32_t capacity,
    uint32_t resume, mpd_xml_progress *progress, bool document)
{
    return scan_xml_impl(source, length, output, capacity, resume, progress, document, false, false, NULL, 0);
}

int32_t mpd_validate_dash_nesting_utf8(const uint8_t *source, int32_t length,
    const mpd_xml_token *tokens, int32_t count, mpd_xml_name *stack, int32_t max_depth)
{
    if (!source || length <= 0 || !tokens || count <= 0 || !stack || max_depth <= 0)
        return XML_INVALID;

    dash_xml_nesting state = {.stack = stack, .max_depth = max_depth};
    for (int32_t i = 0; i < count; ++i) {
        const mpd_xml_token *token = tokens + i;
        if (!dash_xml_token_fits(length, token))
            return XML_INVALID;
        int32_t status = dash_xml_check_nesting(source, length, token, &state, false);
        if (status < 0)
            return status;
    }

    return dash_xml_closed_root(&state) ? 0 : XML_INVALID;
}

int32_t mpd_scan_dash_xml_utf8_resume(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity, int32_t resume, mpd_xml_progress *progress)
{
    return scan_xml(source, length, output, capacity, (uint32_t)resume, progress, false);
}

int32_t mpd_scan_dash_xml_document_utf8(const uint8_t *source, int32_t length, mpd_xml_token *output, int32_t capacity)
{
    return scan_xml(source, length, output, capacity, 0, NULL, true);
}

int32_t mpd_scan_dash_xml_sparse_document_utf8(const uint8_t *source, int32_t length, mpd_xml_token *output,
    int32_t capacity)
{
    return scan_xml_impl(source, length, output, capacity, 0, NULL, true, true, sparse_short_lists, NULL, 0);
}

int32_t dash_scan_buffered_sparse_document(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity)
{
    return scan_xml_impl(source, length, output, capacity, 0, NULL, true, true, sparse_buffered_lists, NULL, 0);
}

int32_t dash_scan_valid_buffered_document(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity, bool sparse)
{
    const uint32_t validated = UINT32_C(0x80000000);
    if (sparse)
        return scan_xml_impl(source, length, output, capacity, validated, NULL, true, true,
            sparse_buffered_lists, NULL, 0);
    return scan_xml(source, length, output, capacity, validated, NULL, true);
}

int32_t dash_scan_sparse_timeline_document(const uint8_t *source, int32_t length, mpd_xml_token *output,
    int32_t capacity, const dash_xml_projection *projection, bool characters_valid)
{
    const uint32_t resume = characters_valid ? UINT32_C(0x80000000) : 0;
    return scan_xml_impl(source, length, output, capacity, resume, NULL, true, true, false,
        projection->repeat_records, projection->repeat_count);
}

bool mpd_dash_validate_xml_chars(const uint8_t *source, int32_t length)
{
    return validate_chars(source, length) != 0;
}
