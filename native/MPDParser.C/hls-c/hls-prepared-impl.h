// Source-side implementation included only by the prepared HLS unit.

static_assert(sizeof(mpd_hls_prepared_media_source) == 152 &&
    sizeof(mpd_hls_prepared_packed_media_source) == 2920, "HLS prepared source ABI");
enum {
    source_direct_declarations = 1, source_context_supplied = 2, source_scan_during_visit = 4,
    source_retry_declarations = 1
};

#include "hls-source-declarations.h"

typedef struct {
    int64_t first, skipped;
    int32_t segments;
    bool stop_after_rows;
} source_history_window;

typedef struct {
    const mpd_hls_stream_history *source;
    hls_source_expansion *expansion;
} source_history;

typedef struct {
    live_media_visit media;
    const source_history *history;
    const source_history_window *window;
    mpd_hls_live_segment retained_part;
    bool scan_source;
} source_media_visit;

typedef struct {
    const mpd_hls_seekable_source *source;
    hls_source_expansion *expansion;
    const uint8_t *block;
    int32_t block_length;
    int32_t fetched, buffered, consumed, retained, borrowed, longest_media;
    bool pending_uri, declaration_capacity, raw_validated;
} hls_source_reader;

static bool source_overlap(const uint8_t *a, int32_t a_size, const uint8_t *b, int32_t b_size)
{
    const uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return a_size > 0 && b_size > 0 && (x <= y ? y - x < (uint32_t)a_size : x - y < (uint32_t)b_size);
}

static bool valid_seekable_source(const mpd_hls_seekable_source *source)
{
    return source && source->read_at && source->length > 0 && source->window_capacity > 0 && source->window &&
        valid_buffer(source->retained, source->retained_capacity) &&
        !source_overlap(source->window, source->window_capacity, source->retained, source->retained_capacity);
}

static bool valid_source_expansion(const mpd_hls_seekable_source *source,
    const mpd_hls_source_variable_workspace *work)
{
    int32_t variable_bytes;
    if (!work || ckd_mul(&variable_bytes, work->variables.variable_capacity, sizeof(mpd_hls_variable)))
        return false;
    const uint8_t *buffers[] = {source->window, source->retained,
        (const uint8_t *)work->variables.variables, work->variables.query_values, work->definitions, work->block};
    const int32_t capacities[] = {source->window_capacity, source->retained_capacity,
        variable_bytes, work->variables.query_capacity, work->definition_capacity, work->block_capacity};
    for (size_t i = 2; i < sizeof buffers / sizeof *buffers; ++i) {
        if (!valid_buffer(buffers[i], capacities[i]))
            return false;
        for (size_t j = 0; j < i; ++j) {
            if (source_overlap(buffers[i], capacities[i], buffers[j], capacities[j]))
                return false;
        }
    }
    return true;
}

static hls_source_expansion make_source_expansion(const uint8_t *effective_url, int32_t url_length,
    const mpd_hls_variable_options *options, const mpd_hls_source_variable_workspace *workspace)
{
    hls_source_expansion expansion = {.workspace = workspace};
    if (options)
        expansion.options = *options;
    expansion.options.effective_url = effective_url;
    expansion.options.effective_url_length = url_length;
    return expansion;
}

// Only the freshly read suffix can complete the carried partial line. The
// returned block stays valid until the caller requests the next one.
static int32_t next_source_block(hls_source_reader *reader, const uint8_t **begin, const uint8_t **end)
{
    const mpd_hls_seekable_source *source = reader->source;
    if (reader->fetched == source->length)
        return 0;
    uint8_t *window = source->window;
    reader->buffered -= reader->consumed;
    for (int32_t i = 0; i < reader->buffered; ++i)
        window[i] = window[reader->consumed + i];

    for (;;) {
        int32_t count = source->window_capacity - reader->buffered;
        if (count == 0)
            return MPD_HLS_CAPACITY;
        if (count > source->length - reader->fetched)
            count = source->length - reader->fetched;
        const int32_t start = reader->buffered;
        const int32_t read = source->read_at(source->context, reader->fetched, window + start, count);
        if (read <= 0 || read > count)
            return MPD_HLS_INVALID;
        reader->buffered += read;
        reader->fetched += read;

        int32_t complete = reader->buffered;
        if (reader->fetched < source->length) {
            while (complete > start && window[complete - 1] != '\n')
                --complete;
            if (complete == start)
                continue;
        }
        reader->consumed = complete;
        const bool first = reader->buffered == reader->fetched;
        reader->block = window;
        reader->block_length = complete;
        if (reader->expansion) {
            const int32_t status = hls_expand_source_block(reader->expansion, first, reader->raw_validated, window, complete,
                &reader->block, &reader->block_length);
            if (status < 0)
                return status;
        }
        *begin = first ? mpd_skip_utf8_bom(reader->block, reader->block_length) : reader->block;
        *end = reader->block + reader->block_length;
        return 1;
    }
}

typedef struct {
    int32_t markers;
    bool header, started, utf8, requires_contiguous;
} hls_source_scan;

static bool source_block_requires_contiguous(const uint8_t *begin, const uint8_t *end, bool expanded, bool allow_delta)
{
    const uint8_t *cursor = begin, *skip_search = begin;
    while ((cursor = mpd_find_either_byte(cursor, end, expanded ? '#' : '{', '#')) < end) {
        const uint8_t *marker = cursor++;
        if (*marker == '{') {
            if (cursor < end && *cursor == '$')
                return true;
            continue;
        }
        const size_t remaining = (size_t)(end - marker);
        if (!expanded && mpd_match_ascii_prefix(marker, remaining, "#EXT-X-DEFINE", 13, false))
            return true;
        if (allow_delta || marker < skip_search || !mpd_match_ascii_prefix(marker, remaining, "#EXT-X-SKIP:", 12, false))
            continue;
        const uint8_t *start = marker;
        while (start > begin && start[-1] != '\n')
            --start;
        if (mpd_skip_utf8_space(start, marker) == marker)
            return true;
        // A nonblank prefix precludes SKIP on this line. Variable markers
        // can still occur after it, so continue scanning for those.
        skip_search = mpd_find_either_byte(cursor, end, '\n', '\n');
    }
    return false;
}

static void inspect_source_block(hls_source_scan *scan, const uint8_t *begin, const uint8_t *end,
    bool expanded, bool allow_delta)
{
    if (!scan->started) {
        const uint8_t *trimmed = mpd_skip_utf8_space(begin, end);
        if (trimmed != end) {
            scan->started = true;
            scan->header = mpd_match_ascii_prefix(trimmed, (size_t)(end - trimmed), "#extm3u", 7, true);
        }
    }
    if (scan->utf8 && !expanded)
        scan->utf8 = media_utf8_valid(begin, end);
    if (!(scan->markers & HLS_PLAYLIST_HAS_TARGET))
        scan->markers |= mpd_hls_playlist_markers(begin, (int32_t)(end - begin));
    if (!scan->utf8 || scan->requires_contiguous)
        return;

    scan->requires_contiguous = source_block_requires_contiguous(begin, end, expanded, allow_delta);
}

