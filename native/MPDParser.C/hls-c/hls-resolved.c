#include "../mpd-hls-resolved.h"
#include "../mpd-log-internal.h"
#include "hls-url-storage.h"
#include "hls-master-internal.h"
#include "hls-uri-attributes.h"

typedef struct {
    const mpd_hls_url_workspace *work;
    mpd_url_base base;
    mpd_url_span shared;
    mpd_hls_live_text *prefix;
    int32_t count, used;
    mpd_hls_line last_reference, last_url;
    bool first_shares_directory;
} url_writer;

static int32_t measure_url(url_writer *writer, const uint8_t *source, int32_t length)
{
    const mpd_url_span shared = writer->shared;
    if (!writer->count) {
        const int32_t size = mpd_url_resolve_first_from_base_shared(&writer->base, shared, source, length,
            NULL, 0, &writer->first_shares_directory);
        if (size < 0)
            return size;
        writer->used = size;
        return 0;
    }
    bool split;
    int32_t size = hls_resolve_stored_url(&writer->base, shared, (mpd_hls_live_text){source, length}, NULL, 0, &split);
    if (size < 0)
        return size;
    if (split) {
        const hls_url_split_sizes sizes = hls_split_url_sizes(size, shared, writer->prefix->length != 0 || writer->first_shares_directory);
        if (sizes.full > INT32_MAX)
            return MPD_HLS_INVALID;
        size = (int32_t)sizes.stored;
        writer->prefix->length = (int32_t)shared.length;
    }
    if (size > INT32_MAX - writer->used)
        return MPD_HLS_CAPACITY;
    writer->used += size;
    return 0;
}

static int32_t store_master_url(url_writer *writer, mpd_hls_live_text reference)
{
    const int32_t start = writer->used;
    if (!writer->count) {
        const int32_t capacity = writer->work->byte_capacity;
        const int32_t size = mpd_url_resolve_first_from_base_shared(&writer->base, writer->shared,
            reference.bytes, reference.length, capacity ? writer->work->bytes : NULL, capacity,
            &writer->first_shares_directory);
        if (size < 0)
            return size;
        if (size > capacity)
            return MPD_HLS_CAPACITY;
        writer->last_url = (mpd_hls_line){0, size};
        writer->used = size;
        return 0;
    }

    mpd_hls_live_text *prefix = writer->prefix;
    mpd_hls_live_text owned;
    if (writer->first_shares_directory && prefix->length == 0) {
        owned = (mpd_hls_live_text){writer->work->bytes, (int32_t)writer->shared.length};
        prefix = &owned;
    }
    mpd_hls_live_text rendered;
    const int32_t status = hls_store_url(&writer->base, writer->shared, prefix,
        writer->work->bytes, writer->work->byte_capacity, &writer->used, reference, &rendered);
    if (status < 0)
        return status;
    // Keep the first URL complete. Publish the shared slice when a later row uses it.
    if (rendered.length < 0 && prefix == &owned)
        *writer->prefix = owned;
    writer->last_url = (mpd_hls_line){start, rendered.length};
    return 0;
}

// Every reference is a slice of a line from the bounded master event reader.
static int32_t write_url(url_writer *writer, const uint8_t *source,
                        mpd_hls_line reference, int32_t kind, int32_t index)
{
    if (reference.length == 0)
        return 0;
    if (writer->work && writer->count == writer->work->row_capacity)
        return MPD_HLS_CAPACITY;

    const uint8_t *bytes = source + reference.start;
    if (writer->last_reference.length != reference.length ||
        !mpd_bytes_equal(bytes, source + writer->last_reference.start, (size_t)reference.length)) {
        const int32_t status = writer->work ? store_master_url(writer, (mpd_hls_live_text){bytes, reference.length})
            : measure_url(writer, bytes, reference.length);
        if (status < 0)
            return status;
        writer->last_reference = reference;
    }

    if (writer->work)
        writer->work->rows[writer->count] = (mpd_hls_resolved_url){kind, index, writer->last_url};
    ++writer->count;
    return 0;
}

static const uint8_t *previous_quote(const uint8_t *begin, const uint8_t *end)
{
#if defined(__SSE2__)
    const __m128i quote = _mm_set1_epi8('"');
    while (end - begin >= 16) {
        end -= 16;
        const __m128i block = _mm_loadu_si128((const __m128i_u *)end);
        const unsigned matches = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(block, quote));
        if (matches)
            return end + (31 - __builtin_clz(matches));
    }
#endif
    while (end != begin) {
        if (*--end == '"')
            return end;
    }
    return NULL;
}

