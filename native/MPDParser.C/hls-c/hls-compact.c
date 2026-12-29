#include "hls-compact-internal.h"
#include "hls-compact-runs.h"
#include "hls-duration-storage.h"
#include "hls-range-storage.h"
#include "hls-url-packed.h"
#include "mpd_hls_utf8.h"

#include <stdckdint.h>

static_assert(sizeof(mpd_hls_compact_run) == 80, "HLS compact run layout");

static mpd_hls_live_text row_url(const mpd_hls_compact_rows *rows, mpd_hls_line url)
{
    return (mpd_hls_live_text){url.length != 0 && rows->text ? rows->text + url.start : NULL, url.length};
}

int32_t hls_compact_append(mpd_hls_compact_rows *rows, const mpd_hls_compact_rows_buffer *buffer,
    const mpd_hls_live_segment *row, mpd_hls_live_text prefix)
{
    const int32_t index = rows->count;
    if (!hls_rows_packed(rows)) {
        if (row->url.bytes && !rows->text)
            return MPD_HLS_INVALID;
        const int32_t offset = row->url.bytes ? (int32_t)(row->url.bytes - rows->text) : 0;
        mpd_hls_line url = {offset, row->url.length};
        if (index == 0) {
            rows->shared_url = url;
        } else if (rows->urls) {
            if (index >= buffer->url_capacity)
                return MPD_HLS_CAPACITY;
            buffer->urls[index] = url;
        } else if (!hls_equal_urls(&prefix, row_url(rows, rows->shared_url), row->url)) {
            if (index >= buffer->url_capacity)
                return MPD_HLS_CAPACITY;
            for (int32_t i = 0; i < index; ++i)
                buffer->urls[i] = rows->shared_url;
            buffer->urls[index] = url;
            rows->urls = buffer->urls;
        }
    }
#if defined(MPD_CORPUS_WORK)
    mpd_profile_work("compact.append", 0);
    if (rows->run_count == 0)
        mpd_profile_work("compact.first", 0);
    else if (hls_duration_bits(buffer->runs[rows->run_count - 1].duration) != hls_duration_bits(row->duration))
        mpd_profile_work("compact.duration", 0);
#endif
    if (rows->run_count == 0 || !hls_compact_extend_run(buffer->runs + rows->run_count - 1, index, row)) {
        if (rows->run_count == buffer->run_capacity)
            return MPD_HLS_CAPACITY;
        buffer->runs[rows->run_count++] = hls_compact_start_run(row, index);
    }
    ++rows->count;
    return 0;
}

static bool url_at(const mpd_hls_compact_rows *rows, int32_t ordinal, mpd_hls_live_text *value)
{
    if ((uint32_t)ordinal >= (uint32_t)rows->count)
        return false;
    const mpd_hls_line url = rows->urls ? rows->urls[ordinal] : rows->shared_url;
    if ((uint32_t)url.start > (uint32_t)rows->text_length ||
        (uint32_t)(url.length < 0 ? ~url.length : url.length) > (uint32_t)(rows->text_length - url.start))
        return false;
    *value = row_url(rows, url);
    return true;
}

int32_t hls_compact_run_index(const mpd_hls_compact_rows *rows, int32_t ordinal)
{
    if (ordinal < 0 || ordinal >= rows->count || rows->run_count <= 0 || !rows->runs)
        return -1;
    int32_t lo = 0, hi = rows->run_count;
    while (lo + 1 < hi) {
        const int32_t mid = lo + (hi - lo) / 2;
        if (rows->runs[mid].first <= ordinal)
            lo = mid;
        else
            hi = mid;
    }
    return (uint32_t)rows->runs[lo].first <= (uint32_t)ordinal ? lo : -1;
}