static int32_t finish_seekable_scan(const hls_source_scan *scan)
{
    if (!scan->header)
        return MPD_HLS_INVALID;
    if (!(scan->markers & HLS_PLAYLIST_HAS_TARGET) && (scan->markers & MPD_HLS_CLASSIFY_MASTER))
        return MPD_HLS_MEDIA_UNSUPPORTED;
    if (!scan->utf8)
        return MPD_HLS_INVALID;
    return scan->requires_contiguous ? MPD_HLS_MEDIA_UNSUPPORTED : 0;
}

static int32_t retain_source_text(hls_source_reader *reader, const uint8_t **text, int32_t length)
{
    const mpd_hls_seekable_source *source = reader->source;
    uint8_t *arena = source->retained;
    // Keep older declarations alive, with a fixed comparison budget for
    // repeating text. Lengths at the end of each entry allow a backward walk.
    enum { recent_texts = 32 };
    for (int32_t i = reader->retained, examined = 0; i > 0 && examined < recent_texts; ++examined) {
        int32_t stored;
        i -= (int32_t)sizeof stored;
        __builtin_memcpy(&stored, arena + i, sizeof stored);
        i -= stored;
        if (stored == length && mpd_bytes_equal(arena + i, *text, (size_t)length)) {
            *text = arena + i;
            return 0;
        }
    }
    if (length > source->retained_capacity - reader->retained - reader->borrowed - (int32_t)sizeof length)
        return MPD_HLS_CAPACITY;
    uint8_t *stored = arena + reader->retained;
    __builtin_memcpy(stored, *text, (size_t)length);
    __builtin_memcpy(stored + length, &length, sizeof length);
    reader->retained += (int32_t)sizeof length + length;
    *text = stored;
    return 0;
}

// Zero means the whole batch still refers to the window. On error, count
// contains the accepted prefix, which can still contain retained events.
static int32_t retain_source_events(hls_source_reader *reader, hls_media_event *events, int32_t *count, bool measure_urls, bool direct_declarations)
{
    mpd_profile_work(measure_urls ? "retain.measure" : "retain.read", *count);
    mpd_profile_work(direct_declarations ? "retain.direct" : "retain.inspect", *count);
    bool retained = false;
    for (int32_t i = 0; i < *count; ++i) {
        hls_media_event *event = events + i;
        const uint8_t *text = reader->block + event->start;
        mpd_profile_work("retain.visit", event->length);
        switch (event->kind) {
        case MPD_HLS_EVENT_OTHER: {
            if (direct_declarations ||
                mpd_match_ascii_prefix(text, (size_t)event->length, "#EXT-X-PART:", 12, false)) {
                mpd_profile_work(direct_declarations ? "retain.bypass" : "retain.part", event->length);
                break;
            }
            hls_snapshot_tag tag;
            if (hls_read_snapshot_with_decimal(text, event->length, false, &tag, NULL) <= MPD_HLS_TAG_NONE) {
                mpd_profile_work("retain.ignored", event->length);
                break;
            }
            [[fallthrough]];
        }
        case MPD_HLS_EVENT_PLAYLIST_TYPE: {
#if defined(MPD_CORPUS_WORK)
            const int32_t before = reader->retained;
            mpd_profile_work(event->kind == MPD_HLS_EVENT_OTHER ? "retain.declaration" : "retain.type", event->length);
#endif
            const int32_t status = retain_source_text(reader, &text, event->length);
            if (status < 0) {
                mpd_profile_work("retain.failed", event->length);
                mpd_profile_work("retain.unvisited", *count - i - 1);
                *count = i;
                reader->declaration_capacity = event->kind == MPD_HLS_EVENT_OTHER && status == MPD_HLS_CAPACITY;
                return status;
            }
            mpd_profile_work(before == reader->retained ? "retain.reused" : "retain.copied", event->length);
            event->start = INT32_MIN + (int32_t)(text - reader->source->retained);
            retained = true;
            break;
        }
        case MPD_HLS_EVENT_MEDIA_URI:
            mpd_profile_work("retain.uri", event->length);
            if (measure_urls && event->length > reader->longest_media) {
                mpd_profile_work("retain.longest", event->length);
                reader->longest_media = event->length;
            }
            break;
        default:
            mpd_profile_work("retain.pass", event->length);
            break;
        }
    }
    mpd_profile_work(retained ? "retain.retained" : "retain.window", *count);
    return retained;
}

enum { borrowed_reference_limit = 2 * compact_url_cache + 16 };

typedef struct {
    mpd_hls_live_text *slot;
    const uint8_t *start, *end;
    bool carried;
} hls_borrowed_text;

typedef struct {
    const uint8_t *bytes;
    int32_t length;
} hls_source_copy;

// Metadata grows from the start of retained. Keep only the slices still
// reachable from the parser at the other end, before the input window moves.
[[gnu::noinline]] static int32_t preserve_source_texts(hls_source_reader *reader,
    mpd_hls_live_text *const *slots, int32_t slot_count)
{
    const mpd_hls_seekable_source *source = reader->source;
    const uintptr_t window = (uintptr_t)reader->block;
    const int32_t high = source->retained_capacity;
    const uintptr_t tail = (uintptr_t)source->retained + (uint32_t)(high - reader->borrowed);
    hls_borrowed_text refs[borrowed_reference_limit];
    int32_t count = 0;
    for (int32_t i = 0; i < slot_count; ++i) {
        mpd_hls_live_text *slot = slots[i];
        if (!slot || slot->length <= 0)
            continue;
        const uintptr_t bytes = (uintptr_t)slot->bytes;
        const bool carried = bytes - tail < (uint32_t)reader->borrowed;
        if (!carried && bytes - window >= (uint32_t)reader->block_length)
            continue;
        const uint8_t *end = slot->bytes + slot->length;
        int32_t pos = count++;
        // Moving the carried regions high to low cannot overwrite any lower
        // live region. Order by end so an enclosing KEY or MAP precedes all
        // cached URI slices it contains.
        while (pos > 0 && (carried != refs[pos - 1].carried ? carried :
            (uintptr_t)end > (uintptr_t)refs[pos - 1].end)) {
            refs[pos] = refs[pos - 1];
            --pos;
        }
        refs[pos] = (hls_borrowed_text){slot, slot->bytes, end, carried};
    }
    uint8_t *const arena = source->retained;
    if (count != 0 && !arena)
        return MPD_HLS_CAPACITY;

    int32_t limit = high, copies = 0;
    hls_source_copy stored[borrowed_reference_limit];
    for (int32_t i = 0; i < count;) {
        const uint8_t *start = refs[i].start, *end = refs[i].end;
        const bool carried = refs[i].carried;
        int32_t next = i + 1;
        while (next < count && refs[next].carried == carried && (uintptr_t)refs[next].end > (uintptr_t)start) {
            // Same region. Keep the parent and all nested views together.
            if (refs[next].start < start)
                start = refs[next].start;
            ++next;
        }
        const int32_t length = (int32_t)(end - start);
        const uint8_t *destination = NULL;
        for (int32_t j = 0; j < copies; ++j) {
            if (stored[j].length == length && mpd_bytes_equal(start, stored[j].bytes, (size_t)length)) {
                destination = stored[j].bytes;
                break;
            }
        }
        if (!destination) {
            if (length > limit - reader->retained)
                return MPD_HLS_CAPACITY;
            limit -= length;
            uint8_t *const target = arena + limit;
            if (target != start) {
                for (int32_t j = length; j > 0; --j)
                    target[j - 1] = start[j - 1];
            }
            destination = target;
            stored[copies++] = (hls_source_copy){target, length};
        }
        for (; i < next; ++i)
            refs[i].slot->bytes = destination + (refs[i].start - start);
    }
    reader->borrowed = high - limit;
    return 0;
}

