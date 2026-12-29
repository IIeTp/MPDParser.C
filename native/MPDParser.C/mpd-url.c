#include "mpd-url-internal.h"
#include "mpd-bytes.h"
#include "mpd-utf8.h"

#include <stddef.h>

typedef mpd_url_span url_span;
typedef mpd_url_parts url_parts;

typedef struct {
    url_span prefix, tail;
} url_path;

typedef struct {
    size_t first_escape, last_dot_end;
} url_path_scan;

typedef struct {
    url_parts parts;
    url_path path;
    url_span origin;
    size_t host_start, host_end;
    unsigned directory_features;
} url_plan;

static const uint8_t empty[] = "";
static const uint8_t slash[] = "/";
static const uint8_t http[] = "http";
static const uint8_t https[] = "https";

static bool ascii_alpha(unsigned ch)
{
    return (ch | 32u) - 'a' <= 'z' - 'a';
}

static bool ascii_digit(unsigned ch)
{
    return ch - '0' <= 9;
}

static uint8_t ascii_lower(uint8_t ch)
{
    return ch - (unsigned)'A' <= 'Z' - 'A' ? (uint8_t)(ch | 32u) : ch;
}

static bool ascii_equal(url_span text, const char *literal, size_t length)
{
    return text.length == length && mpd_match_ascii_prefix(text.bytes, text.length, literal, length, true);
}

[[gnu::noinline]] static url_span trim_space(url_span text)
{
    const uint8_t *end = text.bytes + text.length;
    mpd_trim_utf8(&text.bytes, &end);
    text.length = (size_t)(end - text.bytes);
    return text;
}

static inline url_span trim(url_span text)
{
    // ASCII bytes above space cannot be whitespace.
    if (text.length == 0 ||
        (text.bytes[0] - (unsigned)'!' < 0x80u - '!' &&
            text.bytes[text.length - 1] - (unsigned)'!' < 0x80u - '!'))
        return text;
    return trim_space(text);
}

static size_t scheme_length(url_span text)
{
    const uint8_t *bytes = text.bytes;
    const size_t size = text.length;
    mpd_profile_work("scheme.input", size);
    if (size < 2 || !ascii_alpha(bytes[0])) {
        mpd_profile_work(size < 2 ? "scheme.short" : "scheme.initial", size);
        return 0;
    }
    size_t end = 1;
    while (end < size && (ascii_alpha(bytes[end]) || ascii_digit(bytes[end]) ||
                          bytes[end] == '+' || bytes[end] == '-' || bytes[end] == '.'))
        ++end;
#if defined(MPD_CORPUS_WORK)
    const url_span name = {bytes, end};
    mpd_profile_work(end == size ? "scheme.end" : bytes[end] != ':' ? "scheme.stop" :
        ascii_equal(name, "https", 5) ? "scheme.https" : ascii_equal(name, "http", 4) ? "scheme.http" :
        "scheme.other", end);
    mpd_profile_work("scheme.remaining", size - end);
#endif
    return end < size && bytes[end] == ':' ? end : 0;
}

bool mpd_url_has_scheme(mpd_url_span text)
{
    return scheme_length(text) != 0;
}

#if defined(__SSE2__)
// Examine complete blocks only. The caller handles the scalar tail and marker kind.
__attribute__((noinline))
const uint8_t *mpd_url_first_path_marker_block(const uint8_t *start, const uint8_t *end)
{
#if defined(MPD_CORPUS_WORK)
    const uint8_t *begin = start;
    mpd_profile_work("marker.input", end - start);
#endif
    const __m128i query = _mm_set1_epi8('?'), fragment = _mm_set1_epi8('#');
    const __m128i slash_bytes = _mm_set1_epi8('/'), colon = _mm_set1_epi8(':'), escape = _mm_set1_epi8('%');
    for (; end - start >= 16; start += 16) {
        mpd_profile_work("marker.block", 16);
        const __m128i bytes = _mm_loadu_si128((const __m128i_u *)start);
        const __m128i endings = _mm_or_si128(_mm_cmpeq_epi8(bytes, query), _mm_cmpeq_epi8(bytes, fragment));
        const __m128i separators = _mm_or_si128(_mm_cmpeq_epi8(bytes, slash_bytes), _mm_cmpeq_epi8(bytes, colon));
        const __m128i markers = _mm_or_si128(_mm_or_si128(endings, separators), _mm_cmpeq_epi8(bytes, escape));
        const unsigned mask = (unsigned)_mm_movemask_epi8(markers);
        if (mask != 0) {
#if defined(MPD_CORPUS_WORK)
            const uint8_t *p = start + __builtin_ctz(mask);
            mpd_profile_work(start == begin ? "marker.first" : "marker.later", p - start);
            mpd_profile_work(*p == '?' ? "marker.query" : *p == '#' ? "marker.fragment" :
                *p == '/' ? "marker.slash" : *p == ':' ? "marker.colon" : "marker.escape", end - p);
#endif
            return start + __builtin_ctz(mask);
        }
    }
    mpd_profile_work("marker.tail", end - start);
    return start;
}
#endif

