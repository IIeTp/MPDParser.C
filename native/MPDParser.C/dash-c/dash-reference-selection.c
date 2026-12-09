#include "dash-reference-selection.h"
#include "dash-compact-ranges.h"
#include "../mpd-bytes.h"

#include <stddef.h>
#include <stdint.h>

enum {
    REF_INITIALIZATION = 1u,
    REF_HAS_RANGE = 2u
};

static_assert(sizeof(mpd_dash_reference_row) == 32 && alignof(mpd_dash_reference_row) == 8 &&
    offsetof(mpd_dash_reference_row, start) == 0 && offsetof(mpd_dash_reference_row, end) == 8 &&
    offsetof(mpd_dash_reference_row, offset) == 16 && offsetof(mpd_dash_reference_row, length) == 20 &&
    offsetof(mpd_dash_reference_row, flags) == 24 && offsetof(mpd_dash_reference_row, reserved) == 28, "DASH reference input ABI");
static_assert(sizeof(mpd_dash_reference_slot) == 16 && alignof(mpd_dash_reference_slot) == 8 &&
    offsetof(mpd_dash_reference_slot, index_plus_one) == 8, "DASH reference hash ABI");
static_assert(sizeof(mpd_dash_list_row) == 24 && offsetof(mpd_dash_list_row, start) == 8, "DASH SegmentList row ABI");
static_assert(sizeof(mpd_dash_list_url) == 12 && sizeof(mpd_dash_list_range) == 16, "Compact SegmentList row ABI");

static inline uint64_t hash_url(const uint8_t *text, int32_t offset, int32_t length, uint64_t seed)
{
    const uint64_t prime = UINT64_C(0x100000001b3);
    uint64_t hash = seed ^ UINT64_C(0xcbf29ce484222325);
    const uint8_t *url = length ? text + offset : NULL;
    int32_t i = 0;
    enum { units_per_word = sizeof(uint64_t) / sizeof(*text) };
    if (length >= 512) {
        uint64_t first = hash, second = hash ^ UINT64_C(0x9e3779b97f4a7c15);
        uint64_t third = hash ^ UINT64_C(0xbf58476d1ce4e5b9), fourth = hash ^ UINT64_C(0x94d049bb133111eb);
        do {
            uint64_t words[4];
            __builtin_memcpy(words, url + i, sizeof words);
            first = (first ^ words[0]) * prime;
            second = (second ^ words[1]) * prime;
            third = (third ^ words[2]) * prime;
            fourth = (fourth ^ words[3]) * prime;
            i += 4 * (int32_t)units_per_word;
        } while (length - i >= 4 * (int32_t)units_per_word);
        hash = first ^ __builtin_rotateleft64(second, 13) ^ __builtin_rotateleft64(third, 27) ^
            __builtin_rotateleft64(fourth, 41);
    }
    for (; length - i >= units_per_word; i += units_per_word) {
        uint64_t word;
        __builtin_memcpy(&word, url + i, sizeof(word));
        hash = (hash ^ word) * prime;
    }
    for (; i < length; ++i)
        hash = (hash ^ url[i]) * prime;
    return hash;
}

static inline uint64_t hash_range(uint64_t hash, int64_t start, int64_t end, bool has_range)
{
    const uint64_t prime = UINT64_C(0x100000001b3);
    if (has_range) {
        hash = (hash ^ (uint64_t)start) * prime;
        hash = (hash ^ (uint64_t)end) * prime;
        hash = (hash ^ REF_HAS_RANGE) * prime;
    }
    return hash;
}

uint32_t dash_list_location_hash(const uint8_t *urls, const mpd_dash_location *location)
{
    const uint64_t url = hash_url(urls, location->offset, location->length, UINT64_C(0xb194734c7f26e987));
    const uint64_t key = hash_range(url, location->first_byte, location->last_byte,
        (location->flags & MPD_DASH_LOCATION_RANGE) != 0);
    return (uint32_t)(key ^ (key >> 32));
}

static inline uint64_t hash_reference(const uint8_t *text, int32_t offset, int32_t length,
    int64_t start, int64_t end, bool has_range, uint64_t seed, dash_url_hash *previous)
{
    uint64_t hash = previous->hash;
    if (offset != previous->offset || length != previous->length) {
        hash = hash_url(text, offset, length, seed);
        *previous = (dash_url_hash){hash, offset, length};
    }
    return hash_range(hash, start, end, has_range);
}

