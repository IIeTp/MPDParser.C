#ifndef MPD_HLS_URL_STORAGE_H
#define MPD_HLS_URL_STORAGE_H

#include "../mpd-hls-live.h"
#include "../mpd-bytes.h"
#include "../mpd-url-internal.h"
#include "hls-uri-attributes.h"

static inline bool hls_valid_prefixed_url(mpd_hls_live_text prefix, mpd_hls_live_text url)
{
    if (url.length >= 0)
        return url.length == 0 || url.bytes != NULL;
    return prefix.length > 0 && prefix.bytes && (url.bytes || url.length == -1) &&
        ~url.length <= INT32_MAX - prefix.length;
}

static inline bool hls_equal_bytes(const uint8_t *a, const uint8_t *b, int32_t size)
{
    return size == 0 || (a && b && (a == b || mpd_bytes_equal(a, b, (size_t)size)));
}

static inline bool hls_equal_urls(const mpd_hls_live_text *prefix, mpd_hls_live_text a, mpd_hls_live_text b)
{
    if (a.length == b.length)
        return hls_equal_bytes(a.bytes, b.bytes, a.length < 0 ? ~a.length : a.length);
    if ((a.length < 0) == (b.length < 0))
        return false;
    const mpd_hls_live_text full = a.length < 0 ? b : a;
    const mpd_hls_live_text tail = a.length < 0 ? a : b;
    const int32_t tail_size = ~tail.length;
    return prefix && full.length >= prefix->length && full.length - prefix->length == tail_size &&
        hls_equal_bytes(full.bytes, prefix->bytes, prefix->length) &&
        (tail_size == 0 || (full.bytes && hls_equal_bytes(full.bytes + prefix->length, tail.bytes, tail_size)));
}

static inline void hls_append_shared_prefix(mpd_url_span shared, mpd_hls_live_text *prefix,
    uint8_t *destination, int32_t *used)
{
    __builtin_memcpy(destination, shared.bytes, shared.length);
    *prefix = (mpd_hls_live_text){destination, (int32_t)shared.length};
    *used += (int32_t)shared.length;
}

static inline int32_t hls_store_shared_prefix(mpd_url_span shared, mpd_hls_live_text *prefix,
    uint8_t *bytes, int32_t limit, int32_t *used)
{
    if (prefix->length != 0)
        return 0;
    if (shared.length > (size_t)(limit - *used))
        return MPD_HLS_CAPACITY;
    hls_append_shared_prefix(shared, prefix, bytes + *used, used);
    return 0;
}

// Keep the first URL complete. Later URLs can borrow the same directory.
static inline mpd_url_span hls_url_prefix_after_first(mpd_url_span shared, bool had_url)
{
    return had_url ? shared : (mpd_url_span){0};
}

static inline int32_t hls_resolve_stored_url(const mpd_url_base *base, mpd_url_span shared, mpd_hls_live_text ref,
    uint8_t *output, int32_t capacity, bool *split)
{
    if (shared.length)
        return mpd_url_resolve_from_base_shared(base, shared, ref.bytes, ref.length, output, capacity, split);
    *split = false;
    return mpd_url_resolve_from_base(base, ref.bytes, ref.length, MPD_URL_HLS, output, capacity);
}

typedef struct {
    size_t full, stored;
} hls_url_split_sizes;

static inline hls_url_split_sizes hls_split_url_sizes(int32_t tail, mpd_url_span shared, bool prefix_stored)
{
    const size_t full = (size_t)tail + shared.length;
    return (hls_url_split_sizes){full, prefix_stored ? (size_t)tail : full};
}

static inline int32_t hls_store_url(const mpd_url_base *base, mpd_url_span shared, mpd_hls_live_text *prefix,
    uint8_t *bytes, int32_t limit, int32_t *used, mpd_hls_live_text ref, mpd_hls_live_text *url)
{
    const int32_t room = limit - *used;
    uint8_t *out = room > 0 ? bytes + *used : NULL;
    bool split;
    const int32_t size = hls_resolve_stored_url(base, prefix ? shared : (mpd_url_span){0}, ref, out, room, &split);
    if (size < 0)
        return size;
    if (size > room)
        return MPD_HLS_CAPACITY;
    uint8_t *prefix_destination = NULL;
    if (split && prefix) {
        const bool prefix_stored = prefix->length != 0;
        const hls_url_split_sizes sizes = hls_split_url_sizes(size, shared, prefix_stored);
        if (sizes.full > INT32_MAX)
            return MPD_HLS_INVALID;
        if (!prefix_stored) {
            if (!out || sizes.stored > (size_t)room)
                return MPD_HLS_CAPACITY;
            prefix_destination = out + size;
        }
    }

    *url = (mpd_hls_live_text){out, split && prefix ? ~size : size};
    *used += size;
    if (prefix_destination)
        hls_append_shared_prefix(shared, prefix, prefix_destination, used);
    return 0;
}

#endif