static inline bool scan_path_marker(const uint8_t *start, const uint8_t *marker,
    const uint8_t *end, url_path_scan *scan)
{
    const uint8_t ch = *marker;
    if (ch == '?' || ch == '#')
        return true;
    if (ch == '%' && scan->first_escape == (size_t)(end - start))
        scan->first_escape = (size_t)(marker - start);

    if (marker == start || marker[-1] == '/') {
        const uint8_t *next = marker;
        for (int dots = 0; dots < 2; ++dots) {
            if (*next == '.')
                ++next;
            else if (mpd_uri_escaped_byte(next, (size_t)(end - next)) == '.')
                next += 3;
            else
                break;
            if (next == end || *next == '/' || *next == '?' || *next == '#') {
                scan->last_dot_end = (size_t)(next - start);
                break;
            }
        }
    }
    return false;
}

static const uint8_t *scan_path_end(const uint8_t *start, const uint8_t *end, url_path_scan *scan)
{
    *scan = (url_path_scan){.first_escape = (size_t)(end - start)};
    const uint8_t *text = start;
#if defined(__SSE2__)
    const __m128i query = _mm_set1_epi8('?'), fragment = _mm_set1_epi8('#');
    const __m128i escape = _mm_set1_epi8('%'), dot = _mm_set1_epi8('.');
    for (; end - text >= 16; text += 16) {
        const __m128i bytes = _mm_loadu_si128((const __m128i_u *)text);
        const __m128i ends = _mm_or_si128(_mm_cmpeq_epi8(bytes, query), _mm_cmpeq_epi8(bytes, fragment));
        const __m128i features = _mm_or_si128(_mm_cmpeq_epi8(bytes, escape), _mm_cmpeq_epi8(bytes, dot));
        unsigned markers = (unsigned)_mm_movemask_epi8(_mm_or_si128(ends, features));
        while (markers != 0) {
            const uint8_t *marker = text + __builtin_ctz(markers);
            if (scan_path_marker(start, marker, end, scan))
                return marker;
            markers &= markers - 1;
        }
    }
#endif
    for (; text < end; ++text) {
        if ((*text == '?' || *text == '#' || *text == '%' || *text == '.') &&
            scan_path_marker(start, text, end, scan))
            break;
    }
    return text;
}

static inline void set_path_parts(url_parts *result, const uint8_t *path, const uint8_t *path_end,
    const uint8_t *end)
{
    result->path = (url_span){path, (size_t)(path_end - path)};
    // Resolution keeps a reference's query and fragment together verbatim.
    if (path_end < end) {
        const url_span suffix = {path_end, (size_t)(end - path_end)};
        if (*path_end == '?')
            result->query = suffix;
        else
            result->fragment = suffix;
    }
}

static url_parts split_url(url_span text, size_t scheme, url_path_scan *scan)
{
    const uint8_t *bytes = text.bytes;
    const size_t size = text.length;
    url_parts result = {.scheme = {scheme ? bytes : NULL, scheme}};
    size_t start = scheme ? scheme + 1 : 0;

    if (size - start >= 2 && bytes[start] == '/' && bytes[start + 1] == '/') {
        start += 2;
        size_t end = start;
        while (end < size && bytes[end] != '/' && bytes[end] != '?' && bytes[end] != '#')
            ++end;
        result.has_authority = true;
        result.authority = (url_span){bytes + start, end - start};
        start = end;
    }

    const uint8_t *path_end = scan && size - start >= 128 ? scan_path_end(bytes + start, bytes + size, scan) :
        mpd_find_either_byte(bytes + start, bytes + size, '?', '#');
    if (scan && bytes + start == path_end)
        scan->first_escape = SIZE_MAX;
    set_path_parts(&result, bytes + start, path_end, bytes + size);
    return result;
}

static bool is_url_base(url_parts base)
{
    if (base.scheme.length == 0)
        return false;
    if (ascii_equal(base.scheme, "http", 4) || ascii_equal(base.scheme, "https", 5))
        return base.has_authority && base.authority.length != 0;
    return base.has_authority || (base.path.length != 0 && base.path.bytes[0] == '/');
}

static size_t directory_length(url_span path)
{
    size_t length = path.length;
    while (length > 0 && path.bytes[length - 1] != '/')
        --length;
    return length;
}

static size_t port_number(url_span port)
{
    if (port.length == 0)
        return 0;
    size_t value = 0;
    for (size_t i = 0; i < port.length; ++i) {
        const unsigned ch = port.bytes[i];
        if (!ascii_digit(ch) || value > 6553)
            return 0;
        value = value * 10 + ch - '0';
    }
    return value;
}