static mpd_hls_line master_uri_attribute(const uint8_t *source, int32_t start, int32_t length)
{
    const uint8_t *attributes = source + start;
    if (length >= 7 && attributes[length - 1] == '"') {
        const uint8_t *closing = attributes + length - 1;
        // Bound extra work before the forward lexer on long or malformed lines.
        enum { max_quote_probe = 160 };
        const uint8_t *first = attributes + 4; // Space for the exact URI= key.
        if (closing - first > max_quote_probe)
            first = closing - max_quote_probe;
        const uint8_t *opening = previous_quote(first, closing);

        // A preceding unquoted value stops at the comma. A preceding quoted value
        // would close at opening and be rejected unless a comma followed it.
        if (opening && opening + 1 != closing && opening[1] != ',' &&
            (opening == attributes + 4 || opening[-5] == ',') &&
            mpd_match_ascii_prefix(opening - 4, 4, "URI=", 4, false))
            return (mpd_hls_line){(int32_t)(opening + 1 - source), (int32_t)(closing - opening - 1)};
    }
    return hls_uri_attribute(source, start, length);
}

static const char session_data_tag[] = "#EXT-X-SESSION-DATA:";

static inline bool session_data_event(const uint8_t *source, const mpd_hls_event *event)
{
    return event->kind == MPD_HLS_EVENT_OTHER &&
        mpd_match_ascii_prefix(source + event->line_start, (size_t)event->line_length,
            session_data_tag, sizeof session_data_tag - 1, false);
}

static int32_t event_uri(const uint8_t *source, const mpd_hls_event *event, mpd_hls_line *uri)
{
    int32_t kind = MPD_HLS_URL_KEY;
    int32_t start = event->value_start;
    int32_t length = event->value_length;
    if (event->kind != MPD_HLS_EVENT_KEY && event->kind != MPD_HLS_EVENT_SESSION_KEY) {
        const int32_t tag_length = sizeof session_data_tag - 1;
        if (!session_data_event(source, event))
            return -1;
        kind = MPD_HLS_URL_SESSION_DATA;
        start = event->line_start + tag_length;
        length = event->line_length - tag_length;
    }

    *uri = master_uri_attribute(source, start, length);
    return kind;
}

typedef struct {
    int32_t event_index, line_start;
} hls_master_pending;

typedef struct {
    int32_t kind, event_index;
    mpd_hls_line uri;
} hls_master_aux_ref;

typedef enum { master_possible_auxiliary, master_track_declaration, master_track_reference } hls_master_event;

static hls_master_event read_master_track_ref(const uint8_t *source, const mpd_hls_event *event, int32_t index,
    hls_master_pending *pending, mpd_hls_streamed_master_ref *track)
{
    switch (event->kind) {
    case MPD_HLS_EVENT_STREAM_INF:
        *pending = (hls_master_pending){index, event->line_start};
        return master_track_declaration;
    case MPD_HLS_EVENT_MASTER_URI:
        if (pending->event_index < 0)
            return master_track_declaration;
        *track = (mpd_hls_streamed_master_ref){
            .track = {pending->event_index, {event->value_start, event->value_length}},
            .attributes_line_start = pending->line_start
        };
        pending->event_index = -1;
        return master_track_reference;
    case MPD_HLS_EVENT_I_FRAME_STREAM_INF:
    case MPD_HLS_EVENT_MEDIA: {
        const mpd_hls_line uri = master_uri_attribute(source, event->value_start, event->value_length);
        if (event->kind == MPD_HLS_EVENT_I_FRAME_STREAM_INF && uri.length == 0)
            return master_track_declaration;
        *track = (mpd_hls_streamed_master_ref){.track = {index, uri}, .attributes_line_start = event->line_start};
        return master_track_reference;
    }
    default:
        return master_possible_auxiliary;
    }
}

static int32_t write_event_url(url_writer *writer, const uint8_t *source,
    const mpd_hls_event *event, int32_t index)
{
    mpd_hls_line uri;
    const int32_t kind = event_uri(source, event, &uri);
    return kind < 0 ? 0 : write_url(writer, source, uri, kind, index);
}

static bool valid_url_workspace(const mpd_hls_url_workspace *urls)
{
    return urls && urls->row_capacity >= 0 && (urls->row_capacity == 0 || urls->rows) &&
        urls->byte_capacity >= 0 && (urls->byte_capacity == 0 || urls->bytes);
}

static bool valid_master_input(const uint8_t *source, int32_t length, const uint8_t *effective_url, int32_t url_length)
{
    const int32_t mode = MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER;
    return source && length > 0 && url_length >= 0 && (url_length == 0 || effective_url) &&
        mpd_classify_hls_playlist_utf8(source, length, mode) == mode;
}

static url_writer make_url_writer(const uint8_t *effective_url, int32_t url_length,
    const mpd_hls_url_workspace *urls, mpd_hls_live_text *prefix)
{
    url_writer writer = {.work = urls, .prefix = prefix};
    mpd_url_prepare_base(&writer.base, effective_url, (size_t)url_length);
    writer.shared = mpd_url_shared_directory(&writer.base);
    return writer;
}