static inline bool reference_url_equal(const uint8_t *text, int32_t left, int32_t right, int32_t length)
{
    return left == right || length == 0 ||
        (text[left + length - 1] == text[right + length - 1] &&
         mpd_matching_prefix(text + left, text + right, (size_t)length) == (size_t)length);
}

typedef struct {
    int32_t left, right, length;
} equal_url_pair;

static bool references_equal(const uint8_t *text, const mpd_dash_reference_row *left, const mpd_dash_reference_row *right,
    equal_url_pair *equal)
{
    if (left->flags != right->flags || left->length != right->length)
        return false;
    if ((left->flags & REF_HAS_RANGE) && (left->start != right->start || left->end != right->end))
        return false;
    if (left->offset == right->offset || left->length == 0)
        return true;
    if (equal->left == left->offset && equal->right == right->offset && equal->length == left->length)
        return true;
    if (!reference_url_equal(text, left->offset, right->offset, left->length))
        return false;
    *equal = (equal_url_pair){left->offset, right->offset, left->length};
    return true;
}

static bool add_reference(const uint8_t *text, const mpd_dash_reference_row *rows, int32_t index,
    uint64_t seed, dash_url_hash *previous, equal_url_pair *equal, mpd_dash_reference_slot *table, uint32_t mask)
{
    const mpd_dash_reference_row *row = rows + index;
    uint64_t hash = hash_reference(text, row->offset, row->length, row->start, row->end,
        (row->flags & REF_HAS_RANGE) != 0, seed, previous);
    uint32_t position = (uint32_t)(hash ^ (hash >> 32)) & mask;
    for (;;) {
        mpd_dash_reference_slot *slot = table + position;
        if (slot->index_plus_one == 0) {
            slot->hash = hash;
            slot->index_plus_one = index + 1;
            return true;
        }
        if (slot->hash == hash && references_equal(text, row, rows + (slot->index_plus_one - 1), equal))
            return false;

        position = (position + 1) & mask;
    }
}

// Input offsets include one terminal value. Output capacity covers all initializations
// plus the maximum selected media, including initializations later discarded with an empty occurrence.
int32_t mpd_select_dash_references_utf8(const uint8_t *text, int32_t text_length, const mpd_dash_reference_row *rows,
    int32_t row_count, const int32_t *source_offsets, int32_t occurrence_count, int32_t first, int32_t last,
    uint64_t seed, mpd_dash_reference_slot *table, int32_t table_capacity, int32_t *selected, int32_t selected_capacity,
    int32_t *output_offsets, int32_t offset_capacity)
{
    bool windowed = first != -1 || last != -1;
    if (text_length < 0 || (text_length > 0 && !text) || row_count < 0 || (row_count > 0 && !rows) ||
        occurrence_count < 0 || !source_offsets || !output_offsets || offset_capacity <= occurrence_count ||
        (windowed && (first < 1 || last < first)) || table_capacity < 0 ||
        (table_capacity > 0 && (!table || (table_capacity & (table_capacity - 1)) != 0)) ||
        selected_capacity < 0 || (selected_capacity > 0 && !selected) ||
        source_offsets[0] != 0 || source_offsets[occurrence_count] != row_count)
        return -1;

    for (int32_t i = 0; i < occurrence_count; ++i) {
        if (source_offsets[i + 1] < source_offsets[i] || source_offsets[i + 1] > row_count)
            return -1;
    }

    int32_t media_count = 0;
    for (int32_t i = 0; i < row_count; ++i) {
        const mpd_dash_reference_row *row = rows + i;
        if (row->offset < 0 || row->offset > text_length || row->length < 0 ||
            row->length > text_length - row->offset || row->reserved != 0 ||
            (row->flags & ~(REF_INITIALIZATION | REF_HAS_RANGE)) != 0 ||
            ((row->flags & REF_HAS_RANGE) && (row->start < 0 || row->end < row->start ||
                row->end - row->start == INT64_MAX)))
            return -1;

        if (!(row->flags & REF_INITIALIZATION))
            ++media_count;
    }

    if (!windowed) {
        first = 1;
        last = INT32_MAX;
    }

    int32_t unique_limit = media_count < last ? media_count : last;
    if (unique_limit > table_capacity / 2)
        return -1;

    uint32_t slots = 0;
    if (unique_limit > 0) {
        const uint32_t required = (uint32_t)unique_limit * 2;
        slots = UINT32_C(1) << (32 - __builtin_clz(required - 1));
        __builtin_memset(table, 0, (size_t)slots * sizeof(*table));
    }

    uint32_t mask = slots - 1u;
    dash_url_hash previous = {.offset = -1};
    equal_url_pair equal = {0};
    int32_t unique = 0;
    int32_t written = 0;
    for (int32_t occurrence = 0; occurrence < occurrence_count; ++occurrence) {
        output_offsets[occurrence] = written;
        if (windowed && unique == last)
            continue;

        bool selected_media = false;
        for (int32_t i = source_offsets[occurrence]; i < source_offsets[occurrence + 1]; ++i) {
            if (!(rows[i].flags & REF_INITIALIZATION)) {
                if (unique == last || !add_reference(text, rows, i, seed, &previous, &equal, table, mask) || ++unique < first)
                    continue;

                selected_media = true;
            }

            if (written == selected_capacity)
                return -1;

            selected[written++] = i;
        }

        if (windowed && !selected_media)
            written = output_offsets[occurrence];
    }

    output_offsets[occurrence_count] = written;
    return written;
}