[[gnu::noinline]] static int32_t preserve_source_playback(hls_source_reader *reader, live_state *state)
{
    mpd_hls_live_text *slots[compact_url_cache];
    for (int32_t i = 0; i < compact_url_cache; ++i)
        slots[i] = state->references.entries + i;
    return preserve_source_texts(reader, slots, compact_url_cache);
}

static int32_t preserve_pending_part_urls(const live_media_visit *visit)
{
    const mpd_hls_stream_row_workspace *rows = visit->rows;
    for (int32_t i = 0; i < visit->pending; ++i) {
        mpd_hls_live_text *url = &rows->parts[i].url;
        uint8_t *saved = rows->part_urls + (size_t)i * (size_t)rows->url_capacity;
        if (url->bytes == saved)
            continue;
        if (url->length > rows->url_capacity)
            return MPD_HLS_CAPACITY;
        __builtin_memcpy(saved, url->bytes, (size_t)url->length);
        url->bytes = saved;
    }
    return 0;
}

// Source-only signed offsets identify retained text. The ordinary consumers
// see one buffer and nonnegative offsets, as in the contiguous path.
static inline int32_t next_source_group(hls_media_event *events, int32_t count, const hls_source_reader *reader,
    const uint8_t **bytes)
{
    const bool retained = events[0].start < 0;
    int32_t end = 1;
    while (end < count && (events[end].start < 0) == retained)
        ++end;
    *bytes = retained ? reader->source->retained : reader->block;
    if (retained) {
        for (int32_t i = 0; i < end; ++i)
            events[i].start -= INT32_MIN;
    }
    return end;
}

static int32_t retain_source_prefix(live_state *state, source_media_visit *visit);
static bool source_workspaces_overlap(const mpd_hls_seekable_source *first, const mpd_hls_seekable_source *second);

static int32_t read_seekable_media_events(live_state *state, const mpd_hls_seekable_source *source,
    hls_source_expansion *expansion, const uint8_t *effective_url, int32_t url_length)
{
    source_media_visit *visit = (source_media_visit *)state->visit;
    const bool delta = visit && visit->history;
    const bool header_required = delta || (visit && visit->window);
    source_declaration_visit *declarations = visit && visit->media.declarations ? visit->media.declarations->context : NULL;
    const bool unprepared_visit = visit && visit->scan_source;
    const bool scan_source = delta || declarations || unprepared_visit;
    // Prepared playback reuses the UTF-8 validation of the unchanged source.
    const hls_source_reader initial = {.source = source, .expansion = expansion, .raw_validated = !scan_source};
    hls_source_reader reader = initial;
    // History playback can overwrite a shared input window before we replay the update.
    const bool rewind = delta && (expansion || visit->history->expansion ||
        source_workspaces_overlap(source, &visit->history->source->prepared->source));
    hls_media_event events[media_event_batch_capacity];
    const uint8_t *cursor, *end;
    int32_t status = 0, header = 0, index = 0;
    state->source_header = !header_required;
    while (header_required && header == 0 && (status = next_source_block(&reader, &cursor, &end)) > 0) {
        while (header == 0 && cursor < end) {
            const int32_t count = mpd_hls_read_media_event_batch(reader.block, end, &cursor,
                &reader.pending_uri, events, media_event_batch_capacity);
            header = hls_source_kernels.read_header(state, reader.block, events, index, count);
            index += count;
        }
        if (delta && header >= 0 && state->output.removed_date_ranges.bytes &&
            !owns_text(state, state->output.removed_date_ranges)) {
            status = own_text(state, &state->output.removed_date_ranges);
            if (status < 0)
                return status;
        }
    }
    if (status < 0)
        return status;
    if (header < 0)
        return header;
    if (delta && state->skip_event < 0)
        return MPD_HLS_MEDIA_UNSUPPORTED;
    int32_t history_end = 0;
    if (visit && visit->window) {
        const source_history_window *window = visit->window;
        if (window->first < state->output.media_sequence)
            return MPD_HLS_LIVE_STALE;
        const int64_t first = window->first - state->output.media_sequence;
        if (window->skipped > 0 && (first >= window->segments || window->skipped > window->segments - first))
            return MPD_HLS_LIVE_MISSING_HISTORY;
        if (window->stop_after_rows) {
            if (window->skipped == 0)
                return 0;
            history_end = (int32_t)(first + window->skipped);
        }
    }
    status = hls_source_kernels.prepare_media(state, effective_url, url_length);
    if (status < 0)
        return status;
    if (delta) {
        status = retain_source_prefix(state, visit);
        if (status < 0)
            return status;
    }

    index = 0;
    if (!rewind && reader.consumed > 0 && reader.buffered == reader.fetched) {
        // Header inspection never wrote to this first window.
        cursor = mpd_skip_utf8_bom(reader.block, reader.block_length);
        end = reader.block + reader.block_length;
        reader.pending_uri = false;
        status = 1;
    } else {
        reader = initial;
        status = next_source_block(&reader, &cursor, &end);
    }
    hls_source_scan scan = {.utf8 = true};
    while (status > 0) {
        const bool refill = reader.fetched < source->length;
        if (scan_source) {
            inspect_source_block(&scan, cursor, end, expansion != NULL, delta);
            if (!scan.utf8 || (unprepared_visit && scan.started && !scan.header))
                return MPD_HLS_INVALID;
            if (scan.requires_contiguous)
                return MPD_HLS_MEDIA_UNSUPPORTED;
        }
        if (declarations) {
            declarations->block_offset = reader.fetched - reader.buffered;
            declarations->block_length = reader.block_length;
        }
        while (cursor < end) {
            int32_t count = mpd_hls_read_media_event_batch(reader.block, end, &cursor,
                &reader.pending_uri, events, media_event_batch_capacity);
            int32_t remaining = history_end - state->output.segment_count;
            // Event batches can extend past the last retained segment.
            if (remaining > 0 && remaining <= count) {
                for (int32_t i = 0; i < count; ++i) {
                    if (events[i].kind == MPD_HLS_EVENT_MEDIA_URI && --remaining == 0) {
                        count = i + 1;
                        break;
                    }
                }
            }
            // Views into the last window stay valid through finalization.
            const int32_t prepared = refill
                ? retain_source_events(&reader, events, &count, false, state->own_source_declarations) : 0;
            if (prepared < 0)
                return prepared;
            for (int32_t i = 0; i < count;) {
                const uint8_t *bytes = reader.block;
                const int32_t group = prepared == 0 ? count : next_source_group(events + i, count - i, &reader, &bytes);
                const int32_t read = hls_source_kernels.read_events(state, bytes, events + i, index, group);
                if (read < 0)
                    return read;
                i += group;
                index += group;
            }
            if (history_end > 0 && state->output.segment_count == history_end)
                return 0;
        }
        if (refill && state->references.next != 0) {
            status = preserve_source_playback(&reader, state);
            if (status < 0)
                return status;
        }
        if (refill && visit && visit->media.pending) {
            status = preserve_pending_part_urls(&visit->media);
            if (status < 0)
                return status;
        }
        status = next_source_block(&reader, &cursor, &end);
    }
    return status < 0 || !scan_source ? status : finish_seekable_scan(&scan);
}