static bool source_overlaps_storage(const uint8_t *source, int32_t length, const void *storage, size_t bytes)
{
    const uintptr_t start = (uintptr_t)source, other = (uintptr_t)storage;
    return bytes != 0 && (start <= other ? other - start < (size_t)length : start - other < bytes);
}

static int32_t stream_master(const uint8_t *source, int32_t length, url_writer *writer,
    mpd_hls_streamed_master_ref *tracks, int32_t track_capacity, mpd_hls_master_storage *result)
{
    const uint8_t *first = mpd_skip_utf8_bom(source, length), *end = source + length;
    if (!mpd_utf8_is_valid(first, end))
        return MPD_HLS_INVALID;

    hls_master_pending pending = {.event_index = -1};
    mpd_hls_master_storage measured = {0};
    mpd_hls_event events[64];
    enum { deferred_capacity = 8 };
    hls_master_aux_ref deferred[deferred_capacity];
    int32_t deferred_count = 0, resume_index = 0;
    const uint8_t *resume = NULL, *replay_end = end;
    const uint8_t *cursor = first;
    while (cursor != end) {
        const int32_t count = mpd_hls_read_master_event_batch(source, end, &cursor, events, 64);
        for (int32_t i = 0; i < count; ++i) {
            mpd_hls_streamed_master_ref track;
            const hls_master_event role = read_master_track_ref(source, events + i, measured.events + i, &pending, &track);
            if (role == master_track_reference) {
                if (tracks) {
                    if (measured.tracks == track_capacity)
                        return MPD_HLS_CAPACITY;
                    tracks[measured.tracks] = track;
                } else if (writer && writer->work) {
                    return MPD_HLS_CAPACITY;
                }
                if (writer) {
                    const int32_t status = write_url(writer, source, track.track.uri, MPD_HLS_URL_TRACK,
                        measured.tracks);
                    if (status < 0)
                        return status;
                }
                ++measured.tracks;
            } else if (role == master_track_declaration || !writer) {
                continue;
            } else if (!resume) {
                mpd_hls_line uri;
                const int32_t kind = event_uri(source, events + i, &uri);
                if (kind >= 0 && uri.length > 0) {
                    if (deferred_count < deferred_capacity)
                        deferred[deferred_count++] = (hls_master_aux_ref){kind, measured.events + i, uri};
                    else {
                        resume = source + events[i].line_start;
                        resume_index = measured.events + i;
                        const mpd_hls_url_workspace *work = writer->work;
                        if (!work || (!source_overlaps_storage(source, length, tracks,
                            (size_t)track_capacity * sizeof(*tracks)) &&
                            !source_overlaps_storage(source, length, work->rows,
                                (size_t)work->row_capacity * sizeof(*work->rows)) &&
                            !source_overlaps_storage(source, length, work->bytes, (size_t)work->byte_capacity)))
                            replay_end = resume + events[i].line_length;
                    }
                }
            } else if (replay_end != end && (events[i].kind == MPD_HLS_EVENT_KEY ||
                events[i].kind == MPD_HLS_EVENT_SESSION_KEY || session_data_event(source, events + i))) {
                // The event already ends at the trimmed line boundary. Its
                // classification is identical if replay ends there as well.
                replay_end = source + events[i].line_start + events[i].line_length;
            }
        }
        measured.events += count;
    }

    if (!writer) {
        *result = measured;
        return 0;
    }

    // Auxiliary URLs follow all track URLs and share the same adjacent-reference cache.
    for (int32_t i = 0; i < deferred_count; ++i) {
        const hls_master_aux_ref entry = deferred[i];
        const int32_t status = write_url(writer, source, entry.uri, entry.kind, entry.event_index);
        if (status < 0)
            return status;
    }
    if (resume) {
        cursor = resume;
        int32_t offset = resume_index;
        while (cursor != replay_end) {
            const int32_t count = mpd_hls_read_master_event_batch(source, replay_end, &cursor, events, 64);
            for (int32_t i = 0; i < count; ++i) {
                const int32_t status = write_event_url(writer, source, events + i, offset + i);
                if (status < 0)
                    return status;
            }
            offset += count;
        }
    }

    measured.urls = writer->count;
    measured.text_bytes = writer->used;
    *result = measured;
    return 0;
}

static int32_t measure_master_storage(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_master_storage *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_master_storage){0};
    if (!valid_master_input(source, length, effective_url, url_length))
        return MPD_HLS_INVALID;
    mpd_hls_live_text prefix = {0};
    url_writer writer = make_url_writer(effective_url, url_length, NULL, &prefix);
    return stream_master(source, length, &writer, NULL, 0, result);
}

