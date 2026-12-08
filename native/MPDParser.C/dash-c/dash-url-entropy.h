#ifndef MPD_DASH_URL_ENTROPY_H
#define MPD_DASH_URL_ENTROPY_H

#include "../mpd-bytes.h"
#include "../mpd-dash-utf8.h"
#include "dash-url-base64url.h"

enum { dash_url_entropy_min_chars = 128 };

typedef struct {
    int32_t prefix_bytes, packed_bytes;
} dash_url_entropy_header;

typedef struct {
    dash_url_entropy_header first;
    int32_t prefix_bytes, middle_bytes, second_packed_bytes;
} dash_url_entropy_pair_header;

typedef struct {
    const uint8_t *prefix, *packed, *middle, *second_packed, *suffix;
    int32_t prefix_bytes, packed_bytes, middle_bytes, second_packed_bytes, suffix_bytes, length;
} dash_url_entropy_view;

static_assert(sizeof(dash_url_entropy_header) == 8, "DASH URL alphabet packet");
static_assert(sizeof(dash_url_entropy_pair_header) == 20, "DASH two-span alphabet packet");

static inline int32_t dash_url_second_alphabet_span(const uint8_t *text, int32_t length,
    int32_t start, uint8_t *scratch, int32_t *prefix, dash_base64url_pack_fn pack)
{
    while (length - start >= dash_url_entropy_min_chars) {
        if (!mpd_url_base64url_char(text[start])) {
            ++start;
            continue;
        }
        const int32_t run = pack(text + start, length - start, scratch);
        const int32_t groups = run / 4;
        if (groups >= dash_url_entropy_min_chars / 4) {
            *prefix = start;
            return groups;
        }
        start += run;
    }
    return 0;
}

// Keep up to two profitable alphabet runs and leave the other bytes literal.
// The scan writes the packed groups to scratch while finding their boundary.
// Zero selects the ordinary URL representation and leaves destination alone.
static inline int32_t dash_url_store_entropy_with(const uint8_t *text, int32_t length,
    uint8_t *scratch, int32_t scratch_capacity, uint8_t *destination, int32_t capacity, dash_base64url_pack_fn pack)
{
    if (length < dash_url_entropy_min_chars || length / 4 * 3 > scratch_capacity)
        return 0;
    int32_t prefix = 0;
    do {
        if (!mpd_url_base64url_char(text[prefix])) {
            ++prefix;
            continue;
        }
        const int32_t run = pack(text + prefix, length - prefix, scratch);
        const int32_t groups = run / 4;
        if (groups >= dash_url_entropy_min_chars / 4) {
            const int32_t packed = groups * 3;
            const int32_t suffix_start = prefix + groups * 4;
            int32_t second_start;
            const int32_t second_groups = dash_url_second_alphabet_span(text, length, suffix_start,
                scratch + packed, &second_start, pack);
            if (second_groups) {
                const int32_t middle = second_start - suffix_start;
                const int32_t second_packed = second_groups * 3;
                const int32_t tail = second_start + second_groups * 4;
                const int32_t bytes = length - groups - second_groups + (int32_t)sizeof(dash_url_entropy_pair_header);
                if (bytes > capacity)
                    return MPD_DASH_CAPACITY;
                const dash_url_entropy_pair_header pair = {
                    .first = {INT32_MIN, packed}, .prefix_bytes = prefix,
                    .middle_bytes = middle, .second_packed_bytes = second_packed
                };
                __builtin_memcpy(destination, &pair, sizeof pair);
                uint8_t *body = destination + sizeof pair;
                __builtin_memcpy(body, text, (size_t)prefix);
                __builtin_memcpy(body + prefix, scratch, (size_t)packed);
                __builtin_memcpy(body + prefix + packed, text + suffix_start, (size_t)middle);
                __builtin_memcpy(body + prefix + packed + middle, scratch + packed, (size_t)second_packed);
                __builtin_memcpy(body + prefix + packed + middle + second_packed, text + tail, (size_t)(length - tail));
                return bytes;
            }
            const int32_t bytes = length - groups + (int32_t)sizeof(dash_url_entropy_header);
            if (bytes > capacity)
                return MPD_DASH_CAPACITY;
            const dash_url_entropy_header header = {.prefix_bytes = prefix, .packed_bytes = packed};
            __builtin_memcpy(destination, &header, sizeof header);
            uint8_t *body = destination + sizeof header;
            __builtin_memcpy(body, text, (size_t)prefix);
            __builtin_memcpy(body + prefix, scratch, (size_t)packed);
            __builtin_memcpy(body + prefix + packed, text + suffix_start, (size_t)(length - suffix_start));
            return bytes;
        }
        prefix += run;
    } while (length - prefix >= dash_url_entropy_min_chars);
    return 0;
}