static void plan_authority(url_span scheme, url_span *authority_span, size_t *host_start, size_t *host_end)
{
    url_span authority = *authority_span;
    size_t host = 0;
    for (size_t i = 0; i < authority.length; ++i) {
        if (authority.bytes[i] == '@')
            host = i + 1;
    }
    size_t end = host;
    if (end < authority.length && authority.bytes[end] == '[') {
        ++end;
        while (end < authority.length && authority.bytes[end] != ']')
            ++end;
        if (end < authority.length)
            ++end;
    } else {
        while (end < authority.length && authority.bytes[end] != ':')
            ++end;
    }
    if (end < authority.length && authority.bytes[end] == ':') {
        size_t port = port_number((url_span){authority.bytes + end + 1, authority.length - end - 1});
        if ((port == 80 && ascii_equal(scheme, "http", 4)) ||
            (port == 443 && ascii_equal(scheme, "https", 5)))
            authority_span->length = end;
    }
    *host_start = host;
    *host_end = end;
}

// URI display paths decode unreserved ASCII, spaces and valid escaped UTF-8.
// Encoded separators stay encoded, even when normalizing dot segments.
static size_t decode_path_escape(const uint8_t *source, size_t length, uint8_t bytes[4], size_t *written)
{
    uint32_t scalar;
    const int width = mpd_uri_escaped_utf8(source, length, bytes, &scalar);
    if (width == 0 || (width == 1 ? scalar != ' ' && !mpd_uri_unreserved(scalar) : scalar < 0xa0))
        return 0;
    *written = (size_t)width;
    return *written * 3;
}

static size_t path_segment(url_span segment, uint8_t *output)
{
    size_t written = 0;
    for (size_t i = 0; i < segment.length;) {
        const uint8_t *source = segment.bytes + i;
        if (*source != '%') {
            const uint8_t *next = mpd_find_either_byte(source, segment.bytes + segment.length, '%', '%');
            const size_t count = (size_t)(next - source);
            if (output)
                __builtin_memcpy(output + written, source, count);
            written += count;
            i += count;
            continue;
        }
        uint8_t bytes[4];
        size_t count = 0;
        const size_t consumed = decode_path_escape(source, segment.length - i, bytes, &count);
        if (consumed != 0) {
            if (output)
                __builtin_memcpy(output + written, bytes, count);
            written += count;
            i += consumed;
            continue;
        }
        if (output)
            output[written] = '%';
        ++written;
        ++i;
    }
    return written;
}

// A path feature scan has already identified the literal prefix.
static size_t path_segment_from_escape(url_span segment, size_t first_escape, uint8_t *output)
{
    if (output && first_escape != 0)
        __builtin_memcpy(output, segment.bytes, first_escape);
    const url_span suffix = {segment.bytes + first_escape, segment.length - first_escape};
    return first_escape + path_segment(suffix, output ? output + first_escape : NULL);
}

static int dot_count(url_span segment)
{
    int dots = 0;
    if (segment.length > 6)
        return 0;
    for (size_t i = 0; i < segment.length;) {
        if (segment.bytes[i] == '.')
            ++i;
        else if (mpd_uri_escaped_byte(segment.bytes + i, segment.length - i) == '.')
            i += 3;
        else
            return 0;
        if (++dots > 2)
            return 0;
    }
    return dots;
}

enum { PATH_ESCAPES = 1u, PATH_DOTS = 2u };

#if defined(__SSE2__)
static inline __m128i path_delimiters(const uint8_t *text, __m128i slash_bytes, __m128i escape_bytes)
{
    const __m128i bytes = _mm_loadu_si128((const __m128i_u *)text);
    return _mm_or_si128(_mm_cmpeq_epi8(bytes, slash_bytes), _mm_cmpeq_epi8(bytes, escape_bytes));
}
#endif

static unsigned path_features(url_span path, size_t *first_escape)
{
    size_t segment = 0;
    size_t escape = path.length;
    unsigned features = 0;
    size_t i = 0;
#if defined(__SSE2__)
    if (path.length >= 32) {
        const __m128i slash_bytes = _mm_set1_epi8('/');
        const __m128i escape_bytes = _mm_set1_epi8('%');
        for (; path.length - i >= 16; i += 16) {
            // Skip long literal segments with one mask and branch per 64 bytes.
            if (!(features & PATH_ESCAPES)) {
                for (; path.length - i >= 64; i += 64) {
                    const uint8_t *text = path.bytes + i;
                    const __m128i low = _mm_or_si128(path_delimiters(text, slash_bytes, escape_bytes),
                        path_delimiters(text + 16, slash_bytes, escape_bytes));
                    const __m128i high = _mm_or_si128(path_delimiters(text + 32, slash_bytes, escape_bytes),
                        path_delimiters(text + 48, slash_bytes, escape_bytes));
                    if (_mm_movemask_epi8(_mm_or_si128(low, high)))
                        break;
                }
                if (path.length - i < 16)
                    break;
            }
            const __m128i bytes = _mm_loadu_si128((const __m128i_u *)(path.bytes + i));
            if (!(features & PATH_ESCAPES)) {
                const unsigned escapes = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, escape_bytes));
                if (escapes) {
                    escape = i + (size_t)__builtin_ctz(escapes);
                    features |= PATH_ESCAPES;
                    if (features & PATH_DOTS)
                        goto complete;
                }
            }

            unsigned separators = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, slash_bytes));
            while (separators) {
                const size_t position = i + (size_t)__builtin_ctz(separators);
                if (dot_count((url_span){path.bytes + segment, position - segment}) != 0) {
                    features |= PATH_DOTS;
                    if (features & PATH_ESCAPES)
                        goto complete;
                }
                segment = position + 1;
                separators &= separators - 1;
            }
        }
    }
