// Included by the seekable reader. Keep only index entries while parsing.

typedef struct {
    hls_declaration_visit visit;
    const mpd_hls_seekable_source *source;
    const mpd_hls_stream_declaration_workspace *work;
    int32_t block_offset, block_length, updates;
} source_declaration_visit;

static int32_t read_date_span(const mpd_hls_seekable_source *source, int32_t offset,
    uint8_t *buffer, int32_t capacity, int32_t required)
{
    int32_t count = 0;
    if (required > capacity)
        return MPD_HLS_CAPACITY;
    while (count < required) {
        const int32_t request = capacity - count;
        const int32_t limit = source->length - offset - count;
        const int32_t size = request < limit ? request : limit;
        if (size <= 0)
            return MPD_HLS_INVALID;
        const int32_t read = source->read_at(source->context, offset + count, buffer + count, size);
        if (read <= 0 || read > size)
            return MPD_HLS_INVALID;
        count += read;
    }
    return count;
}

static int32_t find_source_date(source_declaration_visit *state, const mpd_hls_live_declaration *row,
    uint32_t hash, int32_t link)
{
    const mpd_hls_stream_declaration_workspace *work = state->work;
    while (link) {
        const mpd_hls_source_date_range entry = work->dates[link - 1];
        if (entry.hash == hash) {
            const uint8_t *attrs;
            const int32_t relative = entry.offset - state->block_offset;
            if (relative >= 0 && relative <= state->block_length && entry.length <= state->block_length - relative) {
                attrs = state->source->window + relative;
            } else {
                if (entry.length > work->lookup_capacity)
                    return MPD_HLS_CAPACITY;
                const int32_t status = read_date_span(state->source, entry.offset, work->lookup, entry.length, entry.length);
                if (status < 0)
                    return status;
                attrs = work->lookup;
            }
            if (same_text(date_range_id((mpd_hls_live_text){attrs, entry.length}), row->id))
                return link;
        }
        link = entry.next;
    }
    return 0;
}

static int32_t record_source_date(void *context, const mpd_hls_live_declaration *row)
{
    source_declaration_visit *state = context;
    const mpd_hls_stream_declaration_workspace *work = state->work;
    const int32_t offset = state->block_offset + (int32_t)(row->attributes.bytes - state->source->window);
    uint32_t hash = 0;
    int32_t *bucket = NULL;
    if (row->id.length) {
        hash = date_text_hash(row->id);
        bucket = work->buckets + ((hash ^ (hash >> 16)) & (uint32_t)(work->bucket_capacity - 1));
        const int32_t found = find_source_date(state, row, hash, *bucket);
        if (found < 0)
            return found;
        if (found) {
            if (state->updates == work->update_capacity)
                return MPD_HLS_CAPACITY;
            const int32_t index = state->updates++;
            work->updates[index] = (mpd_hls_source_date_update){offset, row->attributes.length, found - 1};
            return 0;
        }
    }
    const int32_t index = state->visit.count;
    if (index == work->date_capacity)
        return MPD_HLS_CAPACITY;
    work->dates[index] = (mpd_hls_source_date_range){hash, offset, row->attributes.length, bucket ? *bucket : 0};
    if (bucket)
        *bucket = index + 1;
    state->visit.count = index + 1;
    return 0;
}

static int32_t read_source_date(const mpd_hls_seekable_source *source, const mpd_hls_source_date_range *entry,
    int32_t *offset, int32_t *count, mpd_hls_live_text *attributes)
{
    int32_t relative = entry->offset - *offset;
    if (relative < 0 || relative > *count || entry->length > *count - relative) {
        const int32_t read = read_date_span(source, entry->offset, source->window, source->window_capacity, entry->length);
        if (read < 0)
            return read;
        *offset = entry->offset;
        *count = read;
        relative = 0;
    }
    *attributes = (mpd_hls_live_text){source->window + relative, entry->length};
    return 0;
}

static int32_t merge_source_date(const source_declaration_visit *state, const mpd_hls_source_date_range *entry,
    mpd_hls_live_declaration *row)
{
    const mpd_hls_stream_declaration_workspace *work = state->work;
    const mpd_hls_source_date_update latest = work->updates[-entry->next - 1];
    if (latest.length > work->merged_capacity)
        return MPD_HLS_CAPACITY;
    int32_t status = read_date_span(state->source, latest.offset, work->merged, latest.length, latest.length);
    if (status < 0)
        return status;

    const mpd_hls_live_text first = row->attributes;
    row->attributes = (mpd_hls_live_text){work->merged, latest.length};
    row->id = date_range_id(row->attributes);
    const mpd_hls_live_workspace output = {.bytes = work->merged, .byte_capacity = work->merged_capacity};
    live_state merge = {.work = &output, .text_limit = work->merged_capacity, .output.bytes_used = latest.length};
    uint64_t filter[date_attribute_filter_words] = {0};
    seed_date_attributes(filter, row->attributes);
    bool changed = true; // The newest list already occupies the output prefix.
    for (int32_t link = latest.date; link;) {
        const mpd_hls_source_date_update older = work->updates[-link - 1];
        if (older.length > work->lookup_capacity)
            return MPD_HLS_CAPACITY;
        status = read_date_span(state->source, older.offset, work->lookup, older.length, older.length);
        if (status < 0)
            return status;
        status = merge_date_attributes(&merge, row, (mpd_hls_live_text){work->lookup, older.length}, filter, 0, &changed);
        if (status < 0)
            return status;
        link = older.date;
    }
    status = merge_date_attributes(&merge, row, first, filter, 0, &changed);
    if (status == 0)
        row->attributes.length = merge.output.bytes_used;
    return status;
}

static int32_t emit_source_declarations(const source_declaration_visit *state, void *context,
    mpd_hls_live_snapshot *result)
{
    const mpd_hls_stream_declaration_workspace *work = state->work;
    int32_t index = 0, ordinal = 0, offset = 0, count = 0;
    // The bucket links are no longer needed. Reuse them for update chains
    // only on entries that actually have updates.
    for (int32_t i = 0; i < state->updates; ++i) {
        mpd_hls_source_date_update *update = work->updates + i;
        int32_t *head = &work->dates[update->date].next;
        update->date = *head < 0 ? *head : 0;
        *head = -(i + 1);
    }
    for (int32_t i = 0; i < state->visit.count; ++i) {
        while (index < result->declaration_count && work->positions[index] == i)
            work->declaration(context, ordinal++, result->declarations + index++);
        const mpd_hls_source_date_range *entry = work->dates + i;
        mpd_hls_live_declaration row = {.last_msn = -1, .last_part = -1, .kind = MPD_HLS_TAG_DATE_RANGE};
        int32_t status = read_source_date(state->source, entry, &offset, &count, &row.attributes);
        if (status < 0)
            return status;
        if (entry->next < 0) {
            status = merge_source_date(state, entry, &row);
            if (status < 0)
                return status;
        } else {
            row.id = date_range_id(row.attributes);
            if (!row.id.length)
                row.id = (mpd_hls_live_text){0};
        }
        if (!row.attributes.length)
            row.attributes = (mpd_hls_live_text){0};
        work->declaration(context, ordinal++, &row);
    }
    while (index < result->declaration_count)
        work->declaration(context, ordinal++, result->declarations + index++);
    result->declaration_count = ordinal;
    result->declarations = NULL;
    return 0;
}