static inline int32_t dash_url_store_entropy(const uint8_t *text, int32_t length,
    uint8_t *scratch, int32_t scratch_capacity, uint8_t *destination, int32_t capacity)
{
    return dash_url_store_entropy_with(text, length, scratch, scratch_capacity, destination, capacity,
        mpd_url_base64url_pack_prefix);
}

static inline bool dash_url_read_entropy(const uint8_t *packet, int32_t bytes, dash_url_entropy_view *result)
{
    if (!packet || !result || bytes < (int32_t)sizeof(dash_url_entropy_header))
        return false;
    dash_url_entropy_header header;
    __builtin_memcpy(&header, packet, sizeof header);
    int32_t header_bytes = sizeof header, prefix = header.prefix_bytes;
    int32_t middle = 0, second_packed = 0;
    if (prefix == INT32_MIN) {
        dash_url_entropy_pair_header pair;
        if (bytes < (int32_t)sizeof pair)
            return false;
        __builtin_memcpy(&pair, packet, sizeof pair);
        header_bytes = sizeof pair;
        prefix = pair.prefix_bytes;
        middle = pair.middle_bytes;
        second_packed = pair.second_packed_bytes;
        if (second_packed <= 0 || second_packed % 3)
            return false;
    }
    const int32_t body = bytes - header_bytes;
    const int32_t packed = header.packed_bytes;
    if (prefix < 0 || prefix > body || packed <= 0 || packed % 3 || packed > body - prefix ||
        middle < 0 || middle > body - prefix - packed || second_packed > body - prefix - packed - middle)
        return false;
    int32_t length;
    if (ckd_add(&length, body, packed / 3 + second_packed / 3))
        return false;
    const uint8_t *start = packet + header_bytes;
    const int32_t suffix = prefix + packed + middle + second_packed;
    *result = (dash_url_entropy_view){
        .prefix = start, .packed = start + prefix, .middle = start + prefix + packed,
        .second_packed = start + prefix + packed + middle, .suffix = start + suffix,
        .prefix_bytes = prefix, .packed_bytes = packed, .middle_bytes = middle,
        .second_packed_bytes = second_packed, .suffix_bytes = body - suffix, .length = length
    };
    return true;
}

// The caller has validated the packet and reserved its decoded length.
static inline void dash_url_write_entropy_with(const dash_url_entropy_view *view, uint8_t *output,
    dash_base64url_unpack_fn unpack)
{
    const dash_base64url_unpack_fn write = unpack ? unpack : mpd_url_base64url_write;
    __builtin_memcpy(output, view->prefix, (size_t)view->prefix_bytes);
    output += view->prefix_bytes;
    write(output, view->packed, view->packed_bytes);
    output += view->packed_bytes / 3 * 4;
    if (view->second_packed_bytes) {
        __builtin_memcpy(output, view->middle, (size_t)view->middle_bytes);
        output += view->middle_bytes;
        write(output, view->second_packed, view->second_packed_bytes);
        output += view->second_packed_bytes / 3 * 4;
    }
    __builtin_memcpy(output, view->suffix, (size_t)view->suffix_bytes);
}

static inline void dash_url_write_entropy(const dash_url_entropy_view *view, uint8_t *output)
{
    dash_url_write_entropy_with(view, output, nullptr);
}

#endif