static bool compact_fields_at(const mpd_hls_compact_run *run, int32_t ordinal,
    const mpd_hls_compact_span *span, mpd_hls_live_segment *row)
{
    if (!hls_compact_run_row(run, ordinal, row))
        return false;
    if (span && ((row->map >= 0 && (ckd_add(&row->map, row->map, span->map_delta) || row->map < 0)) ||
        (row->key >= 0 && (ckd_add(&row->key, row->key, span->key_delta) || row->key < 0))))
        return false;
    if (row->part_index >= 0 && ordinal - run->first < run->superseded_count)
        row->flags |= MPD_HLS_LIVE_SUPERSEDED;
    return true;
}

[[gnu::noinline]] static bool compact_range_at(const mpd_hls_compact_rows *rows, int32_t ordinal, mpd_hls_live_segment *row)
{
    hls_range_reader ranges;
    return hls_range_open(rows, &ranges) && hls_range_at(&ranges, ordinal, row);
}

bool hls_compact_at(const mpd_hls_compact_rows *rows, int32_t ordinal, const mpd_hls_compact_span *span,
    mpd_hls_live_segment *row)
{
    const int32_t index = hls_compact_run_index(rows, ordinal);
    return index >= 0 && compact_fields_at(rows->runs + index, ordinal, span, row) &&
        (rows->duration_offset_plus_one >= 0 || compact_range_at(rows, ordinal, row)) &&
        (hls_rows_packed(rows) || url_at(rows, ordinal, &row->url));
}

bool hls_compact_last(const mpd_hls_compact_rows *rows, mpd_hls_live_segment *row)
{
    const int32_t ordinal = rows->count - 1;
    return compact_fields_at(rows->runs + rows->run_count - 1, ordinal, NULL, row) &&
        (rows->duration_offset_plus_one >= 0 || compact_range_at(rows, ordinal, row)) &&
        (hls_rows_packed(rows) || url_at(rows, ordinal, &row->url));
}

const mpd_hls_compact_rows *hls_compact_find_rows(const mpd_hls_compact_snapshot *snapshot, bool part,
    int32_t *ordinal, const mpd_hls_compact_span **history)
{
    *history = NULL;
    if (!snapshot || *ordinal < 0)
        return NULL;
    const int32_t retained = part ? snapshot->history_parts : snapshot->history_segments;
    if (retained < 0)
        return NULL;
    if (*ordinal >= retained) {
        *ordinal -= retained;
        return part ? &snapshot->parts : &snapshot->segments;
    }
    if (!snapshot->history || snapshot->history_count < 0 || snapshot->part_history_count < 0)
        return NULL;
    const mpd_hls_compact_span *spans = snapshot->history + (part ? snapshot->history_count : 0);
    int32_t lo = 0, hi = part ? snapshot->part_history_count : snapshot->history_count;
    if (hi == 0)
        return NULL;
    while (lo + 1 < hi) {
        const int32_t mid = lo + (hi - lo) / 2;
        if (spans[mid].output_first <= *ordinal)
            lo = mid;
        else
            hi = mid;
    }
    const mpd_hls_compact_span *span = spans + lo;
    if (span->output_first < 0 || span->output_first > *ordinal ||
        span->first < 0 || span->first > span->rows.count || span->count <= 0 ||
        span->count > span->rows.count - span->first || *ordinal - span->output_first >= span->count)
        return NULL;
    *ordinal = span->first + (*ordinal - span->output_first);
    *history = span;
    return &span->rows;
}

static int32_t write_plain_row_url(const mpd_hls_compact_rows *rows, int32_t ordinal, uint8_t *output, int32_t capacity)
{
    mpd_hls_live_text url;
    if (!url_at(rows, ordinal, &url))
        return MPD_HLS_INVALID;
    return mpd_hls_write_prefixed_url_utf8(rows->prefix, url, output, capacity);
}

int32_t hls_compact_write_row_url(const mpd_hls_compact_rows *rows, int32_t ordinal, uint8_t *output, int32_t capacity)
{
    if ((uint32_t)ordinal >= (uint32_t)rows->count)
        return MPD_HLS_INVALID;
    return hls_rows_packed(rows) ? hls_packed_write(rows, ordinal, output, capacity)
        : write_plain_row_url(rows, ordinal, output, capacity);
}