[[gnu::noinline]] static int32_t preserve_source_measurement(hls_source_reader *reader, media_storage_measure *measure,
    packed_media_measure *packed, bool direct_declarations)
{
    mpd_hls_live_text key = {measure->last_key.bytes, measure->last_key.length};
    mpd_hls_live_text map = {measure->last_map.bytes, measure->last_map.length};
    const int32_t available = reader->source->retained_capacity - reader->retained;
    // Dropping a raw tag comparison only makes the sizing pass count a
    // repeated declaration again. A wide ignored attribute needs no copy.
    if (key.length > available)
        key.bytes = NULL;
    if (map.length > available)
        map.bytes = NULL;
    mpd_hls_live_text *slots[borrowed_reference_limit];
    for (int32_t i = 0; i < compact_url_cache; ++i)
        slots[i] = measure->references.entries + i;
    slots[compact_url_cache] = measure->distinct_segments ? NULL : &measure->first_segment;
    slots[compact_url_cache + 1] = measure->distinct_parts ? NULL : &measure->first_part;
    slots[compact_url_cache + 2] = &measure->timing.segments.range_uri;
    slots[compact_url_cache + 3] = &measure->timing.parts.range_uri;
    slots[compact_url_cache + 4] = key.bytes ? &key : NULL;
    slots[compact_url_cache + 5] = map.bytes ? &map : NULL;
    int32_t count = compact_url_cache + 6;
    if (packed) {
        hls_packed_probe *const probes[] = {packed->segments, packed->parts};
        for (size_t i = 0; i < sizeof probes / sizeof *probes; ++i) {
            hls_packed_probe *probe = probes[i];
            // Only the all-identical URL check can refer back to raw input.
            if (!probe->disabled && probe->fixed && probe->head == probe->first_size && !probe->token_width)
                slots[count++] = &probe->first_reference;
        }
        if (packed->ordinary.available) {
            for (int32_t i = 0; i < compact_url_cache; ++i)
                slots[count++] = packed->ordinary.references.entries + i;
        }
    }
    if (direct_declarations) {
        const int32_t dates = measure->date_range_count;
        if (dates == date_maximum_only) {
            slots[count++] = &measure->date_ranges[0].id;
        } else {
            for (int32_t i = 0; i < dates; ++i) {
                slots[count++] = &measure->date_ranges[i].attributes;
                slots[count++] = &measure->date_ranges[i].id;
            }
        }
    }
    const int32_t status = preserve_source_texts(reader, slots, count);
    measure->last_key.bytes = key.bytes;
    measure->last_map.bytes = map.bytes;
    return status;
}

[[gnu::noinline]] static int32_t measure_seekable_storage(const mpd_hls_seekable_source *source,
    hls_source_expansion *expansion, media_storage_measure *measure, packed_media_measure *packed,
    mpd_hls_media_capacity *counts, bool direct_declarations)
{
    hls_source_reader reader = {.source = source, .expansion = expansion};
    hls_source_scan scan = {.utf8 = true};
    // Keep the sizing frame below one stack page in the freestanding build.
    enum { sizing_batch_capacity = 32 };
    hls_media_event events[sizing_batch_capacity];
    uint64_t date_id_filter[date_id_filter_words];
    const uint8_t *cursor, *end;
    int32_t status, measure_status = 0;
    while ((status = next_source_block(&reader, &cursor, &end)) > 0) {
        const bool refill = reader.fetched < source->length;
        inspect_source_block(&scan, cursor, end, expansion != NULL, false);
        // Finish validating the input even when sizing cannot accept it.
        if (measure_status < 0 || !scan.utf8 || scan.requires_contiguous)
            continue;
        while (cursor < end && measure_status >= 0) {
            int32_t count = mpd_hls_read_media_event_batch(reader.block, end, &cursor,
                &reader.pending_uri, events, sizing_batch_capacity);
            const int32_t prepared_events = refill ? retain_source_events(&reader, events, &count, true, direct_declarations) : 0;
            for (int32_t i = 0; i < count && measure_status >= 0;) {
                const uint8_t *bytes = reader.block;
                const int32_t group = prepared_events == 0 ? count : next_source_group(events + i, count - i, &reader, &bytes);
                measure_status = hls_source_kernels.measure_media_events(bytes, events + i, group, counts, measure, packed, false, date_id_filter);
                i += group;
            }
            if (measure_status >= 0 && prepared_events < 0) {
                if (reader.declaration_capacity && !direct_declarations)
                    return source_retry_declarations;
                measure_status = prepared_events;
            }
        }
        if (measure_status >= 0 && refill)
            measure_status = preserve_source_measurement(&reader, measure, packed, direct_declarations);
    }
    if (status < 0)
        return status;
    status = finish_seekable_scan(&scan);
    if (status < 0)
        return status;
    if (measure_status < 0)
        return direct_declarations ? MPD_HLS_CAPACITY : measure_status;
    // Auxiliary tags can change the playback URL cache order. Keep room for
    // its media keys independently of the exact sizing cache order.
    if (reader.fetched > reader.buffered && reader.retained != 0) {
        const int32_t keys = measure->distinct_segments || packed ? compact_url_cache : 1;
        if (reader.longest_media > (source->retained_capacity - reader.retained) / keys)
            return MPD_HLS_CAPACITY;
    }
    return 0;
}

