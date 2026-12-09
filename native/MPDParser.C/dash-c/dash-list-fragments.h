// Included by dash-plan.c after the ordinary list helpers.

typedef struct {
    int32_t offset, length, range_offset, range_length;
} dash_source_media_span;

static bool read_literal_note(const mpd_dash_source *source, const uint8_t *record, dash_source_media_span *span)
{
    const int32_t offset = dash_replay_record_int32(record + 2 * dash_replay_field_bytes);
    const int32_t length = dash_replay_record_int32(record + 3 * dash_replay_field_bytes);
    const int32_t range_offset = dash_replay_record_int32(record + 4 * dash_replay_field_bytes);
    const int32_t range_length = dash_replay_record_int32(record + 5 * dash_replay_field_bytes);
    if (offset < 0 || offset > source->length || length <= 0 || length > source->length - offset ||
        range_offset < 0 || range_offset > source->length || range_length < 0 || range_length > source->length - range_offset)
        return false;
    *span = (dash_source_media_span){offset, length, range_offset, range_length};
    return true;
}

static int32_t read_list_span(const mpd_dash_source *source, int32_t offset, uint8_t *bytes, int32_t length)
{
    int32_t count = 0;
    while (count < length) {
        const int32_t read = source->read_at(source->context, offset + count, bytes + count, length - count);
        if (read <= 0 || read > length - count)
            return MPD_DASH_INVALID;
        count += read;
    }
    return 0;
}

static int32_t read_literal_range(const stream_list_input *stream, const plan *p,
    const dash_source_media_span *span, mpd_dash_location *location)
{
    if (!span->range_length)
        return 0;
    if (span->range_length > stream->input_capacity)
        return MPD_DASH_CAPACITY;
    const mpd_dash_source *source = &stream->snapshot->source;
    int32_t status = read_list_span(source, span->range_offset, stream->input, span->range_length);
    if (status < 0)
        return status;
    slice range;
    status = stream_list_decode(p, (slice){stream->input, span->range_length}, stream->input, -1, 3, &range);
    if (status == 0)
        read_range(range, location);
    return status;
}

static int32_t same_literal_source_bytes(const stream_list_input *stream, int32_t first, int32_t second, int32_t length)
{
    const mpd_dash_source *source = &stream->snapshot->source;
    const int32_t block = stream->input_capacity / 2;
    uint8_t *const a = stream->input, *const b = a + block;
    if (first == second)
        return 1;
    for (int32_t done = 0; done < length;) {
        const int32_t bytes = length - done < block ? length - done : block;
        int32_t status = read_list_span(source, first + done, a, bytes);
        if (status < 0)
            return status;
        status = read_list_span(source, second + done, b, bytes);
        if (status < 0)
            return status;
        if (!mpd_bytes_equal(a, b, (size_t)bytes))
            return 0;
        done += bytes;
    }
    return 1;
}

static int32_t literal_init_matches(const plan *p, const mpd_url_span prefix,
    const dash_source_media_span *span, int32_t length)
{
    if (length != p->result.initialization.length)
        return 0;
    const uint8_t *const url = p->work->urls + p->result.initialization.offset;
    if (!mpd_bytes_equal(url, prefix.bytes, prefix.length))
        return 0;
    const stream_list_input *stream = p->stream;
    const mpd_dash_source *source = &stream->snapshot->source;
    for (int32_t done = 0; done < span->length;) {
        const int32_t left = span->length - done;
        const int32_t bytes = left < stream->input_capacity ? left : stream->input_capacity;
        const int32_t status = read_list_span(source, span->offset + done, stream->input, bytes);
        if (status < 0)
            return status;
        if (!mpd_bytes_equal(stream->input, url + prefix.length + (size_t)done, (size_t)bytes))
            return 0;
        done += bytes;
    }
    return 1;
}

static int32_t keep_literal_source_row(const plan *p, const uint8_t *record, const dash_source_media_span *span,
    const mpd_dash_location *location)
{
    const stream_list_input *stream = p->stream;
    const mpd_dash_source *source = &stream->snapshot->source;
    const stream_list_visit *visit = stream->visit;
    uint8_t sample[32];
    const int32_t bytes = span->length < (int32_t)sizeof sample ? span->length : (int32_t)sizeof sample;
    const int32_t status = read_list_span(source, span->offset + (span->length - bytes), sample, bytes);
    if (status < 0)
        return status;
    mpd_dash_location key = *location;
    key.length = bytes;
    // A tail and length avoid hashing an entire large path. Every hit still
    // compares the complete URL and parsed byte range.
    uint32_t hash = dash_list_location_hash(sample, &key) ^ ((uint32_t)span->length * UINT32_C(0x9e3779b9));
    if (!hash)
        hash = 1;
    const uint32_t mask = (uint32_t)visit->slot_count - 1;
    uint32_t position = hash & mask;
    for (int32_t i = 0; i < visit->slot_count; ++i, position = (position + 1) & mask) {
        mpd_dash_stream_list_slot *slot = visit->slots + position;
        if (!slot->hash) {
            *slot = (mpd_dash_stream_list_slot){hash, (int32_t)(record - p->doc->source)};
            return 1;
        }
        if (slot->hash == hash) {
            dash_source_media_span prior;
            if (!read_literal_note(source, p->doc->source + slot->row, &prior))
                return MPD_DASH_INVALID;
            if (prior.length != span->length)
                continue;
            mpd_dash_location range = {0};
            const int32_t ranged = read_literal_range(stream, p, &prior, &range);
            if (ranged < 0)
                return ranged;
            if (range.flags != location->flags || range.first_byte != location->first_byte || range.last_byte != location->last_byte)
                continue;
            const int32_t equal = same_literal_source_bytes(stream, span->offset, prior.offset, span->length);
            if (equal != 0)
                return equal > 0 ? 0 : equal;
        }
    }
    return MPD_DASH_CAPACITY;
}

