#include "dash-live-internal.h"
#include "dash-xml-nesting.h"
#include "../mpd-utf8.h"
#include "../mpd-date-time.h"
#include "../mpd-bytes.h"
#include "../mpd-log-internal.h"

#include <stdckdint.h>


typedef _BitInt(128) wide_int;

static_assert(sizeof(mpd_dash_live_metadata) == 56, "DASH live metadata ABI");
static_assert(sizeof(mpd_dash_live_timing) == 72, "DASH live timing ABI");
static_assert(sizeof(mpd_dash_live_range) == 16, "DASH live range ABI");
#if UINTPTR_MAX == UINT64_MAX
static_assert(sizeof(mpd_dash_snapshot) == 128 && offsetof(mpd_dash_snapshot, max_depth) == 120,
    "DASH snapshot ABI");
#endif

typedef struct {
    const uint8_t *start;
    int32_t length;
} text_slice;

static bool literal(const uint8_t *value, const char *expected, int32_t length, bool fold)
{
    return mpd_match_ascii_prefix(value, (size_t)length, expected, (size_t)length, fold);
}

static text_slice trim_slice(text_slice text)
{
    const uint8_t *end = text.start + text.length;
    mpd_trim_utf8(&text.start, &end);
    text.length = (int32_t)(end - text.start);
    return text;
}

static bool digit(uint8_t c)
{
    return (unsigned)(c - '0') <= 9;
}

int32_t mpd_dash_parse_availability_offset_utf8(const uint8_t *source, int32_t length, int64_t *result)
{
    if (!source || length <= 0 || !result)
        return 0;

    text_slice text = trim_slice((text_slice){source, length});
    const uint8_t *cursor = text.start;
    const uint8_t *end = cursor + text.length;
    bool negative = cursor < end && *cursor == '-';
    if (cursor < end && (*cursor == '-' || *cursor == '+'))
        ++cursor;
    if (end - cursor == 3 && literal(cursor, "INF", 3, false)) {
        *result = negative ? INT64_MIN : INT64_MAX;
        return 1;
    }

    uint64_t significand = 0;
    int32_t significant_digits = 0;
    int64_t discarded_digits = 0, fractional_digits = 0;
    bool have_digit = false, have_point = false;
    for (; cursor < end; ++cursor) {
        if (*cursor == '.' && !have_point) {
            have_point = true;
            continue;
        }
        if (!digit(*cursor))
            break;
        have_digit = true;
        fractional_digits += have_point;
        unsigned d = *cursor - '0';
        if (significant_digits == 0 && d == 0)
            continue;
        if (significant_digits < 19) {
            significand = significand * 10 + d;
            ++significant_digits;
        } else {
            ++discarded_digits;
        }
    }
    if (!have_digit)
        return 0;

    int64_t exponent = 0;
    if (cursor < end && (*cursor == 'e' || *cursor == 'E')) {
        ++cursor;
        bool negative_exp = cursor < end && *cursor == '-';
        if (cursor < end && (*cursor == '-' || *cursor == '+'))
            ++cursor;
        const uint8_t *first = cursor;
        for (; cursor < end && digit(*cursor); ++cursor) {
            // Anything beyond the possible displacement of the input digits already saturates the result.
            if (exponent <= (int64_t)INT32_MAX + 32)
                exponent = exponent * 10 + (*cursor - '0');
        }
        if (cursor == first)
            return 0;
        if (negative_exp)
            exponent = -exponent;
    }
    if (cursor != end)
        return 0;

    int64_t places = 7 + exponent - fractional_digits + discarded_digits;
    if (significand == 0 || places <= -19) {
        *result = 0;
        return 1;
    }
    if (places > 18)
        return 0;
    while (places < 0) {
        significand /= 10;
        ++places;
    }
    while (places > 0) {
        if (significand > (uint64_t)(INT64_MAX - 1) / 10)
            return 0;
        significand *= 10;
        --places;
    }
    if (significand >= (uint64_t)INT64_MAX)
        return 0;

    *result = negative ? -(int64_t)significand : (int64_t)significand;
    return 1;
}

