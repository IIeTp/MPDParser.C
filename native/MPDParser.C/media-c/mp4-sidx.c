#include "mpd_media.h"
#include "../mpd-dash-plan.h"
#include "../mpd-log-internal.h"

static int32_t classify_absent(const uint8_t *input, int32_t length)
{
    return length >= 8 && mpd_contains_be32_marker(input + 4, length - 4, MPD_FOURCC('s', 'i', 'd', 'x'))
        ? MPD_INDEX_MALFORMED : MPD_INDEX_MISSING;
}

static inline int32_t reference_size(const uint8_t *reference)
{
    const uint32_t size = mpd_be32(reference);
    if (size > INT32_MAX)
        return -MPD_INDEX_UNSUPPORTED;
    return size == 0 ? -MPD_INDEX_MALFORMED : (int32_t)size;
}

[[gnu::noinline]] static int32_t validate_reference_tail(const uint8_t *reference, int32_t count)
{
    int32_t i = 0;
#if defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i type_mask = _mm_set1_epi32(0x80);
    for (; count - i >= 4; i += 4, reference += 48) {
        int32_t first, second, third, fourth;
        __builtin_memcpy(&first, reference, sizeof first);
        __builtin_memcpy(&second, reference + 12, sizeof second);
        __builtin_memcpy(&third, reference + 24, sizeof third);
        __builtin_memcpy(&fourth, reference + 36, sizeof fourth);
        const __m128i sizes = _mm_setr_epi32(first, second, third, fourth);
        // Zero is endian-independent and on x86 the type flag is in the first byte.
        const __m128i invalid = _mm_or_si128(_mm_cmpeq_epi32(sizes, zero),
            _mm_cmpeq_epi32(_mm_and_si128(sizes, type_mask), type_mask));
        if (_mm_movemask_ps(_mm_castsi128_ps(invalid)))
            break; // Read the first failing block in order for its exact status.
    }
#endif
    for (; i < count; ++i, reference += 12) {
        const int32_t size = reference_size(reference);
        if (size < 0)
            return -size;
    }
    return MPD_INDEX_SUCCESS;
}

static int32_t read_bounded_references(const uint8_t *reference, int32_t count, int32_t begin, int32_t end,
    uint64_t start, mpd_sidx_entry *entries)
{
    int32_t i = 0;
    for (; begin - i >= 4; i += 4, reference += 48) {
        const uint32_t first = mpd_be32(reference);
        const uint32_t second = mpd_be32(reference + 12);
        const uint32_t third = mpd_be32(reference + 24);
        const uint32_t fourth = mpd_be32(reference + 36);
        if ((first | second | third | fourth) > INT32_MAX || !first || !second || !third || !fourth)
            break;
        start += (uint64_t)first + second + third + fourth;
    }
    for (; i < begin; ++i, reference += 12) {
        const int32_t size = reference_size(reference);
        if (size < 0)
            return -size;
        start += (uint32_t)size;
    }
    for (; i < end; ++i, reference += 12) {
        const int32_t size = reference_size(reference);
        if (size < 0)
            return -size;
        mpd_sidx_entry *entry = entries + (i - begin);
        entry->start = (int64_t)start;
        start += (uint32_t)size;
        entry->end = (int64_t)(start - 1);
        entry->duration = mpd_be32(reference + 4);
    }
    return end == count ? MPD_INDEX_SUCCESS : validate_reference_tail(reference, count - end);
}