static int32_t emit_literal_stream_url(const stream_list_input *stream, const mpd_url_span prefix,
    const dash_source_media_span *span, int32_t position, const mpd_dash_plan_segment *segment)
{
    const stream_list_visit *visit = stream->visit;
    const mpd_dash_source *source = &stream->snapshot->source;
    if (!visit->fragment(visit->context, position, segment, prefix.bytes, 0, (int32_t)prefix.length))
        return 0;
    for (int32_t done = 0; done < span->length;) {
        const int32_t left = span->length - done;
        const int32_t bytes = left < stream->input_capacity ? left : stream->input_capacity;
        const int32_t status = read_list_span(source, span->offset + done, stream->input, bytes);
        if (status < 0)
            return status;
        if (!visit->fragment(visit->context, position, segment, stream->input, (int32_t)prefix.length + done, bytes))
            return 0;
        done += bytes;
    }
    return 1;
}

static int32_t visit_literal_stream_list(plan *p, int32_t element, int32_t end, const mpd_url_base *base)
{
    const mpd_url_span prefix = mpd_url_shared_directory(base);
    if (!prefix.length)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    const stream_list_input *stream = p->stream;
    const stream_list_visit *visit = stream->visit;
    const mpd_dash_stream_snapshot *snapshot = stream->snapshot;
    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names, p->doc->source_length,
        p->doc->token_count};
    bool using_slots = false;
    int32_t run_index = first_list_run(p, element), declared = 0, unique = 0;
    for (int32_t child = element + 1; child < end;) {
        const int32_t next = dash_xml_next_child(xml.tokens, xml.names, child, end);
        if (next < 0)
            return next;
        if (dash_xml_element_kind(xml, child) == MPD_DASH_SEGMENTURL) {
            const mpd_xml_token *token = xml.tokens + child;
            if (!(token->flags & MPD_XML_DASH_LIST_RUN) || run_index == snapshot->run_count)
                return MPD_DASH_COMPACT_UNSUPPORTED;
            const mpd_dash_stream_list_run *run = snapshot->runs + run_index++;
            if (run->xml_offset != token->offset)
                return MPD_DASH_INVALID;
            const slice notes = list_replay_notes(p, child, run);
            const unsigned flags = list_replay_flags(notes);
            if (!(flags & dash_replay_relative_paths))
                return MPD_DASH_COMPACT_UNSUPPORTED;
            const bool distinct = snapshot->run_count == 1 && (flags & dash_replay_distinct_tails);
            if (!distinct && !using_slots) {
                if (!visit->slots)
                    return MPD_DASH_COMPACT_UNSUPPORTED;
                __builtin_memset(visit->slots, 0, (size_t)visit->slot_count * sizeof *visit->slots);
                using_slots = true;
            }
            if (run->rows > p->options->max_declarations - declared)
                return MPD_DASH_ITEM_LIMIT;
            declared += run->rows;
            for (int32_t i = 0; i < run->rows && unique < p->last; ++i) {
                const uint8_t *const record = notes.text + 1 + (size_t)i * dash_replay_record_bytes;
                dash_source_media_span span;
                if (!read_literal_note(&snapshot->source, record, &span))
                    return MPD_DASH_INVALID;
                mpd_dash_plan_segment segment = {0};
                if (ckd_add(&segment.resource.length, prefix.length, span.length))
                    return MPD_DASH_CAPACITY;
                int32_t status = literal_init_matches(p, prefix, &span, segment.resource.length);
                if (status < 0)
                    return status;
                if (status > 0)
                    continue;
                status = read_literal_range(stream, p, &span, &segment.resource);
                if (status < 0)
                    return status;
                status = distinct ? 1 : keep_literal_source_row(p, record, &span, &segment.resource);
                if (status < 0)
                    return status;
                if (!status || ++unique < p->first)
                    continue;
                if (p->result.segment_count == p->options->max_references)
                    return MPD_DASH_ITEM_LIMIT;
                segment.number = unique;
                status = emit_literal_stream_url(stream, prefix, &span, p->result.segment_count++, &segment);
                if (status <= 0)
                    return status;
            }
        }
        child = next;
    }
    if (unique == 0)
        p->result.media = p->result.base_url;
    return 0;
}