static bool root_valid(const mpd_dash_document *document, const mpd_xml_token *tokens, const mpd_xml_resolved *names)
{
    return document && tokens && names && document->source && document->source_length > 0 &&
        document->root >= 0 && document->root < document->token_count &&
        tokens[document->root].kind == MPD_XML_OPEN && names[document->root].namespace_id == 1 &&
        names[document->root].kind == MPD_DASH_MPD;
}

int32_t mpd_dash_read_live_metadata_utf8(const mpd_dash_document *document, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, mpd_dash_live_metadata *result)
{
    if (!result || !root_valid(document, tokens, names))
        return MPD_DASH_INVALID;

    enum { TYPE, START, PUBLISH, DEPTH, UPDATE, OFFSET, COMPLETE, DURATION };
    static const char *const fields[] = {
        "type", "availabilityStartTime", "publishTime", "timeShiftBufferDepth", "minimumUpdatePeriod",
        "availabilityTimeOffset", "availabilityTimeComplete", "mediaPresentationDuration"
    };
    static const uint8_t sizes[] = {4, 21, 11, 20, 19, 22, 24, 25};
    static_assert(sizeof fields / sizeof *fields == sizeof sizes, "DASH live attributes");

    mpd_dash_live_metadata metadata = {0};
    for (int32_t a = document->root + 1; a < document->token_count && tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
        if (names[a].namespace_id != 0)
            continue;
        int32_t offset = names[a].local_offset, size = names[a].local_length;
        if (offset < 0 || size <= 0 || offset > document->source_length || size > document->source_length - offset)
            return MPD_DASH_INVALID;
        int32_t field;
        for (field = 0; field < (int32_t)sizeof sizes; ++field) {
            if (size == sizes[field] && literal(document->source + offset, fields[field], size, false))
                break;
        }
        if (field == (int32_t)sizeof sizes)
            continue;
        int32_t value_offset = tokens[a].offset, length = tokens[a].length;
        if (value_offset < 0 || length < 0 || value_offset > document->source_length ||
            length > document->source_length - value_offset)
            return MPD_DASH_INVALID;

        text_slice value = trim_slice((text_slice){document->source + value_offset, length});
        uint8_t decoded[128];
        for (int32_t i = 0; i < value.length; ++i) {
            if (value.start[i] == '&') {
                int32_t count = mpd_decode_dash_xml_value_utf8(value.start, value.length, decoded, sizeof decoded, 1);
                value = count > 0 ? trim_slice((text_slice){decoded, count}) : (text_slice){decoded, 0};
                break;
            }
        }

        int64_t ticks;
        switch (field) {
        case TYPE:
            if (value.length == 7 && literal(value.start, "dynamic", 7, true))
                metadata.flags |= MPD_DASH_LIVE_DYNAMIC;
            break;
        case START:
            if (mpd_parse_iso_timestamp(value.start, value.start + value.length, true, &metadata.availability_start_utc_ticks))
                metadata.flags |= MPD_DASH_LIVE_AVAILABILITY_START;
            break;
        case PUBLISH:
            if (mpd_parse_iso_timestamp(value.start, value.start + value.length, true, &metadata.publish_utc_ticks))
                metadata.flags |= MPD_DASH_LIVE_PUBLISH_TIME;
            break;
        case DEPTH:
        case UPDATE:
        case DURATION:
            if (!mpd_dash_parse_duration_utf8(value.start, value.length, &ticks) || ticks < 0)
                break;
            if (field == DEPTH) {
                metadata.flags |= MPD_DASH_LIVE_BUFFER_DEPTH;
                metadata.buffer_depth_ticks = ticks;
            } else if (field == UPDATE) {
                metadata.flags |= MPD_DASH_LIVE_UPDATE_PERIOD;
                metadata.update_period_ticks = ticks;
            } else {
                metadata.flags |= MPD_DASH_LIVE_PRESENTATION_DURATION;
                metadata.presentation_duration_ticks = ticks;
            }
            break;
        case OFFSET:
            if (mpd_dash_parse_availability_offset_utf8(value.start, value.length, &metadata.availability_time_offset_ticks))
                metadata.flags |= MPD_DASH_LIVE_OFFSET;
            break;
        case COMPLETE:
            if ((value.length == 4 && literal(value.start, "true", 4, true)) ||
                (value.length == 1 && value.start[0] == '1'))
                metadata.flags |= MPD_DASH_LIVE_COMPLETE | MPD_DASH_LIVE_COMPLETE_VALUE;
            else if ((value.length == 5 && literal(value.start, "false", 5, true)) ||
                (value.length == 1 && value.start[0] == '0'))
                metadata.flags |= MPD_DASH_LIVE_COMPLETE;
            break;
        }
    }

    *result = metadata;
    return 0;
}