int32_t mpd_hls_write_compact_media_row_utf8(const mpd_hls_compact_snapshot *snapshot, bool part, int32_t ordinal,
    mpd_hls_live_segment *row, uint8_t *output, int32_t capacity)
{
    const mpd_hls_compact_span *span;
    const mpd_hls_compact_rows *rows = hls_compact_find_rows(snapshot, part, &ordinal, &span);
    if (!rows || capacity < 0 || (!output && capacity != 0))
        return MPD_HLS_INVALID;
    if (!row)
        return hls_compact_write_row_url(rows, ordinal, output, capacity);
    mpd_hls_live_segment fields;
    if (!hls_compact_at(rows, ordinal, span, &fields))
        return MPD_HLS_INVALID;
    if (rows->duration_offset_plus_one > 0) {
        hls_duration_reader durations;
        if (!hls_duration_open(rows, &durations) || !hls_duration_at(&durations, ordinal, &fields.duration))
            return MPD_HLS_INVALID;
    }
    // Field projection checked the ordinal and the ordinary row's URL slice.
    const int32_t size = hls_rows_packed(rows) ? hls_packed_write(rows, ordinal, output, capacity)
        : mpd_hls_write_prefixed_url_utf8(rows->prefix, fields.url, output, capacity);
    if (size >= 0) {
        fields.url = (mpd_hls_live_text){output, output ? size : 0};
        *row = fields;
    }
    return size;
}