static int32_t read_sidx(const uint8_t *payload, int32_t length, int32_t box_end, int64_t range_start,
    mpd_sidx_header *header, mpd_sidx_entry *entries, int32_t capacity, int32_t max_subsegments,
    int32_t first, int32_t end_exclusive)
{
    if (length < 24 || payload[0] > 1)
        return MPD_INDEX_MALFORMED;

    int32_t fields_size = payload[0] == 1 ? 32 : 24;
    if (length < fields_size)
        return MPD_INDEX_MALFORMED;

    uint32_t timescale = mpd_be32(payload + 8);
    if (timescale == 0)
        return MPD_INDEX_MALFORMED;

    header->timescale = timescale;
    uint64_t first_offset;
    uint64_t earliest;
    if (fields_size == 32) {
        first_offset = mpd_be64(payload + 20);
        if (first_offset > INT64_MAX)
            return MPD_INDEX_MALFORMED;
        earliest = mpd_be64(payload + 12);
    } else {
        first_offset = mpd_be32(payload + 16);
        earliest = mpd_be32(payload + 12);
    }

    int32_t count = mpd_be16(payload + fields_size - 2);
    if (count > max_subsegments)
        return MPD_INDEX_LIMIT;

    int64_t media_start;
    if (!mpd_add_offset(range_start, (uint32_t)box_end, &media_start) ||
        !mpd_add_offset(media_start, first_offset, &media_start) ||
        earliest > INT64_MAX || count > (length - fields_size) / 12)
        return MPD_INDEX_MALFORMED;

    int32_t begin = first < count ? first : count;
    int32_t selected_end = end_exclusive < count ? end_exclusive : count;
    int32_t selected = selected_end - begin;
    header->count = selected;
    header->media_start = media_start;
    header->earliest_presentation_time = (int64_t)earliest;

    if (selected > capacity)
        return MPD_INDEX_CAPACITY;
    if (selected > 0 && !entries)
        return MPD_INDEX_MALFORMED;

    uint64_t start = (uint64_t)media_start;
    const uint8_t *reference = payload + fields_size;
    if ((uint64_t)count * INT32_MAX <= (uint64_t)INT64_MAX - start + 1)
        return read_bounded_references(reference, count, begin, selected_end, start, entries);
    for (int32_t i = 0; i < count; ++i, reference += 12) {
        const int32_t size = reference_size(reference);
        if (size < 0)
            return -size;
        if (start > INT64_MAX)
            return MPD_INDEX_MALFORMED;

        int64_t end;
        if (!mpd_add_offset((int64_t)start, size - 1, &end))
            return MPD_INDEX_MALFORMED;

        if ((uint32_t)(i - begin) < (uint32_t)selected) {
            mpd_sidx_entry *entry = entries + (i - begin);
            entry->start = (int64_t)start;
            entry->end = end;
            entry->duration = mpd_be32(reference + 4);
        }
        start = (uint64_t)end + 1;
    }

    return MPD_INDEX_SUCCESS;
}

static int32_t parse_sidx_window(const uint8_t *input, int32_t length, int64_t range_start,
    mpd_sidx_header *header, mpd_sidx_entry *entries, int32_t capacity, int32_t max_boxes,
    int32_t max_subsegments, int32_t first, int32_t end_exclusive)
{
    if (!input || length < 0)
        return MPD_INDEX_MISSING;
    if (length < 28 || range_start < 0)
        return classify_absent(input, length);
    if (!header || first < 0 || end_exclusive < first)
        return MPD_INDEX_MALFORMED;

    int32_t seen = 0;
    int32_t offset = 0;
    do {
        const uint8_t *box = input + offset;
        int32_t size;
        int32_t header_size;
        if (!mpd_box_header(box, length - offset, &size, &header_size))
            break;
        if (++seen > max_boxes)
            return MPD_INDEX_LIMIT;

        offset += size;
        if (mpd_be32(box + 4) == MPD_FOURCC('s', 'i', 'd', 'x')) {
            mpd_log_values(MPD_LOG_TRACE, "mov.sidx", "Found SIDX box", "window_offset", offset - size, "size", size);
            return read_sidx(box + header_size, size - header_size, offset, range_start, header,
                entries, capacity, max_subsegments, first, end_exclusive);
        }
    } while (length - offset >= 8);

    return classify_absent(input, length);
}

int32_t mpd_parse_sidx_window(const uint8_t *input, int32_t length, int64_t range_start,
    mpd_sidx_header *header, mpd_sidx_entry *entries, int32_t capacity, int32_t max_boxes,
    int32_t max_subsegments, int32_t first, int32_t end_exclusive)
{
    const int32_t status = parse_sidx_window(input, length, range_start, header, entries, capacity,
        max_boxes, max_subsegments, first, end_exclusive);
    if (status != MPD_INDEX_SUCCESS)
        return mpd_log_result(MPD_LOG_INDEX, status, MPD_LOG_DEBUG, "mov.sidx", "MP4 SIDX");
    mpd_log_values(entries ? MPD_LOG_DEBUG : MPD_LOG_TRACE, "mov.sidx", "Parsed SIDX index",
        "entries", header->count, "timescale", header->timescale);
    return status;
}

static bool fits_index_url(mpd_dash_location location, int32_t length)
{
    return location.offset >= 0 && location.length > 0 && location.length <= length &&
        location.offset <= length - location.length;
}

static int64_t common_index_divisor(int64_t first, int64_t second)
{
    while (second != 0) {
        const int64_t remainder = first % second;
        first = second;
        second = remainder;
    }
    return first;
}