#endif
    for (; i < path.length; ++i) {
        const uint8_t ch = path.bytes[i];
        if (ch == '%') {
            if (!(features & PATH_ESCAPES)) {
                escape = i;
                features |= PATH_ESCAPES;
                if (features & PATH_DOTS)
                    goto complete;
            }
        } else if (ch == '/') {
            if (dot_count((url_span){path.bytes + segment, i - segment}) != 0) {
                features |= PATH_DOTS;
                if (features & PATH_ESCAPES)
                    goto complete;
            }
            segment = i + 1;
        }
    }
    if (path.length != 0 && dot_count((url_span){path.bytes + segment, path.length - segment}) != 0)
        features |= PATH_DOTS;
complete:
    if (first_escape)
        *first_escape = escape;
    return features;
}

/* A relative reference can consume clean base directories before we scan its
   tail. Keep an empty directory and clamp traversal at the root. */
static void trim_relative_dots(url_path *path)
{
    while (path->tail.length != 0 && path->tail.bytes[0] == '.') {
        size_t dots = 1u + (path->tail.length > 1 && path->tail.bytes[1] == '.');
        if (dots < path->tail.length && path->tail.bytes[dots] != '/')
            return;
        if (dots == 2 && path->prefix.length > 1) {
            --path->prefix.length;
            path->prefix.length = directory_length(path->prefix);
        }
        size_t consumed = dots + (dots < path->tail.length);
        path->tail.bytes += consumed;
        path->tail.length -= consumed;
    }
}

static bool is_lowercase(url_span text)
{
    for (size_t i = 0; i < text.length; ++i) {
        if (ascii_lower(text.bytes[i]) != text.bytes[i])
            return false;
    }
    return true;
}

void mpd_url_prepare_base(mpd_url_base *result, const uint8_t *bytes, size_t length)
{
    const url_span raw = {bytes ? bytes : empty, length};
    const url_span text = trim(raw);
    *result = (mpd_url_base){.raw = raw, .parts = split_url(text, scheme_length(text), NULL)};
    url_parts *parts = &result->parts;
    if (parts->query.length != 0) {
        // A fragment-only reference can inherit this query without the base fragment.
        const uint8_t *end = parts->query.bytes + parts->query.length;
        const uint8_t *fragment = mpd_find_either_byte(parts->query.bytes + 1, end, '#', '#');
        if (fragment != end) {
            parts->fragment = (url_span){fragment, (size_t)(end - fragment)};
            parts->query.length = (size_t)(fragment - parts->query.bytes);
        }
    }
    result->usable = is_url_base(*parts);
    if (!result->usable)
        return;

    size_t directory_size = directory_length(parts->path);
    result->directory = directory_size != 0 ? (url_span){parts->path.bytes, directory_size} : (url_span){slash, 1};
    result->directory_features = path_features(result->directory, NULL);
    if (parts->has_authority)
        plan_authority(parts->scheme, &parts->authority, &result->host_start, &result->host_end);

    // The normalized origin can borrow the raw origin when its scheme and
    // host already have the desired case. The span ends before a default port.
    if (is_lowercase(parts->scheme) && (!parts->has_authority ||
        is_lowercase((url_span){parts->authority.bytes + result->host_start, result->host_end - result->host_start}))) {
        size_t origin_size = parts->scheme.length + 1u + (parts->has_authority ? 2u + parts->authority.length : 0u);
        result->origin = (url_span){parts->scheme.bytes, origin_size};
    }
}

static uint8_t path_at(url_path path, size_t offset)
{
    return offset < path.prefix.length ? path.prefix.bytes[offset] :
        path.tail.bytes[offset - path.prefix.length];
}

// A merged prefix ends at a slash, so a traversal segment is always contiguous.
static url_span segment_at(url_path path, size_t start, size_t end)
{
    if (start < path.prefix.length)
        return (url_span){path.prefix.bytes + start, end - start};
    return (url_span){path.tail.bytes + (start - path.prefix.length), end - start};
}