[[gnu::noinline]] static int32_t measure_source_declarations(const mpd_hls_seekable_source *source,
    hls_source_expansion *expansion, media_storage_measure *measure, packed_media_measure *packed,
    mpd_hls_media_capacity *counts, uint32_t *flags)
{
    const int32_t status = measure_seekable_storage(source, expansion, measure, packed, counts, false);
    if (status != source_retry_declarations)
        return status;
    *measure = (media_storage_measure){.base = measure->base, .shared = measure->shared,
        .timing = {.program_date_time = -1, .range_flags = MPD_HLS_LIVE_RANGE_VALID}};
    *counts = (mpd_hls_media_capacity){0};
    if (packed) {
        *packed->segments = (hls_packed_probe){.allow_wide = true};
        *packed->parts = (hls_packed_probe){.allow_wide = true};
        *packed = (packed_media_measure){.segments = packed->segments, .parts = packed->parts,
            .keep_ordinary = true, .ordinary.available = true};
    }
    // Validate the entire input on this pass. Only the exact no-update case
    // has enough output space to own declarations directly during playback.
    const int32_t retry = measure_seekable_storage(source, expansion, measure, packed, counts, true);
    if (retry < 0)
        return retry;
    if (measure->date_conservative || measure->date_update_count)
        return MPD_HLS_CAPACITY;
    *flags = source_direct_declarations;
    return 0;
}

static int32_t prepare_media_source(const mpd_hls_seekable_source *source, hls_source_expansion *expansion,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_prepared_media_source *prepared)
{
    if (!prepared)
        return MPD_HLS_INVALID;
    *prepared = (mpd_hls_prepared_media_source){0};
    if (!valid_buffer(effective_url, url_length) || !valid_seekable_source(source) ||
        (expansion && !valid_source_expansion(source, expansion->workspace)))
        return MPD_HLS_INVALID;
    media_storage_measure measure = {
        .timing = {.program_date_time = -1, .range_flags = MPD_HLS_LIVE_RANGE_VALID}
    };
    mpd_url_prepare_base(&measure.base, effective_url, (size_t)url_length);
    measure.shared = mpd_url_shared_directory(&measure.base);
    mpd_hls_media_storage *storage = &prepared->storage;
    int32_t status = measure_source_declarations(source, expansion, &measure, NULL, &storage->rows, &prepared->private_flags);
    if (status < 0)
        return status;
    status = finish_ordinary_storage(&measure, measure.bytes, storage);
    if (status < 0)
        return status;
    measure_run_capacities(storage, &measure.timing);
    prepared->source = *source;
    prepared->effective_url = effective_url;
    prepared->url_length = url_length;
    if (expansion)
        prepared->private_flags |= source_context_supplied;
    return 0;
}

int32_t mpd_hls_prepare_media_source_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_prepared_media_source *prepared)
{
    const int32_t status = prepare_media_source(source, NULL, effective_url, url_length, prepared);
    return mpd_log_result(MPD_LOG_HLS, status, MPD_LOG_TRACE, "hls.media", "HLS source preparation");
}

int32_t mpd_hls_prepare_media_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_source_variables *variables,
    mpd_hls_prepared_media_source *prepared)
{
    if (!variables)
        return mpd_hls_prepare_media_source_utf8(source, effective_url, url_length, prepared);
    hls_source_expansion expansion = make_source_expansion(effective_url, url_length, variables->options,
        variables->workspace);
    const int32_t status = prepare_media_source(source, &expansion, effective_url, url_length, prepared);
    return mpd_log_result(MPD_LOG_HLS, status, MPD_LOG_TRACE, "hls.media", "HLS source preparation with variables");
}

static int32_t read_prepared_compact_media_source(const mpd_hls_prepared_media_source *prepared,
    const mpd_hls_compact_workspace *workspace,
    mpd_hls_compact_snapshot *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_compact_snapshot){0};
    if (!prepared || !valid_seekable_source(&prepared->source) || !workspace ||
        !valid_buffer(prepared->effective_url, prepared->url_length))
        return MPD_HLS_INVALID;
    if (workspace->expansion || workspace->variables || (prepared->private_flags & source_context_supplied))
        return MPD_HLS_MEDIA_UNSUPPORTED;
    mpd_hls_compact_workspace work = *workspace;
    work.storage = &prepared->storage;
    return read_compact_media(NULL, 0, &prepared->source, NULL, prepared->private_flags == source_direct_declarations,
        prepared->effective_url, prepared->url_length,
        NULL, &work, NULL, NULL, result);
}

int32_t mpd_hls_read_prepared_compact_media_source_utf8(const mpd_hls_prepared_media_source *prepared,
    const mpd_hls_compact_workspace *workspace, mpd_hls_compact_snapshot *result)
{
    const int32_t status = read_prepared_compact_media_source(prepared, workspace, result);
    return log_media(status, "HLS media playlist from source", status == 0 ? &result->media : NULL);
}

static int32_t visit_prepared_media_source(const mpd_hls_prepared_media_source *prepared, hls_source_expansion *expansion,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    const mpd_hls_stream_metadata_workspace *metadata, const source_history *history,
    const source_history_window *window, bool segment_first, source_declaration_visit *declarations,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_live_snapshot){0};
    if (!prepared || !valid_seekable_source(&prepared->source) || !workspace ||
        !valid_buffer(prepared->effective_url, prepared->url_length) ||
        ((prepared->private_flags & source_context_supplied) != 0) != (expansion != NULL) ||
        (expansion && !valid_source_expansion(&prepared->source, expansion->workspace)) ||
        !rows || !rows->segment_urls[0] || !rows->segment_urls[1] || !callback || rows->url_capacity <= 0 ||
        rows->part_capacity < 0 || (rows->part_capacity && (!rows->parts || !rows->part_urls)))
        return MPD_HLS_INVALID;

    source_media_visit visit = {.media = {.callback = callback, .context = context, .rows = rows,
        .metadata = metadata, .segment_first = segment_first, .delta = history != NULL,
        .declarations = declarations ? &declarations->visit : NULL},
        .history = history, .window = window,
        .scan_source = (prepared->private_flags & source_scan_during_visit) != 0};
    const mpd_hls_compact_workspace work = {
        .media = *workspace, .segments = {.capacity = INT32_MAX}, .parts = {.capacity = INT32_MAX}};
    mpd_hls_compact_snapshot view = {0};
    mpd_hls_live_text prefix = {0};
    const int32_t status = read_media(NULL, 0, prepared->effective_url, prepared->url_length, &prepared->source,
        expansion, (prepared->private_flags & source_direct_declarations) != 0, &work, NULL, &visit.media, &view, &prefix,
        NULL, 0, NULL);
    if (status < 0)
        return status;
    if (declarations) {
        const int32_t emitted = emit_source_declarations(declarations, context, &view.media);
        if (emitted < 0)
            return emitted;
    }
    *result = view.media;
    return 0;
}