static int32_t complete_segment_base_sidx(const mpd_dash_track_plan *base, const uint8_t *stored_urls,
    const uint8_t *input, int32_t length, int64_t file_offset, const mpd_dash_plan_options *options,
    mpd_sidx_entry *entries, int32_t entry_capacity, mpd_dash_plan_segment *segments, int32_t segment_capacity,
    mpd_dash_track_plan *result)
{
    if (!base || !result || !options || length < 0 || file_offset < 0 ||
        entry_capacity < 0 || (entry_capacity && !entries) || segment_capacity < 0 || (segment_capacity && !segments) ||
        options->first < 0 || options->last < 0 || (options->last && options->last < options->first) ||
        options->max_references <= 0 || options->max_declarations <= 0)
        return MPD_INDEX_MALFORMED;
    if (base->kind != MPD_DASH_ADDRESS_BASE)
        return MPD_INDEX_UNSUPPORTED;
    if (!input || length == 0 || base->index.length == 0)
        return MPD_INDEX_MISSING;
    if (!stored_urls || !fits_index_url(base->media, base->url_bytes) ||
        !fits_index_url(base->index, base->url_bytes) || base->timescale <= 0)
        return MPD_INDEX_MALFORMED;
    if (base->media.length != base->index.length ||
        !mpd_bytes_equal(stored_urls + base->media.offset, stored_urls + base->index.offset, (size_t)base->media.length))
        return MPD_INDEX_UNSUPPORTED;

    int64_t input_end;
    if (ckd_add(&input_end, file_offset, (int64_t)length - 1))
        return MPD_INDEX_MALFORMED;
    if (base->index.flags & MPD_DASH_LOCATION_RANGE) {
        const int64_t first = base->index.first_byte, last = base->index.last_byte;
        if (first < 0 || last < first)
            return MPD_INDEX_MALFORMED;
        if (first < file_offset || last > input_end)
            return MPD_INDEX_MISSING;
        input += first - file_offset;
        length = (int32_t)(last - first + 1);
        file_offset = first;
    }

    mpd_sidx_header header;
    const int32_t limit = options->max_declarations;
    const int32_t last = options->last ? options->last : INT32_MAX;
    const int32_t status = parse_sidx_window(input, length, file_offset, &header,
        entries, entry_capacity, limit, limit, 0, last);
    if (status != MPD_INDEX_SUCCESS)
        return status;

    const int32_t skip = options->first ? options->first - 1 : 0;
    const int32_t selected = header.count > skip ? header.count - skip : 0;
    if (selected > options->max_references)
        return MPD_INDEX_LIMIT;
    if (selected > segment_capacity)
        return MPD_INDEX_CAPACITY;

    mpd_dash_track_plan plan = *base;
    plan.segment_count = selected;
    const int64_t divisor = common_index_divisor(plan.timescale, header.timescale);
    const int64_t time_factor = plan.timescale / divisor;
    const int64_t offset_factor = (int64_t)header.timescale / divisor;
    if (ckd_mul(&plan.timescale, time_factor, (int64_t)header.timescale) ||
        ckd_mul(&plan.presentation_time_offset, plan.presentation_time_offset, offset_factor))
        return MPD_INDEX_LIMIT;

    if (selected > 0) {
        _BitInt(128) first_time = header.earliest_presentation_time;
        for (int32_t i = 0; i < skip; ++i) {
            first_time += entries[i].duration;
        }
        _BitInt(128) last_time = first_time;
        int64_t longest = entries[header.count - 1].duration;
        for (int32_t i = skip; i < header.count - 1; ++i) {
            const int64_t duration = entries[i].duration;
            last_time += duration;
            if (duration > longest)
                longest = duration;
        }
        if (last_time * time_factor > INT64_MAX || (_BitInt(128))longest * time_factor > INT64_MAX)
            return MPD_INDEX_LIMIT;

        int64_t time = (int64_t)(first_time * time_factor);
        for (int32_t i = 0;;) {
            const mpd_sidx_entry entry = entries[skip + i];
            mpd_dash_location resource = plan.media;
            resource.first_byte = entry.start;
            resource.last_byte = entry.end;
            resource.flags |= MPD_DASH_LOCATION_RANGE;
            const int64_t duration = entry.duration * time_factor;
            segments[i] = (mpd_dash_plan_segment){resource, (int64_t)skip + i + 1, time, duration};
            if (++i == selected)
                break;
            time += duration;
        }
    }
    *result = plan;
    return MPD_INDEX_SUCCESS;
}

int32_t mpd_dash_complete_segment_base_sidx_utf8(const mpd_dash_track_plan *base, const uint8_t *stored_urls,
    const uint8_t *input, int32_t length, int64_t file_offset, const mpd_dash_plan_options *options,
    mpd_sidx_entry *entries, int32_t entry_capacity, mpd_dash_plan_segment *segments, int32_t segment_capacity,
    mpd_dash_track_plan *result)
{
    const int32_t status = complete_segment_base_sidx(base, stored_urls, input, length, file_offset,
        options, entries, entry_capacity, segments, segment_capacity, result);
    if (status != MPD_INDEX_SUCCESS)
        return mpd_log_result(MPD_LOG_INDEX, status, MPD_LOG_DEBUG, "dash.index", "DASH SegmentBase SIDX");
    mpd_log_values(MPD_LOG_DEBUG, "dash.index", "Resolved DASH SegmentBase index",
        "segments", result->segment_count, "timescale", result->timescale);
    return status;
}