// Walk from the end so a discarded parent needs only a counter, even in measure
// mode. Every segment is visited once and surviving segments retain empty slots.
static size_t normalized_path(url_path path, bool escapes, uint8_t *output, size_t length)
{
    const size_t size = path.prefix.length + path.tail.length;
    if (size == 0)
        return 0;
    const bool rooted = path_at(path, 0) == '/';
    size_t written = 0;
    size_t debt = 0;
    bool kept = false;
    size_t end = size;
    for (;;) {
        size_t start = end;
        while (start > (size_t)rooted && path_at(path, start - 1) != '/')
            --start;
        url_span segment = segment_at(path, start, end);
        int dots = dot_count(segment);
        if (dots != 0) {
            if (end == size)
                kept = true; // A terminal slash survives a final dot or parent segment.
            if (dots == 2)
                ++debt;
        } else if (debt != 0) {
            --debt;
        } else {
            if (kept) {
                ++written;
                if (output)
                    output[length - written] = '/';
            }
            size_t count = escapes ? path_segment(segment, NULL) : segment.length;
            written += count;
            if (output && count != 0) {
                uint8_t *destination = output + length - written;
                if (escapes)
                    path_segment(segment, destination);
                else
                    __builtin_memcpy(destination, segment.bytes, count);
            }
            kept = true;
        }
        if (start == (size_t)rooted)
            break;
        end = start - 1;
    }
    if (rooted) {
        ++written;
        if (output)
            output[0] = '/';
    }
    return written;
}

static uint8_t *write_span(uint8_t *output, url_span value)
{
    if (value.length != 0)
        __builtin_memcpy(output, value.bytes, value.length);
    return output + value.length;
}

static int32_t write_literal(url_span prefix, bool join, url_span tail, uint8_t *out, int32_t cap)
{
    const size_t length = prefix.length + (size_t)join + tail.length;
    if (length > INT32_MAX)
        return MPD_URL_INVALID;
    if (!out)
        return (int32_t)length;
    if (length > (size_t)cap)
        return MPD_URL_CAPACITY;
    out = write_span(out, prefix);
    if (join)
        *out++ = '/';
    write_span(out, tail);
    return (int32_t)length;
}

static int32_t write_plan(url_plan plan, url_path_scan scan, uint8_t *out, int32_t cap)
{
    const unsigned prefix_features = plan.directory_features;
    const size_t tail_length = plan.path.tail.length;
    if (!(prefix_features & PATH_DOTS) && plan.path.prefix.length != 0 && plan.path.prefix.bytes[0] == '/')
        trim_relative_dots(&plan.path);
    size_t first_escape;
    unsigned tail_features;
    if (scan.first_escape == SIZE_MAX) {
        tail_features = path_features(plan.path.tail, &first_escape);
    } else {
        // Only literal dot segments and their slashes can be removed here.
        const size_t removed = tail_length - plan.path.tail.length;
        first_escape = scan.first_escape - removed;
        tail_features = (scan.first_escape < tail_length ? PATH_ESCAPES : 0) |
            (scan.last_dot_end > removed ? PATH_DOTS : 0);
    }
    const unsigned features = prefix_features | tail_features;
    const bool dots = (features & PATH_DOTS) != 0;
    const bool escapes = (features & PATH_ESCAPES) != 0;
    const size_t fixed_length = plan.parts.scheme.length + (plan.parts.scheme.length != 0) +
        plan.parts.has_authority * 2 + plan.parts.authority.length +
        plan.parts.query.length + plan.parts.fragment.length;
    // Escaping can only shrink these spans. If the undecoded length fits,
    // the write itself can determine the exact decoded length.
    const bool write_once = out && escapes && !dots &&
        fixed_length + plan.path.prefix.length + plan.path.tail.length <= (size_t)cap;
    const size_t path_length = write_once ? 0 : dots ? normalized_path(plan.path, escapes, NULL, 0) :
        ((prefix_features & PATH_ESCAPES) ? path_segment(plan.path.prefix, NULL) : plan.path.prefix.length) +
        ((tail_features & PATH_ESCAPES) ?
            path_segment_from_escape(plan.path.tail, first_escape, NULL) : plan.path.tail.length);
    size_t needed = fixed_length + path_length;
    if (needed > INT32_MAX)
        return MPD_URL_INVALID;
    if (!out)
        return (int32_t)needed;
    if (needed > (size_t)cap)
        return MPD_URL_CAPACITY;

    if (plan.origin.length != 0) {
        out = write_span(out, plan.origin);
    } else {
        for (size_t i = 0; i < plan.parts.scheme.length; ++i)
            *out++ = ascii_lower(plan.parts.scheme.bytes[i]);
        if (plan.parts.scheme.length != 0)
            *out++ = ':';
        if (plan.parts.has_authority) {
            *out++ = '/';
            *out++ = '/';
            for (size_t i = 0; i < plan.parts.authority.length; ++i) {
                uint8_t ch = plan.parts.authority.bytes[i];
                *out++ = i >= plan.host_start && i < plan.host_end ? ascii_lower(ch) : ch;
            }
        }
    }
    if (dots) {
        normalized_path(plan.path, escapes, out, path_length);
        out += path_length;
    } else {
        uint8_t *path_start = out;
        out = prefix_features & PATH_ESCAPES ? out + path_segment(plan.path.prefix, out) :
            write_span(out, plan.path.prefix);
        out = tail_features & PATH_ESCAPES ?
            out + path_segment_from_escape(plan.path.tail, first_escape, out) : write_span(out, plan.path.tail);
        if (write_once)
            needed += (size_t)(out - path_start);
    }
    out = write_span(out, plan.parts.query);
    write_span(out, plan.parts.fragment);
    return (int32_t)needed;
}