int32_t mpd_hls_measure_master_storage_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_master_storage *result)
{
    const int32_t status = measure_master_storage(source, length, effective_url, url_length, result);
    return mpd_log_result(MPD_LOG_HLS, status, MPD_LOG_TRACE, "hls.master", "HLS master playlist sizing");
}

static int32_t read_streamed_master(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_streamed_master_ref *tracks, int32_t track_capacity,
    const mpd_hls_url_workspace *urls, mpd_hls_streamed_master *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_streamed_master){0};
    if (!valid_master_input(source, length, effective_url, url_length) || (urls && !valid_url_workspace(urls)) ||
        track_capacity < 0 || (track_capacity && !tracks))
        return MPD_HLS_INVALID;

    mpd_hls_streamed_master view = {.tracks = tracks};
    url_writer writer;
    if (urls)
        writer = make_url_writer(effective_url, url_length, urls, &view.url_prefix);
    mpd_hls_master_storage used;
    const int32_t status = stream_master(source, length, urls ? &writer : NULL, tracks, track_capacity, &used);
    if (status < 0)
        return status;
    view.document = (mpd_hls_resolved_document){
        .playlist = {.source = source, .source_length = length,
            .event_count = used.events, .track_count = used.tracks},
        .url_count = used.urls, .url_bytes = used.text_bytes
    };
    *result = view;
    return 0;
}

int32_t mpd_hls_read_streamed_master_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_streamed_master_ref *tracks, int32_t track_capacity,
    const mpd_hls_url_workspace *urls, mpd_hls_streamed_master *result)
{
    const int32_t status = read_streamed_master(source, length, effective_url, url_length, tracks, track_capacity, urls, result);
    const int32_t level = tracks || urls ? MPD_LOG_DEBUG : MPD_LOG_TRACE;
    if (status < 0)
        return mpd_log_result(MPD_LOG_HLS, status, level, "hls.master", "HLS master playlist");
    mpd_log_values(level, "hls.master", "Parsed HLS master playlist",
        "tracks", result->document.playlist.track_count, "events", result->document.playlist.event_count);
    return status;
}

static bool valid_master_slice(int32_t length, mpd_hls_line slice)
{
    return (uint32_t)slice.start <= (uint32_t)length &&
        (uint32_t)slice.length <= (uint32_t)(length - slice.start);
}

int32_t mpd_hls_streamed_master_track(const mpd_hls_streamed_master *master, int32_t ordinal,
    mpd_hls_event *attributes, mpd_hls_master_track *result)
{
    if (!master || !result || !master->tracks)
        return MPD_HLS_INVALID;
    const mpd_hls_document *document = &master->document.playlist;
    if (ordinal < 0 || ordinal >= document->track_count || !document->source || document->source_length <= 0)
        return MPD_HLS_INVALID;

    const mpd_hls_streamed_master_ref ref = master->tracks[ordinal];
    if (ref.track.event_index < 0 || ref.track.event_index >= document->event_count ||
        (uint32_t)ref.attributes_line_start >= (uint32_t)document->source_length ||
        !valid_master_slice(document->source_length, ref.track.uri))
        return MPD_HLS_INVALID;
    const uint8_t *source = document->source, *end = source + document->source_length;
    mpd_hls_event event;
    if (!mpd_hls_read_master_track_tag_at(source, end, source + ref.attributes_line_start, &event))
        return MPD_HLS_INVALID;
    const bool rendition = event.kind == MPD_HLS_EVENT_MEDIA;
    mpd_hls_master_track row;
    row.kind = event.kind;
    row.event_index = ref.track.event_index;
    row.uri = ref.track.uri;
    hls_master_project_fields(source + event.value_start, event.value_length, rendition, &row.attributes);
    if (rendition) {
        const mpd_hls_line relative = row.attributes.fields[MPD_HLS_RENDITION_URI];
        row.uri = (mpd_hls_line){relative.length > 0 ? event.value_start + relative.start : 0, relative.length};
    }
    *result = row;
    if (attributes)
        *attributes = event;
    return 0;
}

int32_t mpd_hls_write_prefixed_url_utf8(mpd_hls_live_text prefix, mpd_hls_live_text url,
    uint8_t *output, int32_t capacity)
{
    if (capacity < 0 || (!output && capacity != 0) || !hls_valid_prefixed_url(prefix, url))
        return MPD_HLS_INVALID;
    const int32_t head = url.length < 0 ? prefix.length : 0;
    const int32_t tail = url.length < 0 ? ~url.length : url.length;
    const int32_t size = head + tail;
    if (!output)
        return size;
    if (size > capacity)
        return MPD_HLS_CAPACITY;
    if (head != 0)
        __builtin_memcpy(output, prefix.bytes, (size_t)head);
    if (tail != 0)
        __builtin_memcpy(output + head, url.bytes, (size_t)tail);
    return size;
}