__attribute__((noinline))
static int32_t visit_compact_media_range(const mpd_hls_compact_snapshot *snapshot, bool part,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity, bool include_fields,
    mpd_hls_compact_row_visitor visitor, void *context)
{
    int32_t visited = 0;
    while (visited < count) {
        const int32_t logical_first = first + visited;
        int32_t ordinal = logical_first;
        const mpd_hls_compact_span *span;
        const mpd_hls_compact_rows *rows = hls_compact_find_rows(snapshot, part, &ordinal, &span);
        if (!rows)
            return MPD_HLS_INVALID;
        int32_t run = 0;
        if (include_fields) {
            run = hls_compact_run_index(rows, ordinal);
            if (run < 0)
                return MPD_HLS_INVALID;
        }
        const int32_t available = span ? span->first + span->count - ordinal : rows->count - ordinal;
        const int32_t batch = available < count - visited ? available : count - visited;
        const int32_t end = ordinal + batch;
        const int32_t logical_offset = logical_first - ordinal;

        hls_duration_reader durations;
        const bool has_durations = include_fields && rows->duration_offset_plus_one != 0;
        if (has_durations && !hls_duration_open(rows, &durations))
            return MPD_HLS_INVALID;
        hls_packed_header header = {0};
        uint8_t *layout = NULL, *body = NULL;
        int32_t previous_end = 0, table = 0;
        const uint8_t *fixed_url = NULL;
        int32_t fixed_size = 0, fixed_head = 0;
        hls_packed_read_fields numeric;
        const hls_packed_read_fields *fields = NULL;
        const bool packed = hls_rows_packed(rows);
        if (packed) {
            if (!hls_packed_open(rows, &header, &layout, &body) || end > header.count)
                return MPD_HLS_INVALID;
            if (header.unit < 0) {
                table = hls_packed_index_bytes(header.unit, header.count);
                previous_end = hls_packed_get_end(body, &header, ordinal - 1);
            }
            if (header.mode == hls_packed_affixes) {
                if (header.unit == 0 && header.affix_token_bytes == 0) {
                    fixed_url = layout;
                    fixed_size = header.head + header.tail;
                }
            } else {
                hls_packed_read_fields_init(&header, layout, &numeric);
                fields = &numeric;
            }
        } else if (!rows->urls) {
            // The one shared URL applies to every row in the validated batch.
            mpd_hls_live_text url;
            if (url_at(rows, ordinal, &url) && hls_valid_prefixed_url(rows->prefix, url)) {
                if (url.length == -1) {
                    fixed_url = rows->prefix.bytes;
                    fixed_size = rows->prefix.length;
                } else {
                    fixed_url = url.bytes;
                    fixed_head = url.length < 0 ? rows->prefix.length : 0;
                    fixed_size = url.length < 0 ? fixed_head + ~url.length : url.length;
                }
            }
        }
        if (fixed_url && output && fixed_size > capacity)
            fixed_size = MPD_HLS_CAPACITY;
#if defined(__SSE2__)
        int32_t fixed_end_offset = 0;
        __m128i first_lo, first_hi, last_lo, last_hi;
        if (fixed_url && output && fixed_head == 0 && fixed_size > 32 && fixed_size <= 64) {
            // The snapshot is immutable throughout the visit. The first and
            // last blocks cover the URL, even if the callback edits its copy.
            fixed_end_offset = fixed_size - 32;
            first_lo = _mm_loadu_si128((const __m128i_u *)fixed_url);
            first_hi = _mm_loadu_si128((const __m128i_u *)(fixed_url + 16));
            last_lo = _mm_loadu_si128((const __m128i_u *)(fixed_url + fixed_end_offset));
            last_hi = _mm_loadu_si128((const __m128i_u *)(fixed_url + fixed_end_offset + 16));
        }
#endif

        bool linear_rows = false;
        int64_t range_step = 0;
        mpd_hls_live_segment linear;
        if (include_fields && rows->run_count == 1 && batch >= 8) {
            const mpd_hls_compact_run *candidate = rows->runs;
            mpd_hls_live_segment last;
            // With fixed metadata and no part grouping, the checked values
            // are monotone between the two endpoints.
            if (candidate->parts_per_sequence == 0 && candidate->part_index < 0 &&
                compact_fields_at(candidate, ordinal, span, &linear) &&
                compact_fields_at(candidate, end - 1, span, &last)) {
                linear_rows = true;
                range_step = candidate->range_step;
            }
        }
        for (;;) {
            mpd_hls_live_segment row;
            if (include_fields) {
                if (linear_rows) {
                    // The URL is set after the writer succeeds.
                    const size_t fields_start = offsetof(mpd_hls_live_segment, duration);
                    __builtin_memcpy((uint8_t *)&row + fields_start, (const uint8_t *)&linear + fields_start,
                        sizeof row - fields_start);
                } else {
                    while (run < rows->run_count - 1 && rows->runs[run + 1].first <= ordinal) {
                        if (rows->runs[run + 1].first <= rows->runs[run].first)
                            return MPD_HLS_INVALID;
                        ++run;
                    }
                    if (!compact_fields_at(rows->runs + run, ordinal, span, &row))
                        return MPD_HLS_INVALID;
                }
                if (has_durations && !hls_duration_at(&durations, ordinal, &row.duration))
                    return MPD_HLS_INVALID;
            }
            int32_t size;
            if (fixed_url) {
                // Keep a capacity error after validation of this row's fields.
                size = fixed_size;
                if (size >= 0 && output) {
#if defined(__SSE2__)
                    if (fixed_end_offset != 0) {
                        _mm_storeu_si128((__m128i_u *)output, first_lo);
                        _mm_storeu_si128((__m128i_u *)(output + 16), first_hi);
                        _mm_storeu_si128((__m128i_u *)(output + fixed_end_offset), last_lo);
                        _mm_storeu_si128((__m128i_u *)(output + fixed_end_offset + 16), last_hi);
                    } else
#endif
                    if (fixed_head != 0) {
                        __builtin_memcpy(output, rows->prefix.bytes, (size_t)fixed_head);
                        __builtin_memcpy(output + fixed_head, fixed_url, (size_t)(size - fixed_head));
                    } else
                        __builtin_memcpy(output, fixed_url, (size_t)size);
                }
            } else {
                size = packed
                    ? hls_packed_write_open(header, layout, body, table, fields, &previous_end, ordinal, output, capacity)
                    : write_plain_row_url(rows, ordinal, output, capacity);
            }
            if (size < 0)
                return size;
            if (include_fields)
                row.url = (mpd_hls_live_text){output, output ? size : 0};
            const int32_t logical = logical_offset + ordinal;
            if (!visitor(context, logical, include_fields ? &row : NULL, output, size))
                return logical - first + 1;
            if (++ordinal == end)
                break;
            if (linear_rows) {
                ++linear.sequence;
                linear.range.start += range_step;
                linear.range.end += range_step;
            }
        }
        visited += batch;
    }
    return visited;
}