static text_slice without_bom(text_slice text)
{
    if (mpd_utf8_bom_size(text.start, text.length) != 0)
        return (text_slice){text.start + 3, text.length - 3};
    return text;
}

static bool same_input(const uint8_t *source, int32_t length, const mpd_dash_snapshot *previous, int32_t *raw_prefix)
{
    const text_slice current = without_bom((text_slice){source, length});
    const text_slice old = without_bom((text_slice){previous->input, previous->input_length});
    if (current.length != old.length)
        return false;
    if (current.start == old.start)
        return true;
    const size_t size = (size_t)current.length;
    const size_t prefix = mpd_matching_prefix(current.start, old.start, size);
    if (prefix == size)
        return true;
    // Equal raw and trimmed lengths mean that the BOM is present in both inputs or in neither.
    if (length == previous->input_length)
        *raw_prefix = (int32_t)prefix + (length - current.length);
    return false;
}

typedef struct {
    const void *bytes;
    size_t size;
} snapshot_region;

static bool snapshot_overlap(snapshot_region a, snapshot_region b)
{
    if (a.size == 0 || b.size == 0)
        return false;
    const uintptr_t start = (uintptr_t)a.bytes, other = (uintptr_t)b.bytes;
    return start <= other ? other - start < a.size : start - other < b.size;
}

static bool refresh_publish_time(const uint8_t *source, int32_t length, const mpd_dash_workspace *work,
    const mpd_dash_snapshot *previous, int32_t raw_prefix, mpd_dash_snapshot *current)
{
    const mpd_dash_document *old = &previous->document;
    if (!(previous->live.flags & MPD_DASH_LIVE_PUBLISH_TIME) ||
        previous->input_length != length || old->source != previous->input || old->source_length != length ||
        !root_valid(old, previous->tokens, previous->names) ||
        !work->tokens || !work->names || work->token_capacity < old->token_count || !work->nesting ||
        !work->scope || work->scope_capacity <= 0 ||
        old->track_count < 0 || work->track_capacity < old->track_count ||
        (work->track_capacity != 0 && !work->tracks) || (old->track_count != 0 && !previous->tracks) ||
        work->clean_capacity < 0 || (work->clean_capacity != 0 && !work->clean))
        return false;

    int32_t begin = 0, end = 0;
    for (int32_t a = old->root + 1; a < old->token_count && previous->tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
        const mpd_xml_resolved name = previous->names[a];
        if (name.namespace_id != 0 || name.local_length != 11 ||
            name.local_offset < 0 || name.local_offset > length - 11 ||
            !literal(old->source + name.local_offset, "publishTime", 11, false))
            continue;

        const mpd_xml_token token = previous->tokens[a];
        if (token.offset <= 0 || token.length <= 0 || token.offset >= length - token.length)
            return false;
        begin = token.offset;
        end = begin + token.length;
        break;
    }

    int64_t ticks;
    if (!begin || !mpd_parse_iso_timestamp(source + begin, source + end, true, &ticks) ||
        (raw_prefix >= 0 ? raw_prefix < begin : mpd_matching_prefix(source, old->source, (size_t)begin) != (size_t)begin) ||
        mpd_matching_prefix(source + end, old->source + end, (size_t)(length - end)) != (size_t)(length - end))
        return false;

    // The old record offsets still apply. Copy the records without using namespace scratch.
    const size_t token_bytes = (size_t)old->token_count * sizeof(*work->tokens);
    const size_t name_bytes = (size_t)old->token_count * sizeof(*work->names);
    const size_t track_bytes = (size_t)old->track_count * sizeof(*work->tracks);
    const snapshot_region inputs[] = {
        {previous->tokens, token_bytes}, {previous->names, name_bytes}, {previous->tracks, track_bytes},
        {source, (size_t)length}
    };
    void *const outputs[] = {work->tokens, work->names, work->tracks};
    for (int32_t i = 0; i < 3; ++i) {
        const snapshot_region output = {outputs[i], inputs[i].size};
        for (int32_t j = 0; j < 4; ++j) {
            if ((i != j || output.bytes != inputs[j].bytes) && snapshot_overlap(output, inputs[j]))
                return false;
        }
        for (int32_t j = 0; j < i; ++j) {
            if (snapshot_overlap(output, (snapshot_region){outputs[j], inputs[j].size}))
                return false;
        }
    }

    for (int32_t i = 0; i < 3; ++i) {
        if (inputs[i].size != 0 && outputs[i] != inputs[i].bytes)
            __builtin_memcpy(outputs[i], inputs[i].bytes, inputs[i].size);
    }
    current->document = *old;
    current->document.source = source;
    current->live = previous->live;
    current->live.publish_utc_ticks = ticks;
    return true;
}