static inline mpd_dash_list_row list_reference_at(const mpd_dash_list_row *rows,
    const mpd_dash_plan_segment *segments, int32_t index)
{
    if (rows)
        return rows[index];
    const mpd_dash_location *resource = &segments[index].resource;
    bool ranged = (resource->flags & MPD_DASH_LOCATION_RANGE) != 0;
    return (mpd_dash_list_row){resource->offset, resource->length,
        ranged ? resource->first_byte : -1, ranged ? resource->last_byte : -1};
}

static inline bool add_list_reference(const uint8_t *text, const mpd_dash_list_row *row,
    const mpd_dash_list_row *rows, const mpd_dash_plan_segment *segments,
    const mpd_dash_compact_list_workspace *compact, int32_t range_stride, const uint8_t *ordinals, int32_t index,
    dash_url_hash *previous_hash, uint32_t *table, uint32_t table_mask, uint32_t index_mask, uint32_t prefix,
    const uint32_t *packet_hash)
{
    uint64_t hash = packet_hash ? hash_range((uint64_t)*packet_hash * UINT64_C(0x9e3779b97f4a7c15),
        row->start, row->end, row->start >= 0) : hash_reference(text, row->offset, row->length, row->start, row->end,
        row->start >= 0, UINT64_C(0xb194734c7f26e987), previous_hash);
    hash ^= (uint64_t)prefix * UINT64_C(0x9e3779b97f4a7c15);
    uint32_t fingerprint = (uint32_t)(hash >> 32) & ~index_mask;
    uint32_t position = (uint32_t)(hash ^ (hash >> 32)) & table_mask;
    for (;;) {
        uint32_t slot = table[position];
        if (!slot) {
            table[position] = fingerprint | ((uint32_t)index + 1);
            return true;
        }

        if ((slot & ~index_mask) == fingerprint) {
            int32_t previous_index = (int32_t)((slot & index_mask) - 1);
            mpd_dash_list_row previous;
            uint32_t previous_prefix = 0;
            if (compact) {
                mpd_dash_list_url url;
                if (ordinals)
                    url = (mpd_dash_list_url){.prefix_bytes = ordinals[previous_index]};
                else
                    url = compact->rows[previous_index];
                if (url.prefix_bytes != prefix || url.length != row->length) {
                    position = (position + 1) & table_mask;
                    continue;
                }
                const mpd_dash_list_range range = dash_load_range(compact->ranges, previous_index, range_stride);
                previous = (mpd_dash_list_row){url.offset, url.length, range.first, range.last};
                previous_prefix = url.prefix_bytes;
            } else {
                previous = list_reference_at(rows, segments, previous_index);
                if (!rows)
                    previous_prefix = segments[previous_index].resource.reserved;
            }
            if (previous_prefix == prefix && previous.length == row->length &&
                previous.start == row->start && previous.end == row->end &&
                reference_url_equal(text, row->offset, previous.offset, row->length))
                return false;
        }

        position = (position + 1) & table_mask;
    }
}

static inline uint32_t list_index_mask(int32_t count)
{
    return count > 0 ? UINT32_MAX >> __builtin_clz((uint32_t)count) : 0;
}