static bool valid_reference(const uint8_t *reference, int32_t reference_length, int32_t mode,
                            const uint8_t *output, int32_t capacity)
{
    return reference_length >= 0 && capacity >= 0 &&
        (reference || reference_length == 0) && (output || capacity == 0) &&
        (mode == MPD_URL_DASH || mode == MPD_URL_HLS);
}

bool mpd_url_relative_path_unchanged(mpd_url_span text)
{
    if (!text.length || text.bytes[0] == '/' || scheme_length(text))
        return false;
    url_path_scan scan = {.first_escape = SIZE_MAX};
    const url_parts parts = split_url(text, 0, &scan);
    return parts.path.length && scan.first_escape != SIZE_MAX &&
        scan.first_escape >= parts.path.length && !scan.last_dot_end;
}

bool mpd_url_absolute_query_unchanged(mpd_url_span prefix)
{
    const size_t scheme = scheme_length(prefix);
    const url_span scheme_bytes = {prefix.bytes, scheme};
    if ((!ascii_equal(scheme_bytes, "https", 5) && !ascii_equal(scheme_bytes, "http", 4)) ||
        !is_lowercase(scheme_bytes))
        return false;
    url_path_scan scan = {.first_escape = SIZE_MAX};
    url_parts parts = split_url(prefix, scheme, &scan);
    if (!parts.has_authority || !parts.authority.length || !parts.path.length || !parts.query.length ||
        scan.first_escape == SIZE_MAX || scan.first_escape < parts.path.length || scan.last_dot_end)
        return false;

    const size_t authority_bytes = parts.authority.length;
    size_t host_start, host_end;
    plan_authority(parts.scheme, &parts.authority, &host_start, &host_end);
    return parts.authority.length == authority_bytes &&
        is_lowercase((url_span){parts.authority.bytes + host_start, host_end - host_start});
}

static int32_t resolve(const mpd_url_base *base, url_span raw_base, const uint8_t *reference,
                       int32_t reference_length, int32_t mode, uint8_t *output, int32_t capacity)
{
    url_span raw_ref = {reference ? reference : empty, (size_t)reference_length};
    url_span text = trim(raw_ref);
    url_span blank = {empty, 0};
    if (text.length == 0 && mode == MPD_URL_DASH)
        return write_literal(blank, false, raw_base, output, capacity);

    const size_t scheme = scheme_length(text);
    if (scheme != 0 && mode == MPD_URL_HLS)
        return write_literal(blank, false, text, output, capacity);

    mpd_url_base parsed;
    if (scheme == 0) {
        if (!base) {
            mpd_url_prepare_base(&parsed, raw_base.bytes, raw_base.length);
            base = &parsed;
        }
        if (!base->usable) {
            if (mode == MPD_URL_HLS)
                return write_literal(blank, false, raw_ref, output, capacity);
            // Only a network-path reference needs parsing without a usable base.
            if (text.length < 2 || text.bytes[0] != '/' || text.bytes[1] != '/') {
                if (raw_base.length == 0)
                    return write_literal(blank, false, text, output, capacity);
                while (raw_base.length != 0 && raw_base.bytes[raw_base.length - 1] == '/')
                    --raw_base.length;
                if (text.bytes[0] == '/') {
                    ++text.bytes;
                    --text.length;
                }
                return write_literal(raw_base, true, text, output, capacity);
            }
        }
    }

    url_path_scan scan = {.first_escape = SIZE_MAX};
    url_parts ref = split_url(text, scheme, &scan);
    if (scheme != 0 && !ref.has_authority && (ref.path.length == 0 || ref.path.bytes[0] != '/'))
        return write_literal(blank, false, text, output, capacity);
    if (mode == MPD_URL_DASH && ref.has_authority) {
        if (ascii_equal(ref.scheme, "httpss", 6))
            ref.scheme = (url_span){https, sizeof https - 1};
        else if (ascii_equal(ref.scheme, "htts", 4))
            ref.scheme = (url_span){http, sizeof http - 1};
    }

    url_plan plan = {.parts = ref, .path = {blank, ref.path}};
    bool inherited_authority = false;
    if (scheme == 0) {
        if (ref.has_authority) {
            plan.parts.scheme = base->usable ? base->parts.scheme : (url_span){https, sizeof https - 1};
        } else {
            inherited_authority = true;
            plan.parts.scheme = base->parts.scheme;
            plan.parts.has_authority = base->parts.has_authority;
            plan.parts.authority = base->parts.authority;
            plan.host_start = base->host_start;
            plan.host_end = base->host_end;
            plan.origin = base->origin;
            if (ref.path.length == 0) {
                plan.path.tail = base->parts.path;
                if (ref.query.length == 0)
                    plan.parts.query = base->parts.query;
            } else if (ref.path.bytes[0] != '/') {
                plan.path.prefix = base->directory;
                plan.directory_features = base->directory_features;
            }
        }
    }

    if (plan.parts.has_authority && plan.path.prefix.length == 0 && plan.path.tail.length == 0)
        plan.path.tail = (url_span){slash, 1};
    if (plan.parts.has_authority && !inherited_authority)
        plan_authority(plan.parts.scheme, &plan.parts.authority, &plan.host_start, &plan.host_end);
    return write_plan(plan, scan, output, capacity);
}