static int32_t read_snapshot(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const mpd_dash_snapshot *previous, uint32_t mode,
    const dash_xml_projection *projection, bool *characters_valid, mpd_dash_snapshot *result)
{
    if (!source || length <= 0 || max_items <= 0 || !workspace || workspace->max_depth <= 0 || !result)
        return MPD_DASH_INVALID;

    const bool comparable = previous && previous->input && previous->input_length > 0 &&
        previous->max_items == max_items && previous->max_depth == workspace->max_depth &&
        (previous->live.reserved & ~snapshot_content_tags) == mode;
    int32_t raw_prefix = -1;
    if (comparable && same_input(source, length, previous, &raw_prefix)) {
        *result = *previous;
        return MPD_DASH_SNAPSHOT_REUSED;
    }

    mpd_dash_snapshot current = {
        .input = source,
        .tokens = workspace->tokens,
        .names = workspace->names,
        .tracks = workspace->tracks,
        .input_length = length,
        .max_items = max_items,
        .max_depth = workspace->max_depth
    };
    if (comparable && refresh_publish_time(source, length, workspace, previous, raw_prefix, &current)) {
        *result = current;
        return 0;
    }
    uint32_t content_flags = 0;
    const bool sparse = mode == sparse_snapshot_tag || mode == buffered_sparse_tag;
    int32_t status = dash_read_snapshot_document(source, length, max_items, workspace, projection, sparse,
        characters_valid, &content_flags, &current.document);
    if (status < 0)
        return status;
    status = mpd_dash_read_live_metadata_utf8(&current.document, current.tokens, current.names, &current.live);
    if (status < 0)
        return status;

    current.live.reserved = mode | content_flags;
    *result = current;
    return 0;
}

static int32_t log_snapshot(int32_t status, const mpd_dash_snapshot *result)
{
    if (status < 0)
        return mpd_log_result(MPD_LOG_DASH, status, MPD_LOG_DEBUG, "dash", "DASH snapshot");
    const char *event = status == MPD_DASH_SNAPSHOT_REUSED ? "Reusing DASH snapshot" : "Parsed DASH snapshot";
    mpd_log_values(MPD_LOG_DEBUG, "dash", event, "tracks", result->document.track_count,
        "bytes", result->document.source_length);
    return status;
}

int32_t mpd_dash_read_snapshot_utf8(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const mpd_dash_snapshot *previous, mpd_dash_snapshot *result)
{
    const int32_t status = read_snapshot(source, length, max_items, workspace, previous, 0, NULL, NULL, result);
    return log_snapshot(status, result);
}

int32_t mpd_dash_read_sparse_snapshot_utf8(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const mpd_dash_snapshot *previous, mpd_dash_snapshot *result)
{
    const int32_t status = read_snapshot(source, length, max_items, workspace, previous, sparse_snapshot_tag, NULL, NULL, result);
    return log_snapshot(status, result);
}

int32_t dash_read_projected_xml_snapshot(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const dash_xml_projection *projection, bool *characters_valid,
    mpd_dash_snapshot *result)
{
    return read_snapshot(source, length, max_items, workspace, NULL,
        projection->sparse ? timeline_snapshot_tag : 0, projection, characters_valid, result);
}