typedef struct {
    live_state *state;
    const mpd_hls_live_snapshot *previous;
    mpd_hls_live_segment *retained_part;
    int32_t status, resume_part;
    bool segments, parts, defer_parts;
} source_history_replay;

static void visit_history_row(void *context, bool part, int32_t ordinal, const mpd_hls_live_segment *row)
{
    source_history_replay *replay = context;
    live_state *state = replay->state;
    if (replay->status < 0 || !(part ? replay->parts && ordinal >= replay->resume_part : replay->segments) ||
        row->sequence < state->output.media_sequence || row->sequence >= state->sequence)
        return;

    int32_t *count = part ? &state->output.part_count : &state->output.segment_count;
    if (*count == INT32_MAX) {
        replay->status = MPD_HLS_CAPACITY;
        return;
    }
    if (!part && (row->sequence != state->output.media_sequence + *count || row->discontinuity < state->discontinuity)) {
        replay->status = MPD_HLS_LIVE_MISSING_HISTORY;
        return;
    }

    int32_t map = row->map, key = row->key;
    mpd_hls_live_segment remapped;
    if (map >= 0 || key >= 0) {
        if (part && replay->defer_parts) {
            if (map >= 0)
                map = retained_index(state->map_remap, state->map_slots, map);
            if (key >= 0)
                key = retained_index(state->key_remap, state->key_slots, key);
            if ((row->map >= 0 && map < 0) || (row->key >= 0 && key < 0)) {
                // Retained segments assign their metadata ordinals before parts.
                replay->parts = false;
                replay->resume_part = ordinal;
                return;
            }
        } else {
            int32_t status = clone_map(state, replay->previous, map, &map);
            if (status >= 0)
                status = clone_key(state, replay->previous, key, &key);
            if (status < 0) {
                replay->status = status;
                return;
            }
        }
        if (row->map != map || row->key != key) {
            remapped = *row;
            remapped.map = map;
            remapped.key = key;
            row = &remapped;
        }
    }

    live_media_visit *visit = state->visit;
    if (part) {
        // The last retained part supplies report coordinates. Implicit part
        // ranges start with the first part in the update.
        replay->retained_part->sequence = row->sequence;
        replay->retained_part->part_index = row->part_index;
        visit->previous_part = replay->retained_part;
    } else {
        state->output.duration += row->duration;
        if (!(state->output.duration <= DBL_MAX)) {
            replay->status = MPD_HLS_INVALID;
            return;
        }
        state->discontinuity = row->discontinuity;
        state->map = map;
        state->key = key;
        state->bitrate_kbps = row->declared_bitrate_kbps;
        if (row->sequence == state->sequence - 1) {
            if ((row->flags & MPD_HLS_LIVE_HAS_RANGE) && row->url.length <= visit->rows->url_capacity) {
                uint8_t *saved = visit->rows->segment_urls[*count & 1];
                __builtin_memcpy(saved, row->url.bytes, (size_t)row->url.length);
                visit->previous_segment = *row;
                visit->previous_segment.url.bytes = saved;
            } else {
                // Only report coordinates are needed when the next row
                // cannot continue this byte range.
                visit->previous_segment.sequence = row->sequence;
                visit->previous_segment.flags = 0;
            }
        }
    }
    visit->callback(visit->context, part, (*count)++, row);
}

static int32_t retain_source_prefix(live_state *state, source_media_visit *visit)
{
    const source_history *input = visit->history;
    const mpd_hls_stream_history *history = input->source;
    const mpd_hls_media_capacity counts = history->prepared->storage.rows;
    if (!valid_work(history->workspace) || counts.maps < 0 || counts.keys < 0 || counts.segments < 0)
        return MPD_HLS_INVALID;
    const bool remap = counts.maps || counts.keys;
    const bool defer_parts = remap && counts.parts != 0 && state->output.skipped_segments > 0;
    mpd_hls_live_snapshot metadata = {.maps = history->workspace->maps, .map_count = counts.maps,
        .keys = history->workspace->keys, .key_count = counts.keys};
    int32_t maps[inline_remap_slots], keys[inline_remap_slots];
    if (remap && state->output.skipped_segments > 0) {
        const int32_t status = prepare_remap(state, &metadata, maps, keys);
        if (status < 0)
            return status;
    }
    source_history_replay replay = {.state = state, .previous = &metadata, .retained_part = &visit->retained_part,
        .resume_part = -1,
        .segments = true, .parts = true, .defer_parts = defer_parts};
    const source_history_window window = {.first = state->output.media_sequence, .skipped = state->output.skipped_segments,
        .segments = counts.segments, .stop_after_rows = !(state->output.flags & MPD_HLS_LIVE_REMOVED_DATE_RANGES)};
    mpd_hls_live_snapshot previous;
    int32_t status = visit_prepared_media_source(history->prepared, input->expansion, history->workspace,
        history->rows, NULL, NULL, &window, defer_parts, NULL, visit_history_row, &replay, &previous);
    if (status < 0)
        return status;
    if (replay.status < 0)
        return replay.status;
    if (state->output.segment_count != state->output.skipped_segments)
        return MPD_HLS_LIVE_MISSING_HISTORY;
    if (replay.resume_part >= 0) {
        replay.segments = false;
        replay.parts = true;
        replay.defer_parts = false;
        status = visit_prepared_media_source(history->prepared, input->expansion, history->workspace,
            history->rows, NULL, NULL, &window, false, NULL, visit_history_row, &replay, &previous);
        if (status < 0 || replay.status < 0)
            return status < 0 ? status : replay.status;
    }
    state->map_remap = state->key_remap = NULL;
    state->map_slots = state->key_slots = 0;
    state->text_limit += state->remap_bytes;
    state->part_start = state->output.part_count;
    return retain_date_ranges(state, &previous);
}

static bool source_workspaces_overlap(const mpd_hls_seekable_source *first, const mpd_hls_seekable_source *second)
{
    const uint8_t *const a[] = {first->window, first->retained};
    const uint8_t *const b[] = {second->window, second->retained};
    const int32_t a_sizes[] = {first->window_capacity, first->retained_capacity};
    const int32_t b_sizes[] = {second->window_capacity, second->retained_capacity};
    for (size_t i = 0; i < sizeof a / sizeof *a; ++i)
        for (size_t j = 0; j < sizeof b / sizeof *b; ++j)
            if (source_overlap(a[i], a_sizes[i], b[j], b_sizes[j]))
                return true;
    return false;
}