void dash_list_selector_begin(dash_list_selector *selector, const uint8_t *text, mpd_dash_list_row *rows,
    mpd_dash_plan_segment *segments, const mpd_dash_compact_list_workspace *compact,
    uint32_t *hash, int32_t hash_capacity, int32_t limit, int32_t range_stride)
{
    __builtin_memset(hash, 0, (size_t)hash_capacity * sizeof(*hash));
    *selector = (dash_list_selector){.text = text, .rows = rows, .segments = segments, .compact = compact, .hash = hash,
        .table_mask = (uint32_t)hash_capacity - 1, .index_mask = list_index_mask(limit), .previous = {.offset = -1},
        .range_stride = range_stride};
}

static inline mpd_dash_plan_segment list_segment(mpd_dash_list_row row, int32_t number)
{
    const bool ranged = row.start >= 0;
    return (mpd_dash_plan_segment){
        .resource = {row.offset, row.length, ranged ? row.start : 0, ranged ? row.end : 0,
            ranged ? MPD_DASH_LOCATION_RANGE : 0u, 0},
        .number = number
    };
}

bool dash_list_selector_keep(dash_list_selector *selector, const mpd_dash_list_row *row, uint32_t prefix,
    const uint32_t *packet_hash)
{
    const int32_t index = selector->unique;
    const dash_url_hash previous = selector->previous;
    if (!add_list_reference(selector->text, row, selector->rows, selector->segments, selector->compact,
            selector->range_stride, selector->ordinals, index, &selector->previous, selector->hash, selector->table_mask,
            selector->index_mask, prefix, packet_hash)) {
        // The caller can reclaim the duplicate URL's provisional storage.
        selector->previous = previous;
        return false;
    }
    if (selector->compact) {
        if (selector->ordinals)
            selector->ordinals[index] = (uint8_t)prefix;
        else
            selector->compact->rows[index] = (mpd_dash_list_url){row->offset, row->length, prefix};
        if (selector->compact->ranges)
            dash_store_range(selector->compact->ranges, index, selector->range_stride, row->start, row->end);
    } else if (selector->rows)
        selector->rows[index] = *row;
    else {
        selector->segments[index] = list_segment(*row, index + 1);
        selector->segments[index].resource.reserved = prefix;
    }
    ++selector->unique;
    return true;
}

// Rows and table capacity are already checked by the SegmentList planner.
// With a null rows array, segments contains all provisional rows.
int32_t mpd_select_dash_list_segments(const uint8_t *text, const mpd_dash_list_row *rows, int32_t count,
    int32_t first, int32_t last, uint32_t *table, int32_t table_capacity,
    mpd_dash_plan_segment *segments, int32_t segment_capacity)
{
    const int32_t limit = count < last ? count : last;
    if (limit == 0)
        return 0;
    if (limit > table_capacity / 2)
        return MPD_DASH_CAPACITY;
    const uint32_t required = (uint32_t)limit * 2;
    const uint32_t slots = UINT32_C(1) << (32 - __builtin_clz(required - 1));
    __builtin_memset(table, 0, (size_t)slots * sizeof(*table));
    const uint32_t table_mask = slots - 1;
    // Keep every available screening bit after reserving the original index.
    const uint32_t index_mask = list_index_mask(count);
    int32_t unique = 0;
    dash_url_hash previous = {.offset = -1};
    for (int32_t i = 0; i < count && unique < last; ++i) {
        mpd_dash_list_row row = list_reference_at(rows, segments, i);
        // In-place slots point into the compact unique prefix, not at original
        // positions that later compaction can overwrite.
        if (!add_list_reference(text, &row, rows, segments, NULL, dash_range_stride_full, NULL, rows ? i : unique, &previous,
                table, table_mask, index_mask, 0, NULL))
            continue;

        ++unique;
        if (!rows) {
            if (unique - 1 != i)
                segments[unique - 1].resource = segments[i].resource;
            segments[unique - 1].number = unique;
        } else if (unique >= first && unique - first < segment_capacity)
            segments[unique - first] = list_segment(row, unique);
    }

    // Only after filtering is complete may the caller's slice replace the prefix.
    int32_t selected = unique >= first ? unique - first + 1 : 0;
    if (!rows && first > 1) {
        for (int32_t i = 0; i < selected; ++i)
            segments[i] = segments[i + first - 1];
    }
    return selected;
}