int32_t dash_read_buffered_source_snapshot(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, bool sparse, bool *characters_valid, mpd_dash_snapshot *result)
{
    return read_snapshot(source, length, max_items, workspace, NULL, sparse ? buffered_sparse_tag : 0,
        NULL, characters_valid, result);
}

// Exact signed scaling rounded toward the window's interior. Splitting the
// factors leaves only 64-bit division in the freestanding build.
static wide_int scaled_wall_time(int64_t elapsed, int64_t start, int64_t adjustment, int64_t scale, bool round_up)
{
    int64_t ticks, product;
    if (!ckd_sub(&ticks, elapsed, start) && !ckd_add(&ticks, ticks, adjustment) &&
        !ckd_mul(&product, ticks, scale)) {
        const int64_t remainder = product % mpd_ticks_per_second;
        return product / mpd_ticks_per_second + (remainder > 0 && round_up) - (remainder < 0 && !round_up);
    }

    int64_t whole = elapsed / mpd_ticks_per_second - start / mpd_ticks_per_second + adjustment / mpd_ticks_per_second;
    int64_t fraction = elapsed % mpd_ticks_per_second - start % mpd_ticks_per_second + adjustment % mpd_ticks_per_second;
    whole += fraction / mpd_ticks_per_second;
    fraction %= mpd_ticks_per_second;
    int64_t small = fraction * (scale % mpd_ticks_per_second);
    wide_int value = (wide_int)whole * scale + fraction * (scale / mpd_ticks_per_second) + small / mpd_ticks_per_second;
    int64_t remainder = small % mpd_ticks_per_second;
    return value + (remainder > 0 && round_up) - (remainder < 0 && !round_up);
}

static int64_t lower_segment(wide_int first_end, wide_int last_end, int64_t duration, int64_t count, wide_int bound)
{
    if (bound <= first_end)
        return 0;
    if (last_end < bound)
        return count;
    wide_int delta = bound - first_end;
    if (delta <= UINT64_MAX) {
        uint64_t step = (uint64_t)duration, distance = (uint64_t)delta;
        return (int64_t)(distance / step + (distance % step != 0));
    }
    int64_t lo = 1, hi = count - 1;
    while (lo < hi) {
        int64_t middle = lo + (hi - lo) / 2;
        if (first_end + (wide_int)middle * duration < bound)
            lo = middle + 1;
        else
            hi = middle;
    }
    return lo;
}

static bool valid_live_timing(const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing)
{
    return metadata && timing && timing->timescale > 0 && timing->period_start_ticks >= 0 &&
        timing->now_utc_ticks >= 0 && timing->now_utc_ticks <= mpd_max_utc_ticks &&
        (timing->flags & ~MPD_DASH_LIVE_EFFECTIVE_OFFSET) == 0;
}

static int32_t initialize_live_filter(const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing,
    bool numbered, dash_live_filter *filter)
{
    if ((metadata->flags & (MPD_DASH_LIVE_DYNAMIC | MPD_DASH_LIVE_AVAILABILITY_START)) !=
        (MPD_DASH_LIVE_DYNAMIC | MPD_DASH_LIVE_AVAILABILITY_START))
        return MPD_DASH_LIVE_UNTIMED;
    if (metadata->availability_start_utc_ticks < 0 || metadata->availability_start_utc_ticks > mpd_max_utc_ticks ||
        ((metadata->flags & MPD_DASH_LIVE_BUFFER_DEPTH) != 0 && metadata->buffer_depth_ticks < 0))
        return MPD_DASH_INVALID;
    if (numbered && (timing->numbered_count < 0 ||
        (timing->numbered_count > 0 && timing->numbered_duration <= 0)))
        return MPD_DASH_INVALID;

    int64_t elapsed = timing->now_utc_ticks - metadata->availability_start_utc_ticks;
    bool finite_buffer = (metadata->flags & MPD_DASH_LIVE_BUFFER_DEPTH) != 0;
    int64_t offset = (timing->flags & MPD_DASH_LIVE_EFFECTIVE_OFFSET) != 0
        ? timing->availability_time_offset_ticks
        : ((metadata->flags & MPD_DASH_LIVE_OFFSET) != 0 ? metadata->availability_time_offset_ticks : 0);
    if (offset == INT64_MIN)
        return 0;
    bool unbounded = offset == INT64_MAX;
    wide_int upper = unbounded ? 0 :
        scaled_wall_time(elapsed, timing->period_start_ticks, offset, timing->timescale, false);
    wide_int earliest = scaled_wall_time(finite_buffer ? elapsed : 0, timing->period_start_ticks,
                                         finite_buffer ? -metadata->buffer_depth_ticks : 0, timing->timescale, true);
    if (!unbounded && upper < earliest)
        return 0;

    *filter = (dash_live_filter){
        // Adding PTO preserves both boundary comparisons and run ordering.
        // The scaled wall values and an int64_t PTO fit in wide_int.
        .earliest = earliest + timing->presentation_time_offset,
        .upper = unbounded ? 0 : upper + timing->presentation_time_offset,
        .unbounded = unbounded
    };
    return DASH_LIVE_FILTER_ACTIVE;
}