static int32_t visit_delta_source(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const source_history *input, hls_source_expansion *expansion,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result)
{
    const mpd_hls_stream_history *history = input->source;
    if (!valid_seekable_source(source) || !history || !history->prepared || !history->workspace || !history->rows ||
        !valid_seekable_source(&history->prepared->source)) {
        if (result)
            *result = (mpd_hls_live_snapshot){0};
        return MPD_HLS_INVALID;
    }
    const mpd_hls_prepared_media_source update = {.source = *source, .effective_url = effective_url,
        .url_length = url_length, .private_flags = expansion ? source_context_supplied : 0};
    const int32_t status = visit_prepared_media_source(&update, expansion, workspace, rows, NULL, input, NULL, false, NULL,
        callback, context, result);
    return log_media(status, "HLS delta playlist from source", result);
}

int32_t mpd_hls_visit_delta_source_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_stream_history *history,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result)
{
    const source_history input = {.source = history};
    return visit_delta_source(source, effective_url, url_length, &input, NULL, workspace, rows, callback, context, result);
}

int32_t mpd_hls_visit_delta_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_stream_history *history,
    const mpd_hls_source_variables *history_variables, const mpd_hls_source_variables *update_variables,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result)
{
    if (!history || !history->prepared) {
        if (result)
            *result = (mpd_hls_live_snapshot){0};
        return MPD_HLS_INVALID;
    }
    hls_source_expansion previous, update;
    if (history_variables)
        previous = make_source_expansion(history->prepared->effective_url, history->prepared->url_length,
            history_variables->options, history_variables->workspace);
    if (update_variables)
        update = make_source_expansion(effective_url, url_length, update_variables->options, update_variables->workspace);
    const source_history input = {.source = history, .expansion = history_variables ? &previous : NULL};
    return visit_delta_source(source, effective_url, url_length, &input, update_variables ? &update : NULL,
        workspace, rows, callback, context, result);
}

int32_t mpd_hls_visit_prepared_media_source_utf8(const mpd_hls_prepared_media_source *prepared,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result)
{
    const int32_t status = visit_prepared_media_source(prepared, NULL, workspace, rows, NULL, NULL, NULL, false, NULL,
        callback, context, result);
    return log_media(status, "HLS media playlist visited from source", result);
}

int32_t mpd_hls_visit_prepared_media_source_with_metadata_utf8(const mpd_hls_prepared_media_source *prepared,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    const mpd_hls_stream_metadata_workspace *metadata, mpd_hls_stream_row_fn callback,
    void *context, mpd_hls_live_snapshot *result)
{
    if (!metadata || !metadata->map || !metadata->key || !metadata->map_url || !metadata->key_text ||
        metadata->map_url_capacity <= 0 || metadata->key_text_capacity <= 0) {
        if (result)
            *result = (mpd_hls_live_snapshot){0};
        return MPD_HLS_INVALID;
    }
    const int32_t status = visit_prepared_media_source(prepared, NULL, workspace, rows, metadata, NULL, NULL, false, NULL,
        callback, context, result);
    return log_media(status, "HLS media playlist and metadata from source", result);
}

int32_t mpd_hls_visit_media_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_variable_options *options,
    const mpd_hls_source_variable_workspace *expansion_workspace, const mpd_hls_live_workspace *workspace,
    const mpd_hls_stream_row_workspace *rows, mpd_hls_stream_row_fn callback, void *context,
    mpd_hls_live_snapshot *result)
{
    if (!result || !source || !workspace) {
        if (result)
            *result = (mpd_hls_live_snapshot){0};
        return MPD_HLS_INVALID;
    }
    hls_source_expansion expansion = make_source_expansion(effective_url, url_length, options, expansion_workspace);
    if (workspace->declaration_capacity == 0) {
        // A successful visit cannot need retention or sizing for declarations.
        const mpd_hls_prepared_media_source direct = {.source = *source, .effective_url = effective_url,
            .url_length = url_length,
            .private_flags = source_context_supplied | source_scan_during_visit | source_direct_declarations};
        const int32_t status = visit_prepared_media_source(&direct, &expansion, workspace, rows, NULL, NULL, NULL, false, NULL,
            callback, context, result);
        return log_media(status, "HLS media playlist with variables from source", result);
    }
    mpd_hls_prepared_media_source prepared;
    const int32_t status = prepare_media_source(source, &expansion, effective_url, url_length, &prepared);
    if (status < 0) {
        *result = (mpd_hls_live_snapshot){0};
        return mpd_log_result(MPD_LOG_HLS, status, MPD_LOG_TRACE, "hls.media", "HLS source preparation with variables");
    }
    const int32_t visited = visit_prepared_media_source(&prepared, &expansion, workspace, rows, NULL, NULL, NULL, false, NULL,
        callback, context, result);
    return log_media(visited, "HLS media playlist with variables from source", result);
}

int32_t mpd_hls_visit_media_source_with_declarations_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_live_workspace *workspace,
    const mpd_hls_stream_row_workspace *rows, const mpd_hls_stream_declaration_workspace *declarations,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result)
{
    if (!source || !declarations || !declarations->declaration ||
        !valid_buffer(declarations->dates, declarations->date_capacity) ||
        !valid_buffer(declarations->updates, declarations->update_capacity) ||
        !valid_buffer(declarations->positions, declarations->position_capacity) ||
        !valid_buffer(declarations->lookup, declarations->lookup_capacity) ||
        !valid_buffer(declarations->merged, declarations->merged_capacity) ||
        !declarations->buckets || declarations->bucket_capacity <= 0 ||
        (declarations->bucket_capacity & (declarations->bucket_capacity - 1)) != 0) {
        if (result)
            *result = (mpd_hls_live_snapshot){0};
        return MPD_HLS_INVALID;
    }
    __builtin_memset(declarations->buckets, 0, (size_t)declarations->bucket_capacity * sizeof *declarations->buckets);
    source_declaration_visit visit = {.source = source, .work = declarations,
        .visit = {.date = record_source_date, .positions = declarations->positions,
            .position_capacity = declarations->position_capacity}};
    visit.visit.context = &visit;
    const mpd_hls_prepared_media_source prepared = {.source = *source, .effective_url = effective_url,
        .url_length = url_length, .private_flags = source_direct_declarations};
    const int32_t status = visit_prepared_media_source(&prepared, NULL, workspace, rows, NULL, NULL, NULL, false, &visit,
        callback, context, result);
    return log_media(status, "HLS media playlist and declarations from source", result);
}

