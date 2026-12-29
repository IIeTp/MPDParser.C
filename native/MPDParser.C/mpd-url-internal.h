#ifndef MPD_URL_INTERNAL_H
#define MPD_URL_INTERNAL_H

#include "mpd-url.h"
#include "mpd-utf8.h"

#include <stddef.h>

typedef struct {
    const uint8_t *bytes;
    size_t length;
} mpd_url_span;

typedef struct {
    mpd_url_span scheme, authority, path, query, fragment;
    bool has_authority;
} mpd_url_parts;

typedef struct {
    mpd_url_span raw, directory, origin;
    mpd_url_parts parts;
    size_t host_start, host_end;
    unsigned directory_features;
    bool usable;
} mpd_url_base;

// A prepared base borrows its bytes until all its resolutions have completed.
void mpd_url_prepare_base(mpd_url_base *result, const uint8_t *bytes, size_t length);
int32_t mpd_url_resolve_from_base(const mpd_url_base *base, const uint8_t *reference, int32_t reference_length,
                                 int32_t mode, uint8_t *output, int32_t capacity);

// A trimmed relative path can be borrowed when the normalizer would leave it unchanged.
bool mpd_url_relative_path_unchanged(mpd_url_span text);

// A literal prefix through '?' can be used without DASH path normalization.
bool mpd_url_absolute_query_unchanged(mpd_url_span prefix);

mpd_url_span mpd_url_shared_directory(const mpd_url_base *base);
// HLS keeps references with a scheme verbatim. The input is already trimmed.
bool mpd_url_has_scheme(mpd_url_span text);
int32_t mpd_url_resolve_from_base_shared(const mpd_url_base *base, mpd_url_span shared, const uint8_t *reference,
    int32_t reference_length, uint8_t *output, int32_t capacity, bool *uses_shared);
// The first complete URL may already contain the shared directory.
int32_t mpd_url_resolve_first_from_base_shared(const mpd_url_base *base, mpd_url_span shared, const uint8_t *reference,
    int32_t reference_length, uint8_t *output, int32_t capacity, bool *has_shared);

#if defined(__SSE2__)
const uint8_t *mpd_url_first_path_marker_block(const uint8_t *start, const uint8_t *end);
#endif

// A single path component with an optional leading "./" can keep the shared directory.
// The input is already trimmed and any query or fragment stays verbatim.
static inline mpd_url_span mpd_url_flat_relative_tail_scan(mpd_url_span text, const uint8_t **rejected_at)
{
    const uint8_t *start = text.bytes, *end = start + text.length;
    if (text.length > 2 && start[0] == '.' && start[1] == '/')
        start += 2;
    mpd_profile_work(end - start < 16 ? "flat.short" : end - start < 64 ? "flat.medium" : "flat.long", end - start);
    const uint8_t *path_end = start;
#if defined(__SSE2__)
    if (end - path_end >= 64)
        path_end = mpd_url_first_path_marker_block(path_end, end);
#endif
#if defined(MPD_CORPUS_WORK)
    const uint8_t *scalar_start = path_end;
    mpd_profile_work("flat.prefix", scalar_start - start);
#endif
    while (path_end < end) {
        const uint8_t c = *path_end;
        if (c == '?' || c == '#')
            break;
        if (c == '/' || c == ':' || c == '%') {
            mpd_profile_work(c == '/' ? "flat.slash" : c == ':' ? "flat.colon" : "flat.escape", path_end - start + 1);
            mpd_profile_work("flat.scalar", path_end - scalar_start + 1);
            mpd_profile_work("flat.unused", end - path_end - 1);
            mpd_profile_work("flat.reject", end - start);
            if (rejected_at)
                *rejected_at = path_end;
            return (mpd_url_span){0};
        }
        ++path_end;
    }
    mpd_profile_work(path_end == end ? "flat.end" : *path_end == '?' ? "flat.query" : "flat.fragment",
        path_end - start + (path_end != end));
    mpd_profile_work("flat.scalar", path_end - scalar_start + (path_end != end));
    mpd_profile_work("flat.unused", end - path_end - (path_end != end));
    const ptrdiff_t path_length = path_end - start;
    if (path_length == 0 || (start[0] == '.' &&
        (path_length == 1 || (path_length == 2 && start[1] == '.')))) {
        mpd_profile_work("flat.reject", end - start);
        return (mpd_url_span){0};
    }
    mpd_profile_work("flat.borrow", end - start);
    return (mpd_url_span){start, (size_t)(end - start)};
}

static inline mpd_url_span mpd_url_flat_relative_tail(mpd_url_span text)
{
    return mpd_url_flat_relative_tail_scan(text, NULL);
}

static inline bool mpd_uri_unreserved(unsigned c)
{
    return (c | 32u) - 'a' <= 'z' - 'a' || (c >= '0' && c <= '9') ||
        c == '-' || c == '.' || c == '_' || c == '~';
}

static inline int mpd_uri_escaped_byte(const uint8_t *value, size_t length)
{
    if (length < 3 || value[0] != '%')
        return -1;
    const int high = mpd_ascii_hex_value(value[1]);
    const int low = mpd_ascii_hex_value(value[2]);
    return high < 0 || low < 0 ? -1 : high * 16 + low;
}

// Returns the number of decoded bytes. Each consumed byte occupies three
// source bytes. Destinations choose which decoded characters they accept.
static inline int mpd_uri_escaped_utf8(const uint8_t *source, size_t length, uint8_t bytes[4], uint32_t *scalar)
{
    const int first = mpd_uri_escaped_byte(source, length);
    if (first < 0)
        return 0;
    bytes[0] = (uint8_t)first;
    if (first < 128) {
        *scalar = (uint32_t)first;
        return 1;
    }
    if (first < 0xc2 || first > 0xf4)
        return 0;

    const int width = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
    if (length < (size_t)width * 3)
        return 0;
    for (int i = 1; i < width; ++i) {
        const int next = mpd_uri_escaped_byte(source + 3 * i, length - 3 * (size_t)i);
        if (next < 0)
            return 0;
        bytes[i] = (uint8_t)next;
    }
    return mpd_read_utf8_scalar(bytes, width, scalar);
}

#endif