[[clang::always_inline]] static inline int32_t write_escaped_tail(url_span prefix, url_span path,
    size_t first_escape, const uint8_t *end, uint8_t *out, int32_t cap)
{
    const uint8_t *suffix = path.bytes + path.length;
    const url_span remainder = {suffix, (size_t)(end - suffix)};
    // Decoding shrinks the reference. Measure first only when the undecoded tail cannot fit.
    if (!out || prefix.length + (size_t)(end - path.bytes) > (size_t)cap) {
        const size_t needed = prefix.length + path_segment_from_escape(path, first_escape, NULL) + remainder.length;
        if (needed > INT32_MAX)
            return MPD_URL_INVALID;
        if (!out)
            return (int32_t)needed;
        if (needed > (size_t)cap)
            return MPD_URL_CAPACITY;
    }
    uint8_t *tail = write_span(out, prefix);
    const size_t written = path_segment_from_escape(path, first_escape, tail);
    write_span(tail + written, remainder);
    return (int32_t)(prefix.length + written + remainder.length);
}

__attribute__((noinline))
static const uint8_t *relative_path_end(const uint8_t *after_marker, const uint8_t *end)
{
    return mpd_find_either_byte(after_marker, end, '?', '#');
}

mpd_url_span mpd_url_shared_directory(const mpd_url_base *base)
{
    if (!base->usable || base->origin.length == 0 || base->directory_features != 0 ||
        base->origin.bytes + base->origin.length != base->directory.bytes)
        return (url_span){0};
    return (url_span){base->origin.bytes, base->origin.length + base->directory.length};
}

[[clang::always_inline]] static inline int32_t resolve_from_base_shared(const mpd_url_base *base, url_span shared,
    const uint8_t *reference, int32_t reference_length, uint8_t *output, int32_t capacity,
    bool keep_shared, bool *uses_shared)
{
    if (!valid_reference(reference, reference_length, MPD_URL_HLS, output, capacity)) {
        *uses_shared = false;
        return MPD_URL_INVALID;
    }

    if (shared.length != 0) {
        const url_span blank = {empty, 0};
        const url_span prefix = keep_shared ? shared : blank;
        url_span text = trim((url_span){reference ? reference : empty, (size_t)reference_length});
        const uint8_t *rejected_at = NULL;
        const url_span flat = mpd_url_flat_relative_tail_scan(text, &rejected_at);
        if (flat.bytes) {
            *uses_shared = true;
            return write_literal(prefix, false, flat, output, capacity);
        }
        // A path delimiter before any colon rules out a scheme.
        if (rejected_at && *rejected_at == ':' && scheme_length(text) != 0) {
            const bool matches = text.length >= shared.length &&
                mpd_matching_prefix(text.bytes, shared.bytes, shared.length) == shared.length;
            *uses_shared = matches;
            if (matches && !keep_shared) {
                text.bytes += shared.length;
                text.length -= shared.length;
            }
            return write_literal(blank, false, text, output, capacity);
        }
        const uint8_t *end = text.bytes + text.length;
        url_span relative;
        if (rejected_at && rejected_at != text.bytes) {
            // An interior first marker proves the path is relative and nonempty.
            const uint8_t *path_end = relative_path_end(rejected_at + 1, end);
            relative = (url_span){text.bytes, (size_t)(path_end - text.bytes)};
        } else {
            const url_parts parts = split_url(text, 0, NULL);
            relative = parts.path;
            if (parts.has_authority || relative.length == 0 || relative.bytes[0] == '/')
                goto full_resolution;
        }

        url_path path = {base->directory, relative};
        trim_relative_dots(&path);
        url_span unchecked = path.tail;
        // The flat scan stopped at this slash before any query, fragment or
        // escape. Trimming changes only the start, and three retained bytes
        // in the component rule out a dot segment.
        if (rejected_at && *rejected_at == '/' && rejected_at - unchecked.bytes >= 3) {
            const size_t checked = (size_t)(rejected_at - unchecked.bytes) + 1;
            unchecked.bytes += checked;
            unchecked.length -= checked;
        }
        size_t first_escape;
        const unsigned features = path_features(unchecked, &first_escape);
        if (path.prefix.length == base->directory.length && !(features & PATH_DOTS)) {
            *uses_shared = true;
            if (features & PATH_ESCAPES)
                return write_escaped_tail(prefix, path.tail, (size_t)(unchecked.bytes - path.tail.bytes) + first_escape,
                    end, output, capacity);
            const url_span tail = {path.tail.bytes, (size_t)(end - path.tail.bytes)};
            return write_literal(prefix, false, tail, output, capacity);
        }
    }
full_resolution:
    *uses_shared = false;
    return resolve(base, base->raw, reference, reference_length, MPD_URL_HLS, output, capacity);
}