[[gnu::noinline]] static int32_t finish_seekable_packed_storage(const mpd_hls_seekable_source *source,
    hls_source_expansion *expansion, const uint8_t *effective_url, int32_t url_length, packed_media_measure *packed,
    mpd_hls_packed_media_storage *storage, uint32_t *flags)
{
    media_storage_measure measure = {
        .timing = {.program_date_time = -1, .range_flags = MPD_HLS_LIVE_RANGE_VALID}
    };
    mpd_url_prepare_base(&measure.base, effective_url, (size_t)url_length);
    measure.shared = mpd_url_shared_directory(&measure.base);
    const int32_t measured = measure_source_declarations(source, expansion, &measure, packed, &storage->media.rows, flags);
    if (measured < 0)
        return measured;
    const int32_t status = finish_packed_storage(&measure, packed, true, NULL, storage);
    if (status == MPD_HLS_CAPACITY && !storage->segments.bytes && !storage->parts.bytes) {
        mpd_hls_prepared_media_source ordinary;
        const int32_t retry = prepare_media_source(source, expansion, effective_url, url_length, &ordinary);
        if (retry == 0) {
            storage->media = ordinary.storage;
            *flags = ordinary.private_flags;
        }
        return retry;
    }
    if (status < 0)
        return status;
    measure_run_capacities(&storage->media, &measure.timing);
    if (packed->ordinary.available && (storage->segments.bytes || storage->parts.bytes)) {
        mpd_hls_media_storage ordinary = {.rows = storage->media.rows};
        if (finish_ordinary_storage(&measure, packed->ordinary.bytes, &ordinary) == 0) {
            measure_run_capacities(&ordinary, &measure.timing);
            if (measured_media_workspace(&ordinary) <= measured_media_workspace(&storage->media)) {
                storage->media = ordinary;
                storage->segments.bytes = storage->segments.header_bytes = 0;
                storage->parts.bytes = storage->parts.header_bytes = 0;
            }
        }
    }
    return 0;
}

[[gnu::noinline]] static int32_t prepare_seekable_packed_parts(const mpd_hls_seekable_source *source,
    hls_source_expansion *expansion, const uint8_t *effective_url, int32_t url_length, hls_packed_probe *segments,
    mpd_hls_packed_media_storage *storage, uint32_t *flags)
{
    hls_packed_probe parts = {.allow_wide = true};
    packed_media_measure packed = {.segments = segments, .parts = &parts, .keep_ordinary = true, .ordinary.available = true};
    return finish_seekable_packed_storage(source, expansion, effective_url, url_length, &packed, storage, flags);
}

static int32_t prepare_packed_media_source(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, hls_source_expansion *expansion,
    mpd_hls_prepared_packed_media_source *prepared)
{
    if (!prepared)
        return MPD_HLS_INVALID;
    prepared->source = (mpd_hls_seekable_source){0};
    prepared->effective_url = NULL;
    prepared->url_length = 0;
    prepared->private_flags = 0;
    mpd_hls_packed_media_storage *storage = &prepared->storage;
    storage->media = (mpd_hls_media_storage){0};
    storage->segments.bytes = storage->segments.header_bytes = storage->parts.bytes = storage->parts.header_bytes = 0;
    if (!valid_buffer(effective_url, url_length) || !valid_seekable_source(source) ||
        (expansion && !valid_source_expansion(source, expansion->workspace)))
        return MPD_HLS_INVALID;
    hls_packed_probe segments = {.allow_wide = true};
    const int32_t status = prepare_seekable_packed_parts(source, expansion, effective_url, url_length, &segments,
        storage, &prepared->private_flags);
    if (status < 0)
        return status;
    prepared->source = *source;
    prepared->effective_url = effective_url;
    prepared->url_length = url_length;
    if (expansion)
        prepared->private_flags |= source_context_supplied;
    return 0;
}

int32_t mpd_hls_prepare_packed_media_source_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_prepared_packed_media_source *prepared)
{
    return prepare_packed_media_source(source, effective_url, url_length, NULL, prepared);
}

int32_t mpd_hls_prepare_packed_media_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_variable_options *options,
    const mpd_hls_source_variable_workspace *expansion_workspace, mpd_hls_prepared_packed_media_source *prepared)
{
    hls_source_expansion expansion = {.workspace = expansion_workspace};
    if (options)
        expansion.options = *options;
    expansion.options.effective_url = effective_url;
    expansion.options.effective_url_length = url_length;
    return prepare_packed_media_source(source, effective_url, url_length, &expansion, prepared);
}

static int32_t read_prepared_packed_media_source(const mpd_hls_prepared_packed_media_source *prepared,
    hls_source_expansion *expansion, const mpd_hls_compact_workspace *workspace,
    mpd_hls_compact_snapshot *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_compact_snapshot){0};
    if (!prepared || !valid_seekable_source(&prepared->source) || !workspace ||
        !valid_buffer(prepared->effective_url, prepared->url_length) ||
        ((prepared->private_flags & source_context_supplied) != 0) != (expansion != NULL) ||
        (expansion && !valid_source_expansion(&prepared->source, expansion->workspace)))
        return MPD_HLS_INVALID;
    if (workspace->expansion || workspace->variables)
        return MPD_HLS_MEDIA_UNSUPPORTED;
    if (expansion) {
        expansion->options.effective_url = prepared->effective_url;
        expansion->options.effective_url_length = prepared->url_length;
    }
    uint8_t row_url[hls_packed_affix_bytes];
    return read_compact_media(NULL, 0, &prepared->source, expansion,
        (prepared->private_flags & source_direct_declarations) != 0,
        prepared->effective_url, prepared->url_length,
        NULL, workspace, &prepared->storage, row_url, result);
}

int32_t mpd_hls_read_prepared_packed_media_source_utf8(const mpd_hls_prepared_packed_media_source *prepared,
    const mpd_hls_compact_workspace *workspace, mpd_hls_compact_snapshot *result)
{
    const int32_t status = read_prepared_packed_media_source(prepared, NULL, workspace, result);
    return log_media(status, "Packed HLS media playlist from source", status == 0 ? &result->media : NULL);
}

int32_t mpd_hls_read_prepared_packed_media_source_with_context_utf8(
    const mpd_hls_prepared_packed_media_source *prepared, const mpd_hls_variable_options *options,
    const mpd_hls_source_variable_workspace *expansion_workspace, const mpd_hls_compact_workspace *workspace,
    mpd_hls_compact_snapshot *result)
{
    hls_source_expansion expansion = {.workspace = expansion_workspace};
    if (options)
        expansion.options = *options;
    const int32_t status = read_prepared_packed_media_source(prepared, &expansion, workspace, result);
    return log_media(status, "Packed HLS media playlist with variables", status == 0 ? &result->media : NULL);
}
