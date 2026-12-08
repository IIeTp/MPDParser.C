#ifndef MPD_DASH_LIST_ANCHORS_H
#define MPD_DASH_LIST_ANCHORS_H

#include "../mpd-bytes.h"
#include "../mpd-dash-plan.h"

enum { dash_list_anchor_count = 8, dash_list_anchor_threshold = 512 };
enum { dash_list_anchor_key_block = 16, dash_list_anchor_key_bytes = 4 * dash_list_anchor_key_block };
#define DASH_LIST_ANCHOR_PACKET UINT32_C(0x80000000)

typedef struct {
    int32_t offset, length;
} dash_list_anchor;

typedef struct {
    dash_list_anchor entries[dash_list_anchor_count];
    int32_t count;
} dash_list_anchors;

typedef struct {
    int32_t anchor_offset, anchor_length;
    uint16_t prefix, suffix;
} dash_list_anchor_packet;

static_assert(sizeof(dash_list_anchor_packet) == 12, "DASH list anchor packet");

// Both inputs must cover a full anchor key.
static inline bool dash_list_anchor_key_equal(const uint8_t *left, const uint8_t *right)
{
#if defined(__SSE2__)
    const __m128i a = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)left),
        _mm_loadu_si128((const __m128i_u *)right));
    const __m128i b = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)(left + dash_list_anchor_key_block)),
        _mm_loadu_si128((const __m128i_u *)(right + dash_list_anchor_key_block)));
    const __m128i c = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)(left + 2 * dash_list_anchor_key_block)),
        _mm_loadu_si128((const __m128i_u *)(right + 2 * dash_list_anchor_key_block)));
    const __m128i d = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)(left + 3 * dash_list_anchor_key_block)),
        _mm_loadu_si128((const __m128i_u *)(right + 3 * dash_list_anchor_key_block)));
    return _mm_movemask_epi8(_mm_and_si128(_mm_and_si128(a, b), _mm_and_si128(c, d))) == 0xffff;
#else
    return mpd_matching_prefix(left, right, dash_list_anchor_key_bytes) == dash_list_anchor_key_bytes;
#endif
}

// Use a stable key and keep anchors immutable. The existing list selector
// compares encoded locations, so equal canonical URLs must share the same
// anchor and packet even when the first occurrence used the entire anchor.
// The caller only tries anchors for URLs of at least dash_list_anchor_threshold bytes.
[[gnu::aligned(64)]] static inline int32_t dash_list_store_anchored_url(dash_list_anchors *anchors,
    const uint8_t *url, int32_t length, uint8_t *arena, int32_t capacity, int32_t *used,
    mpd_dash_location *location)
{
    int32_t index = 0;
    while (index < anchors->count) {
        const uint8_t *candidate = arena + anchors->entries[index].offset;
        if (dash_list_anchor_key_equal(candidate, url))
            break;
        ++index;
    }

    const bool new_anchor = index == anchors->count;
    if (new_anchor && index == dash_list_anchor_count)
        return 0;
    const dash_list_anchor anchor = new_anchor ?
        (dash_list_anchor){.offset = *used, .length = length} : anchors->entries[index];
    const int32_t common = anchor.length < length ? anchor.length : length;
    const int32_t max_affix = (int32_t)UINT16_MAX;
    const int32_t prefix_limit = common < max_affix ? common : max_affix;
    const uint8_t *anchor_bytes = new_anchor ? url : arena + anchor.offset;
    const int32_t prefix = new_anchor ? prefix_limit :
        dash_list_anchor_key_bytes + (int32_t)mpd_matching_prefix(
            anchor_bytes + dash_list_anchor_key_bytes, url + dash_list_anchor_key_bytes,
            (size_t)(prefix_limit - dash_list_anchor_key_bytes));
    const int32_t suffix_limit = common - prefix < max_affix ? common - prefix : max_affix;
    const int32_t suffix = new_anchor ? suffix_limit : (int32_t)mpd_matching_suffix(
        anchor_bytes + anchor.length, url + length, (size_t)suffix_limit);

    const int32_t middle = length - prefix - suffix;
    const int32_t packet_bytes = (int32_t)sizeof(dash_list_anchor_packet) + middle;
    const int32_t new_bytes = new_anchor ? anchor.length : 0;
    const int32_t available = capacity - *used;
    if (new_bytes > available || packet_bytes > available - new_bytes)
        return MPD_DASH_CAPACITY;

    if (new_anchor) {
        __builtin_memcpy(arena + anchor.offset, url, (size_t)anchor.length);
        anchors->entries[anchors->count++] = anchor;
    }
    const int32_t offset = *used + new_bytes;
    const dash_list_anchor_packet packet = {
        .anchor_offset = anchor.offset, .anchor_length = anchor.length,
        .prefix = (uint16_t)prefix, .suffix = (uint16_t)suffix
    };
    __builtin_memcpy(arena + offset, &packet, sizeof packet);
    __builtin_memcpy(arena + offset + sizeof packet, url + prefix, (size_t)middle);
    location->offset = offset;
    location->length = packet_bytes;
    location->reserved = DASH_LIST_ANCHOR_PACKET;
    *used = offset + packet_bytes;
    return 1;
}

static inline bool dash_list_read_anchor_packet(const uint8_t *arena, int32_t bytes,
    mpd_dash_location location, dash_list_anchor_packet *packet)
{
    if (!arena || !packet || location.reserved != DASH_LIST_ANCHOR_PACKET ||
        location.offset < 0 || location.offset > bytes ||
        location.length < (int32_t)sizeof *packet || location.length > bytes - location.offset)
        return false;

    dash_list_anchor_packet value;
    __builtin_memcpy(&value, arena + location.offset, sizeof value);
    if (value.anchor_offset < 0 || value.anchor_offset > location.offset ||
        value.anchor_length < dash_list_anchor_threshold || value.anchor_length > location.offset - value.anchor_offset ||
        value.prefix < dash_list_anchor_key_bytes || value.prefix > value.anchor_length ||
        value.suffix > value.anchor_length - value.prefix)
        return false;
    *packet = value;
    return true;
}

#endif