int32_t mpd_url_resolve_from_base_shared(const mpd_url_base *base, url_span shared, const uint8_t *reference,
    int32_t reference_length, uint8_t *output, int32_t capacity, bool *uses_shared)
{
    return resolve_from_base_shared(base, shared, reference, reference_length, output, capacity, false, uses_shared);
}

int32_t mpd_url_resolve_first_from_base_shared(const mpd_url_base *base, url_span shared, const uint8_t *reference,
    int32_t reference_length, uint8_t *output, int32_t capacity, bool *has_shared)
{
    return resolve_from_base_shared(base, shared, reference, reference_length, output, capacity, true, has_shared);
}

int32_t mpd_resolve_url_utf8(const uint8_t *base, int32_t base_length, const uint8_t *reference,
                             int32_t reference_length, int32_t mode, uint8_t *output, int32_t capacity)
{
    if (base_length < 0 || (!base && base_length != 0) ||
        !valid_reference(reference, reference_length, mode, output, capacity))
        return MPD_URL_INVALID;

    return resolve(NULL, (url_span){base ? base : empty, (size_t)base_length},
        reference, reference_length, mode, output, capacity);
}

static inline bool literal_dot_segment(const uint8_t *begin, const uint8_t *end)
{
    const ptrdiff_t length = end - begin;
    return (length == 1 || (length == 2 && begin[1] == '.')) && begin[0] == '.';
}

static url_span dash_literal_relative_tail(url_span text)
{
    enum { max_path_probe = 128 };
    if (text.length == 0 || text.bytes[0] == '/')
        return (url_span){0};
    const uint8_t *const start = text.bytes;
    const uint8_t *const end = start + text.length;
    // The full resolver already scans long paths in vector blocks. Limit the
    // scalar proof to short paths without penalizing a long query or fragment.
    if (end - start > max_path_probe &&
        mpd_find_either_byte(start, start + max_path_probe, '?', '#') == start + max_path_probe)
        return (url_span){0};
    const uint8_t *segment = start;
    const uint8_t *path_end = start;
    for (; path_end < end; ++path_end) {
        const uint8_t ch = *path_end;
        if (ch == '?' || ch == '#')
            break;
        if (ch == ':' || ch == '%')
            return (url_span){0};
        if (ch == '/') {
            if (literal_dot_segment(segment, path_end))
                return (url_span){0};
            segment = path_end + 1;
        }
    }
    if (path_end == start || literal_dot_segment(segment, path_end))
        return (url_span){0};
    return (url_span){start, (size_t)(end - start)};
}

int32_t mpd_url_resolve_from_base(const mpd_url_base *base, const uint8_t *reference, int32_t reference_length,
                                 int32_t mode, uint8_t *output, int32_t capacity)
{
    if (!base || !valid_reference(reference, reference_length, mode, output, capacity))
        return MPD_URL_INVALID;

    if (mode == MPD_URL_DASH && reference_length > 0) {
        const url_span directory = mpd_url_shared_directory(base);
        if (directory.length != 0) {
            const url_span text = trim((url_span){reference, (size_t)reference_length});
            url_path path = {base->directory, text};
            trim_relative_dots(&path);
            const url_span tail = dash_literal_relative_tail(path.tail);
            if (tail.bytes) {
                const url_span prefix = {directory.bytes,
                    directory.length - (base->directory.length - path.prefix.length)};
                return write_literal(prefix, false, tail, output, capacity);
            }
        }
    }
    return resolve(base, base->raw, reference, reference_length, mode, output, capacity);
}
