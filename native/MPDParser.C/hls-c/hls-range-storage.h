#ifndef MPD_HLS_RANGE_STORAGE_H
#define MPD_HLS_RANGE_STORAGE_H

#include "../mpd-hls-compact.h"

enum { hls_range_plan_values = -1, hls_range_header_bytes = sizeof(int32_t) + sizeof(int64_t) };

typedef struct {
    uint8_t *header;
    int64_t base, last;
    int32_t count;
} hls_range_writer;

typedef struct {
    const uint8_t *ends;
    int64_t base;
    int32_t count;
    uint32_t last;
} hls_range_reader;

static inline int64_t hls_range_storage_bytes(int32_t count)
{
    return hls_range_header_bytes + (int64_t)count * (int64_t)sizeof(uint32_t);
}

static inline int32_t hls_range_prepare(hls_range_writer *writer, mpd_hls_compact_rows *rows,
    const mpd_hls_duration_storage *plan, int32_t count, uint8_t *bytes, int32_t capacity, int32_t *used)
{
    if (!bytes || *used < 0 || *used > capacity || count <= 0 || plan->period ||
        plan->bytes != hls_range_storage_bytes(count))
        return MPD_HLS_INVALID;
    if (plan->bytes > capacity - *used)
        return MPD_HLS_CAPACITY;
    uint8_t *header = bytes + *used;
    __builtin_memcpy(header, &count, sizeof count);
    rows->duration_offset_plus_one = -(*used + 1);
    *used += plan->bytes;
    *writer = (hls_range_writer){.header = header, .count = count};
    return 0;
}

static inline bool hls_range_append(hls_range_writer *writer, int32_t ordinal, const mpd_hls_live_segment *row)
{
    const mpd_hls_byte_range range = row->range;
    if ((uint32_t)ordinal >= (uint32_t)writer->count || !(row->flags & MPD_HLS_LIVE_HAS_RANGE) ||
        range.start < 0 || range.end <= range.start)
        return false;
    if (ordinal == 0) {
        writer->base = range.start;
        __builtin_memcpy(writer->header + sizeof writer->count, &range.start, sizeof range.start);
    } else if (range.start != writer->last) {
        return false;
    }
    const uint64_t delta = (uint64_t)(range.end - writer->base);
    if (delta > UINT32_MAX)
        return false;
    const uint32_t end = (uint32_t)delta;
    __builtin_memcpy(writer->header + hls_range_header_bytes + (size_t)ordinal * sizeof end, &end, sizeof end);
    writer->last = range.end;
    return true;
}

static inline bool hls_range_open(const mpd_hls_compact_rows *rows, hls_range_reader *reader)
{
    if (!rows->text || rows->duration_offset_plus_one >= 0 || rows->text_length < 0 || rows->count <= 0)
        return false;
    const int32_t offset = -(rows->duration_offset_plus_one + 1);
    if (offset > rows->text_length || rows->text_length - offset < hls_range_header_bytes)
        return false;
    const uint8_t *header = rows->text + offset;
    int32_t count;
    __builtin_memcpy(&count, header, sizeof count);
    if (count < rows->count || hls_range_storage_bytes(count) > rows->text_length - offset)
        return false;
    int64_t base;
    uint32_t last;
    const uint8_t *ends = header + hls_range_header_bytes;
    __builtin_memcpy(&base, header + sizeof count, sizeof base);
    __builtin_memcpy(&last, ends + (size_t)(rows->count - 1) * sizeof last, sizeof last);
    if (base < 0 || base > INT64_MAX - (int64_t)last)
        return false;
    *reader = (hls_range_reader){.ends = ends, .base = base, .count = rows->count, .last = last};
    return true;
}

static inline uint32_t hls_range_cell(const hls_range_reader *reader, int32_t ordinal)
{
    uint32_t end;
    __builtin_memcpy(&end, reader->ends + (size_t)ordinal * sizeof end, sizeof end);
    return end;
}

static inline bool hls_range_project(const hls_range_reader *reader, uint32_t start, uint32_t end,
    mpd_hls_live_segment *row)
{
    if (start >= end || end > reader->last)
        return false;
    row->range = (mpd_hls_byte_range){reader->base + start, reader->base + end};
    row->flags |= MPD_HLS_LIVE_HAS_RANGE;
    return true;
}

static inline bool hls_range_at(const hls_range_reader *reader, int32_t ordinal, mpd_hls_live_segment *row)
{
    if ((uint32_t)ordinal >= (uint32_t)reader->count)
        return false;
    const uint32_t start = ordinal == 0 ? 0 : hls_range_cell(reader, ordinal - 1);
    return hls_range_project(reader, start, hls_range_cell(reader, ordinal), row);
}

#endif