static int32_t visit_range_column_rows(const mpd_hls_compact_snapshot *snapshot, int32_t first, int32_t count,
    uint8_t *output, int32_t capacity, mpd_hls_compact_row_visitor visitor, void *context);

static bool visit_has_range_column(const mpd_hls_compact_snapshot *snapshot, int32_t first, int32_t count)
{
    if (count > snapshot->history_segments - first && snapshot->segments.duration_offset_plus_one < 0)
        return true;
    if (first < snapshot->history_segments && snapshot->history) {
        for (int32_t i = 0; i < snapshot->history_count; ++i) {
            if (snapshot->history[i].rows.duration_offset_plus_one < 0)
                return true;
        }
    }
    return false;
}

int32_t mpd_hls_visit_compact_media_rows_utf8(const mpd_hls_compact_snapshot *snapshot, bool part,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity, bool include_fields,
    mpd_hls_compact_row_visitor visitor, void *context)
{
    if (!snapshot || first < 0 || count < 0 || !visitor || capacity < 0 || (!output && capacity != 0))
        return MPD_HLS_INVALID;
    const int32_t current = part ? snapshot->parts.count : snapshot->segments.count;
    const int32_t retained = part ? snapshot->history_parts : snapshot->history_segments;
    int32_t total;
    if (current < 0 || retained < 0 || ckd_add(&total, current, retained) || first > total || count > total - first)
        return MPD_HLS_INVALID;

    if (count > 1 && include_fields && !part && visit_has_range_column(snapshot, first, count))
        return visit_range_column_rows(snapshot, first, count, output, capacity, visitor, context);

    // Keep a single duration table open for a short visit through one run.
    const mpd_hls_compact_rows *rows = part ? &snapshot->parts : &snapshot->segments;
    if (count > 1 && (count > 4 || retained > 0 || hls_rows_packed(rows) ||
        (include_fields && rows->run_count == 1 && rows->duration_offset_plus_one > 0)))
        return visit_compact_media_range(snapshot, part, first, count, output, capacity, include_fields,
            visitor, context);

    for (int32_t i = 0; i < count; ++i) {
        mpd_hls_live_segment row;
        mpd_hls_live_segment *fields = include_fields ? &row : NULL;
        const int32_t size = mpd_hls_write_compact_media_row_utf8(snapshot, part, first + i, fields, output, capacity);
        if (size < 0)
            return size;
        if (!visitor(context, first + i, fields, output, size))
            return i + 1;
    }
    return count;
}