int32_t dash_prepare_live_filter(const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing,
    dash_live_filter *filter)
{
    if (!valid_live_timing(metadata, timing))
        return MPD_DASH_INVALID;
    return initialize_live_filter(metadata, timing, false, filter);
}

int32_t dash_filter_live_run(dash_live_filter *filter, mpd_dash_timeline_run row, mpd_dash_live_range *available)
{
    if (row.count == 0)
        return 0;
    const int64_t preceding = filter->preceding;
    if (row.count < 0 || row.duration < 0 || row.count > INT64_MAX - preceding)
        return MPD_DASH_INVALID;
    wide_int first_end = (wide_int)row.time + row.duration;
    if (preceding != 0 && first_end < filter->previous_end)
        return MPD_DASH_INVALID;
    if (row.count == 1) {
        filter->previous_end = first_end;
        filter->preceding = preceding + 1;
        if (first_end < filter->earliest || (!filter->unbounded && first_end > filter->upper))
            return 0;
        *available = (mpd_dash_live_range){preceding + 1, preceding + 1};
        return 1;
    }
    wide_int last_end = first_end + (wide_int)(row.count - 1) * row.duration;
    filter->previous_end = last_end;
    filter->preceding = preceding + row.count;

    if (last_end < filter->earliest || (!filter->unbounded && first_end > filter->upper))
        return 0;
    int64_t first = lower_segment(first_end, last_end, row.duration, row.count, filter->earliest);
    int64_t end = filter->unbounded || last_end <= filter->upper ? row.count :
        lower_segment(first_end, last_end, row.duration, row.count, filter->upper + 1);
    if (end <= first)
        return 0;
    *available = (mpd_dash_live_range){preceding + first + 1, preceding + end};
    return 1;
}

int32_t mpd_dash_live_window(const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing,
    const mpd_dash_timeline_run *runs, int32_t run_count, mpd_dash_live_range *result)
{
    if (!result || run_count < 0 || (run_count > 0 && !runs) || !valid_live_timing(metadata, timing))
        return MPD_DASH_INVALID;

    *result = (mpd_dash_live_range){0};
    dash_live_filter filter;
    int32_t status = initialize_live_filter(metadata, timing, run_count == 0, &filter);
    if (status != DASH_LIVE_FILTER_ACTIVE)
        return status;

    if (run_count == 0) {
        if (timing->numbered_count <= 0)
            return 0;
        const mpd_dash_timeline_run numbered = {timing->numbered_start_time, timing->numbered_duration,
            timing->numbered_count};
        status = dash_filter_live_run(&filter, numbered, result);
        return status < 0 ? status : 0;
    }

    mpd_dash_live_range selected = {0};
    for (int32_t i = 0; i < run_count; ++i) {
        mpd_dash_live_range available;
        status = dash_filter_live_run(&filter, runs[i], &available);
        if (status < 0)
            return status;
        if (status > 0) {
            if (selected.first == 0)
                selected.first = available.first;
            selected.last = available.last;
        }
    }
    *result = selected;
    return 0;
}