[[gnu::noinline]] static int32_t visit_range_column_rows(const mpd_hls_compact_snapshot *snapshot, int32_t first,
    int32_t count, uint8_t *output, int32_t capacity, mpd_hls_compact_row_visitor visitor, void *context)
{
    int32_t visited = 0;
    while (visited < count) {
        const int32_t logical = first + visited;
        int32_t ordinal = logical;
        const mpd_hls_compact_span *span;
        const mpd_hls_compact_rows *rows = hls_compact_find_rows(snapshot, false, &ordinal, &span);
        if (!rows)
            return MPD_HLS_INVALID;
        if (rows->duration_offset_plus_one >= 0) {
            mpd_hls_live_segment row;
            const int32_t size = mpd_hls_write_compact_media_row_utf8(snapshot, false, logical, &row, output, capacity);
            if (size < 0)
                return size;
            ++visited;
            if (!visitor(context, logical, &row, output, size))
                return visited;
            continue;
        }

        int32_t run = hls_compact_run_index(rows, ordinal);
        hls_range_reader ranges;
        if (run < 0 || !hls_range_open(rows, &ranges))
            return MPD_HLS_INVALID;
        uint32_t range_start = ordinal ? hls_range_cell(&ranges, ordinal - 1) : 0;
        const int32_t available = span ? span->first + span->count - ordinal : rows->count - ordinal;
        const int32_t batch = available < count - visited ? available : count - visited;
        const int32_t end = ordinal + batch;

        const uint8_t *fixed = NULL;
        int32_t fixed_size = 0;
        if (hls_rows_packed(rows)) {
            hls_packed_header header;
            uint8_t *layout, *body;
            if (!hls_packed_open(rows, &header, &layout, &body) || end > header.count)
                return MPD_HLS_INVALID;
            if (header.mode == hls_packed_affixes && header.unit == 0 && !header.affix_token_bytes) {
                fixed = layout;
                fixed_size = header.head + header.tail;
            }
        } else if (!rows->urls) {
            mpd_hls_live_text url;
            if (url_at(rows, ordinal, &url) && url.length > 0) {
                fixed = url.bytes;
                fixed_size = url.length;
            }
        }

#if defined(__SSE2__)
        int32_t fixed_end_offset = 0;
        __m128i first_lo, first_hi, last_lo, last_hi;
        if (fixed && output && fixed_size <= capacity && fixed_size > 32 && fixed_size <= 64) {
            // The caller can edit its output buffer between callbacks.
            fixed_end_offset = fixed_size - 32;
            first_lo = _mm_loadu_si128((const __m128i_u *)fixed);
            first_hi = _mm_loadu_si128((const __m128i_u *)(fixed + 16));
            last_lo = _mm_loadu_si128((const __m128i_u *)(fixed + fixed_end_offset));
            last_hi = _mm_loadu_si128((const __m128i_u *)(fixed + fixed_end_offset + 16));
        }
#endif

        while (ordinal < end) {
            const mpd_hls_compact_run *current = rows->runs + run++;
            const int32_t next = run < rows->run_count ? rows->runs[run].first : rows->count;
            mpd_hls_live_segment fields;
            // Range columns contain full segments and own their geometry.
            if (next <= ordinal || current->parts_per_sequence || current->range_step ||
                current->part_index >= 0 ||
                !compact_fields_at(current, ordinal, span, &fields))
                return MPD_HLS_INVALID;
            const int32_t first_in_run = ordinal;
            const int32_t limit = next < end ? next : end;
            for (; ordinal < limit; ++ordinal) {
                mpd_hls_live_segment row = fields;
                const uint32_t range_end = hls_range_cell(&ranges, ordinal);
                if (ckd_add(&row.sequence, fields.sequence, ordinal - first_in_run) ||
                    !hls_range_project(&ranges, range_start, range_end, &row))
                    return MPD_HLS_INVALID;
                range_start = range_end;

                int32_t size;
                if (fixed) {
                    size = fixed_size;
                    if (output) {
                        if (size > capacity)
                            return MPD_HLS_CAPACITY;
#if defined(__SSE2__)
                        if (fixed_end_offset != 0) {
                            _mm_storeu_si128((__m128i_u *)output, first_lo);
                            _mm_storeu_si128((__m128i_u *)(output + 16), first_hi);
                            _mm_storeu_si128((__m128i_u *)(output + fixed_end_offset), last_lo);
                            _mm_storeu_si128((__m128i_u *)(output + fixed_end_offset + 16), last_hi);
                        } else
#endif
                            __builtin_memcpy(output, fixed, (size_t)size);
                    }
                } else {
                    size = hls_compact_write_row_url(rows, ordinal, output, capacity);
                    if (size < 0)
                        return size;
                }
                row.url = (mpd_hls_live_text){output, output ? size : 0};
                const int32_t logical_row = first + visited++;
                if (!visitor(context, logical_row, &row, output, size))
                    return visited;
            }
        }
    }
    return visited;
}
