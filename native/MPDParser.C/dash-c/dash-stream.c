#include "../mpd-dash-stream.h"
#include "../mpd-dash-compact.h"
#include "dash-xml-view.h"
#include "dash-file.h"
#include "dash-xml-nesting.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-log-internal.h"

#include <stdckdint.h>

bool mpd_dash_xml_has_timeline_hint(const uint8_t *source, int32_t length);
bool dash_xml_has_sparse_hint(const uint8_t *source, int32_t length);

enum {
    stream_max_depth = 64,
    stream_batch_capacity = 128,
    STREAM_OTHER = 0,
    STREAM_MPD,
    STREAM_PERIOD,
    STREAM_ADAPTATION,
    STREAM_REPRESENTATION,
    STREAM_TEMPLATE,
    STREAM_TIMELINE
};

typedef struct {
    int64_t time, duration, count, next_time;
    int32_t start, end, rows;
} stream_run;

typedef struct {
    const uint8_t *source;
    uint8_t *output;
    int32_t capacity, written, copy_start;
    stream_run run;
} stream_writer;

static constexpr int32_t minimum_sparse_timeline_bytes = 4096;
enum {
    buffered_hint_known = 1u, buffered_sparse_hint = 2u, buffered_characters_valid = 4u,
    projected_characters_valid = 8u
};

static inline bool match(const uint8_t *value, int32_t length, const char *literal, int32_t width)
{
    return length == width && mpd_match_ascii_prefix(value, (size_t)length, literal, (size_t)width, false);
}

static inline bool name_is(const uint8_t *source, const mpd_xml_token *token, const char *name, int32_t length)
{
    return match(source + token->name_offset, token->name_length, name, length);
}

static bool whitespace(const uint8_t *start, const uint8_t *end)
{
    while (start != end) {
        if (!mpd_xml_space(*start++))
            return false;
    }
    return true;
}

static bool append(stream_writer *writer, const uint8_t *bytes, int32_t count)
{
    if (count > writer->capacity - writer->written)
        return false;
    if (count > 0) {
        __builtin_memcpy(writer->output + writer->written, bytes, (size_t)count);
        writer->written += count;
    }
    return true;
}

static uint8_t *decimal(uint8_t *output, uint64_t value)
{
    uint8_t digits[20];
    uint8_t *end = digits + sizeof digits;
    uint8_t *start = mpd_write_u64_decimal(end, value);
    size_t width = (size_t)(end - start);
    __builtin_memcpy(output, start, width);
    return output + width;
}

static bool flush(stream_writer *writer)
{
    stream_run run = writer->run;
    writer->run.rows = 0;
    if (run.rows < 2)
        return true;

    uint8_t record[80];
    uint8_t *end = record;
    __builtin_memcpy(end, "<S t=\"", 6);
    end = decimal(end + 6, (uint64_t)run.time);
    __builtin_memcpy(end, "\" d=\"", 5);
    end = decimal(end + 5, (uint64_t)run.duration);
    __builtin_memcpy(end, "\" r=\"", 5);
    end = decimal(end + 5, (uint64_t)(run.count - 1));
    __builtin_memcpy(end, "\"/>", 3);
    end += 3;

    if (!append(writer, writer->source + writer->copy_start, run.start - writer->copy_start) ||
        !append(writer, record, (int32_t)(end - record)))
        return false;

    writer->copy_start = run.end;
    return true;
}

static bool unsigned_value(const uint8_t *value, int32_t length, int64_t *result)
{
    if (length <= 0)
        return false;
    const uint8_t *end = value + length;
    uint64_t parsed;
    if (!mpd_read_decimal_prefix(&value, end, INT64_MAX, &parsed) || value != end)
        return false;
    *result = (int64_t)parsed;
    return true;
}

static inline int64_t *row_attribute(mpd_dash_timeline_run *row, uint8_t name)
{
    switch (name) {
    case 't': return &row->time;
    case 'd': return &row->duration;
    case 'r': return &row->count;
    default: return NULL;
    }
}

static inline bool append_row(stream_writer *writer, const mpd_dash_timeline_run *row,
                              int32_t start, int32_t end, bool adjacent)
{
    if (row->duration <= 0 || row->count > INT32_MAX)
        return false;

    stream_run *run = &writer->run;
    // The full planner uses the previous run's end for an omitted or zero t.
    const int64_t time = row->time > 0 ? row->time : run->rows == 0 ? 0 : run->next_time;
    const int64_t count = row->count < 0 ? 1 : row->count + 1;
    const int64_t duration = row->duration;
    int64_t span, next_time;
    if (ckd_mul(&span, duration, count) || ckd_add(&next_time, time, span))
        return false;

    if (run->rows != 0 && run->duration == duration && run->next_time == time &&
        run->count + count <= (int64_t)INT32_MAX + 1 &&
        (adjacent || whitespace(writer->source + run->end, writer->source + start))) {
        run->end = end;
        run->count += count;
        run->next_time = next_time;
        ++run->rows;
        return true;
    }

    // Use the ordinary reader when implicit timing fails to form the first run.
    if (row->time <= 0 && run->rows == 1 && writer->copy_start == 0)
        return false;

    if (!flush(writer))
        return false;
    *run = (stream_run){
        .time = time, .duration = duration, .count = count, .next_time = next_time,
        .start = start, .end = end, .rows = 1
    };
    return true;
}

static bool read_row(stream_writer *writer, const mpd_xml_token *begin, const mpd_xml_token *end)
{
    const uint8_t *source = writer->source;
    if (!(begin->flags & MPD_XML_EMPTY) || !name_is(source, begin, "S", 1) || end - begin < 2 || end - begin > 4)
        return false;

    mpd_dash_timeline_run row = {-1, -1, -1};
    for (const mpd_xml_token *attr = begin + 1; attr != end; ++attr) {
        if (attr->name_length != 1)
            return false;
        int64_t *number = row_attribute(&row, source[attr->name_offset]);
        if (!number || *number >= 0 || !unsigned_value(source + attr->offset, attr->length, number))
            return false;
    }
    return append_row(writer, &row, begin->offset, begin->offset + begin->length, false);
}

static inline const uint8_t *skip_space(const uint8_t *cursor, const uint8_t *end)
{
    while (cursor != end && mpd_xml_space(*cursor))
        ++cursor;
    return cursor;
}

// Only plain, unique numeric attributes on a self-closing S can disappear
// from the source. Stop before any other XML and let the normal scanner read it.
static inline const uint8_t *read_plain_row(const uint8_t *cursor, const uint8_t *end, mpd_dash_timeline_run *row)
{
    if (end - cursor < 3 || cursor[0] != '<' || cursor[1] != 'S')
        return NULL;

    cursor += 2;
    *row = (mpd_dash_timeline_run){-1, -1, -1};
    for (;;) {
        const uint8_t *name = skip_space(cursor, end);
        if (end - name >= 2 && name[0] == '/' && name[1] == '>')
            return row->duration > 0 ? name + 2 : NULL;
        if (name == cursor || name == end)
            return NULL;

        int64_t *number = row_attribute(row, *name++);
        if (!number || *number >= 0)
            return NULL;
        const uint8_t *value = skip_space(name, end);
        if (value == end || *value++ != '=')
            return NULL;
        value = skip_space(value, end);
        if (value == end || (*value != '"' && *value != '\''))
            return NULL;

        uint8_t quote = *value++;
        uint64_t parsed;
        if (!mpd_read_decimal_prefix(&value, end, INT64_MAX, &parsed) || value == end || *value != quote)
            return NULL;
        *number = (int64_t)parsed;
        cursor = value + 1;
    }
}

static bool read_plain_rows(stream_writer *writer, int32_t length, int32_t *offset,
                            int32_t *declarations, int32_t max_declarations)
{
    const uint8_t *source = writer->source;
    const uint8_t *cursor = source + *offset;
    const uint8_t *end = source + length;
    bool adjacent = writer->run.rows != 0 && writer->run.end == *offset;
    for (;;) {
        const uint8_t *start = skip_space(cursor, end);
        mpd_dash_timeline_run row;
        const uint8_t *after = read_plain_row(start, end, &row);
        if (!after)
            break;

        if (*declarations >= max_declarations ||
            !append_row(writer, &row, (int32_t)(start - source), (int32_t)(after - source), adjacent))
            return false;
        ++*declarations;
        cursor = after;
        adjacent = true;
    }

    *offset = (int32_t)(cursor - source);
    return true;
}

static bool supported_attributes(const uint8_t *source, const mpd_xml_token *first, const mpd_xml_token *last,
                                 bool root)
{
    static const char dash_namespace[] = "urn:mpeg:dash:schema:mpd:2011";
    for (const mpd_xml_token *attr = first; attr != last; ++attr) {
        const uint8_t *name = source + attr->name_offset;
        const uint8_t *value = source + attr->offset;
        bool declaration = name_is(source, attr, "xmlns", 5) ||
            (attr->name_length > 6 && name[5] == ':' && match(name, 5, "xmlns", 5));
        if (declaration && (!root || (attr->name_length == 5 &&
                !match(value, attr->length, dash_namespace, (int32_t)sizeof(dash_namespace) - 1))))
            return false;
        if (root && name_is(source, attr, "type", 4) &&
            !match(value, attr->length, "static", 6) && !match(value, attr->length, "dynamic", 7))
            return false;
    }
    return true;
}

static uint8_t scope(const uint8_t *source, const mpd_xml_token *token, uint8_t parent)
{
    if (parent == STREAM_MPD && name_is(source, token, "Period", 6))
        return STREAM_PERIOD;
    if (parent == STREAM_PERIOD && name_is(source, token, "AdaptationSet", 13))
        return STREAM_ADAPTATION;
    if (parent == STREAM_ADAPTATION && name_is(source, token, "Representation", 14))
        return STREAM_REPRESENTATION;
    if (parent >= STREAM_MPD && parent <= STREAM_REPRESENTATION &&
        name_is(source, token, "SegmentTemplate", 15))
        return STREAM_TEMPLATE;
    if (parent == STREAM_TEMPLATE && name_is(source, token, "SegmentTimeline", 15))
        return STREAM_TIMELINE;
    return STREAM_OTHER;
}

int32_t mpd_dash_stream_compact_utf8(const uint8_t *source, int32_t length,
    int32_t max_declarations, uint8_t *output, int32_t capacity)
{
    if (!source || length <= 0 || max_declarations <= 0 || capacity < 0 || (capacity && !output))
        return MPD_DASH_INVALID;
    if (capacity == 0)
        return 0;

    uintptr_t from = (uintptr_t)source, to = (uintptr_t)output;
    if (from <= to ? to - from < (uintptr_t)length : from - to < (uintptr_t)capacity)
        return MPD_DASH_INVALID;

    if (!mpd_dash_xml_has_timeline_hint(source, length))
        return 0;

    mpd_xml_token tokens[stream_batch_capacity];
    mpd_xml_name names[stream_max_depth];
    uint8_t scopes[stream_max_depth];
    stream_writer writer = {.source = source, .output = output, .capacity = capacity};
    int32_t resume = 0, depth = 0, declarations = 0;
    bool root_seen = false;
    for (;;) {
        mpd_xml_progress progress = {0};
        int32_t scanned = mpd_scan_dash_xml_utf8_resume(source, length, tokens, stream_batch_capacity, resume, &progress);
        if (scanned < 0 && (scanned != MPD_DASH_CAPACITY || progress.written == 0))
            return 0;

        int32_t count = scanned >= 0 ? scanned : progress.written;
        for (int32_t i = 0; i < count; ++i) {
            const mpd_xml_token *token = tokens + i;
            uint8_t parent = depth > 0 ? scopes[depth - 1] : STREAM_OTHER;
            if (token->kind == MPD_XML_OPEN) {
                int32_t end = i + 1;
                while (end < count && tokens[end].kind == MPD_XML_ATTRIBUTE)
                    ++end;

                if (parent == STREAM_TIMELINE) {
                    if (declarations >= max_declarations ||
                        !read_row(&writer, token, tokens + end))
                        return 0;
                    ++declarations;
                } else {
                    bool root = depth == 0;
                    if ((root && (root_seen || !name_is(source, token, "MPD", 3))) ||
                        !supported_attributes(source, token + 1, tokens + end, root))
                        return 0;
                    uint8_t kind = root ? STREAM_MPD : scope(source, token, parent);
                    root_seen = true;
                    if (!(token->flags & MPD_XML_EMPTY)) {
                        if (depth == stream_max_depth)
                            return 0;
                        if (kind == STREAM_TIMELINE)
                            declarations = 0;
                        names[depth] = (mpd_xml_name){token->name_offset, token->name_length};
                        scopes[depth++] = kind;
                    }
                }
                i = end - 1;
            } else if (token->kind == MPD_XML_CLOSE) {
                if (depth == 0)
                    return 0;
                mpd_xml_name open = names[--depth];
                if (open.length != token->name_length)
                    return 0;
                for (int32_t n = 0; n < open.length; ++n) {
                    if (source[open.offset + n] != source[token->name_offset + n])
                        return 0;
                }
                if (parent == STREAM_TIMELINE && !flush(&writer))
                    return 0;
            } else if ((parent == STREAM_TIMELINE || depth == 0) && token->kind == MPD_XML_TEXT) {
                const uint8_t *text = source + token->offset;
                if (!whitespace(text, text + token->length))
                    return 0;
            } else if (parent == STREAM_TIMELINE || (depth == 0 && token->kind == MPD_XML_CDATA)) {
                return 0;
            }
        }

        if (scanned >= 0)
            break;
        if (depth > 0 && scopes[depth - 1] == STREAM_TIMELINE &&
            !read_plain_rows(&writer, length, &progress.offset, &declarations, max_declarations))
            return 0;
        resume = progress.offset | (int32_t)UINT32_C(0x80000000);
    }

    if (depth != 0 || writer.copy_start == 0 ||
        !append(&writer, source + writer.copy_start, length - writer.copy_start) ||
        writer.written >= length)
        return 0;
    return writer.written;
}

static int32_t seek_projected_marker(const mpd_xml_token *tokens, int32_t first, int32_t end,
    int32_t offset, bool sparse)
{
    if (sparse && end - first > 16 && tokens[first + 15].offset < offset) {
        first += 16;
        int32_t high = end;
        while (first < high) {
            const int32_t middle = first + (high - first) / 2;
            if (tokens[middle].offset < offset)
                first = middle + 1;
            else
                high = middle;
        }
    }
    while (first < end && tokens[first].offset < offset)
        ++first;
    return first;
}

static int32_t read_projected_snapshot(const mpd_dash_source *source, int32_t max_items,
    const mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace,
    int32_t length, int32_t count, bool has_timeline, bool has_repeated_timeline, bool *characters_valid,
    mpd_dash_stream_snapshot *result)
{
    mpd_dash_stream_snapshot snapshot;
    dash_xml_projection projection = {.sparse = length >= minimum_sparse_timeline_bytes && has_timeline};
    if (has_repeated_timeline) {
        int32_t repeats;
        const int32_t remaining = stream->xml_capacity - length;
        if (remaining >= (int32_t)sizeof repeats) {
            __builtin_memcpy(&repeats, stream->xml + length, sizeof repeats);
            if (repeats > 0 && repeats <= (remaining - (int32_t)sizeof repeats) /
                (int32_t)sizeof(dash_projected_timeline_run)) {
                projection.repeat_records = stream->xml + length + sizeof repeats;
                projection.repeat_count = repeats;
            }
        }
    }
    const int32_t status = dash_read_projected_xml_snapshot(stream->xml, length, max_items, workspace,
        &projection, characters_valid, &snapshot.snapshot);
    if (status == dash_xml_needs_cleaning)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    if (status < 0)
        return status;

    int32_t token = 0;
    const int32_t end = snapshot.snapshot.document.token_count;
    mpd_xml_token *tokens = workspace->tokens;
    const bool sparse_runs = count <= end / 16;
    for (int32_t i = 0; i < count; ++i) {
        const mpd_dash_stream_list_run *run = &stream->runs[i];
        token = seek_projected_marker(tokens, token, end, run->xml_offset, sparse_runs);
        if (run->long_prefixes == dash_source_timeline_span) {
            if (token == end || tokens[token].offset != run->xml_offset || tokens[token].kind != MPD_XML_OPEN ||
                workspace->names[token].namespace_id != 1 || workspace->names[token].kind != MPD_DASH_SEGMENTTIMELINE)
                return MPD_DASH_COMPACT_UNSUPPORTED;
            ++token;
            continue;
        }
        if (token == end || tokens[token].offset != run->xml_offset ||
            tokens[token].kind != MPD_XML_OPEN || !(tokens[token].flags & MPD_XML_EMPTY) ||
            run->rows <= 0 || run->rows > (INT32_MAX >> MPD_XML_DASH_LIST_RUN_SHIFT))
            return MPD_DASH_INVALID;
        tokens[token++].flags = MPD_XML_EMPTY | MPD_XML_DASH_LIST_RUN |
            (run->has_range ? MPD_XML_DASH_LIST_RANGE : 0) | (run->rows << MPD_XML_DASH_LIST_RUN_SHIFT);
    }

    if (has_repeated_timeline) {
        int32_t repeats = projection.repeat_count;
        if (repeats <= 0)
            return MPD_DASH_INVALID;
        const uint8_t *begin = projection.repeat_records;
        const bool sparse_repeats = repeats <= end / 16;
        token = 0;
        while (repeats > 0) {
            dash_projected_timeline_run run;
            --repeats;
            __builtin_memcpy(&run, begin + (size_t)repeats * sizeof run, sizeof run);
            token = seek_projected_marker(tokens, token, end, run.xml_offset, sparse_repeats);
            const bool cycle = run.rows < -(INT32_MAX >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT);
            const uint32_t rows = cycle ? (uint32_t)(run.rows - dash_cycle_record_base) :
                run.rows < 0 ? 0u - (uint32_t)run.rows : (uint32_t)run.rows;
            if (token == end || tokens[token].offset != run.xml_offset ||
                tokens[token].kind != MPD_XML_OPEN || tokens[token].flags != MPD_XML_EMPTY ||
                workspace->names[token].local_length != 1 || stream->xml[workspace->names[token].local_offset] != 'S' ||
                rows <= 1 || rows > (INT32_MAX >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT))
                return MPD_DASH_INVALID;
            if (run.rows < 0 && (workspace->names[token].namespace_id != 1 ||
                workspace->names[token].kind != MPD_DASH_TIMELINEENTRY))
                return MPD_DASH_COMPACT_UNSUPPORTED;
            tokens[token++].flags |= MPD_XML_DASH_TIMELINE_REPEAT | (cycle ? MPD_XML_DASH_TIMELINE_CYCLE : 0) |
                ((int32_t)rows << MPD_XML_DASH_TIMELINE_REPEAT_SHIFT);
        }
    }

    snapshot.snapshot.live.reserved |= dash_stream_snapshot_tag;
    snapshot.source = *source;
    snapshot.runs = stream->runs;
    snapshot.run_count = count;
    *result = snapshot;
    return 0;
}

static int32_t read_stream_snapshot(const mpd_dash_source *source, int32_t max_items,
    mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, mpd_dash_stream_snapshot *result, bool source_timelines)
{
    if (!workspace || !result || max_items <= 0)
        return MPD_DASH_INVALID;
    int32_t count;
    bool has_timeline, has_repeated_timeline, ordered_run;
    const int32_t length = dash_project_stream(source, stream, grow_input, grow_context, &count, &has_timeline,
        &has_repeated_timeline, &ordered_run, NULL, source_timelines);
    if (length <= 0)
        return length < 0 ? length : MPD_DASH_INVALID;
    const int32_t status = read_projected_snapshot(source, max_items, stream, workspace, length, count, has_timeline,
        has_repeated_timeline, NULL, result);
    if (status == 0 && ordered_run)
        result->snapshot.live.reserved |= dash_stream_ordered_run_tag;
    return status;
}

int32_t mpd_dash_read_stream_snapshot_utf8(const mpd_dash_source *source, int32_t max_items,
    const mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace, mpd_dash_stream_snapshot *result)
{
    if (!stream)
        return MPD_DASH_INVALID;
    mpd_dash_stream_workspace local = *stream;
    return read_stream_snapshot(source, max_items, &local, workspace, NULL, NULL, result, false);
}

int32_t dash_read_template_source_snapshot(const mpd_dash_source *source, int32_t max_items,
    const mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace, mpd_dash_stream_snapshot *result)
{
    if (!stream)
        return MPD_DASH_INVALID;
    mpd_dash_stream_workspace local = *stream;
    const int32_t status = read_stream_snapshot(source, max_items, &local, workspace, NULL, NULL, result, false);
    if (status != MPD_DASH_CAPACITY || local.run_capacity == 0)
        return status;
    return read_stream_snapshot(source, max_items, &local, workspace, NULL, NULL, result, true);
}

int32_t mpd_dash_read_adaptive_stream_snapshot_utf8(const mpd_dash_source *source, int32_t max_items,
    mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, mpd_dash_stream_snapshot *result)
{
    if (!stream || !grow_input ||
        (stream->input_capacity != MPD_DASH_STREAM_INITIAL_INPUT && stream->input_capacity != MPD_DASH_STREAM_MAX_INPUT))
        return MPD_DASH_INVALID;
    return read_stream_snapshot(source, max_items, stream, workspace, grow_input, grow_context, result, false);
}

static bool ensure_input(mpd_dash_stream_workspace *stream, int32_t capacity,
    mpd_dash_grow_input_fn grow_input, void *context)
{
    if (stream->input_capacity >= capacity)
        return true;
    uint8_t *input = grow_input(context, stream->input, capacity);
    if (!input)
        return false;
    stream->input = input;
    stream->input_capacity = capacity;
    return true;
}

static int32_t read_source_snapshot(const mpd_dash_source *source, int32_t max_items,
    mpd_dash_source_workspace *storage, const mpd_dash_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, mpd_dash_stream_snapshot *result)
{
    if (!source || !source->read_at || source->length <= 0 || !storage || !workspace || !grow_input ||
        !result || max_items <= 0)
        return MPD_DASH_INVALID;

    mpd_dash_stream_workspace *stream = &storage->stream;
    dash_stream_cursor retained = {0};
    const bool project = !storage->buffered && source->length > MPD_DASH_STREAM_MAX_INPUT;
    if (stream->input_capacity < 0 || (stream->input_capacity > 0) != (stream->input != NULL) ||
        storage->buffered_length < 0 || storage->buffered_length > stream->input_capacity ||
        (storage->buffered_length && (!storage->buffered || storage->buffered_length != source->length)) ||
        storage->projected_length < 0 || storage->projected_run_count < 0 ||
        (project && storage->projected_length && (!stream->xml || storage->projected_length > stream->xml_capacity ||
            storage->projected_run_count > stream->run_capacity || (storage->projected_run_count && !stream->runs))))
        return MPD_DASH_INVALID;

    if (project) {
        if (!ensure_input(stream, MPD_DASH_STREAM_INITIAL_INPUT, grow_input, grow_context))
            return MPD_DASH_CAPACITY;
        if (stream->input_capacity != MPD_DASH_STREAM_INITIAL_INPUT && stream->input_capacity != MPD_DASH_STREAM_MAX_INPUT)
            return MPD_DASH_INVALID;
        if (storage->projected_length == 0) {
            storage->buffered_parse_flags &= ~projected_characters_valid;
            int32_t count;
            bool has_timeline, has_repeated_timeline;
            const int32_t length = dash_project_stream(source, stream, grow_input, grow_context, &count, &has_timeline,
                &has_repeated_timeline, NULL, &retained, false);
            if (length > 0) {
                storage->projected_length = length;
                storage->projected_run_count = count;
                storage->projected_has_timeline = has_timeline;
                storage->projected_has_repeated_timeline = has_repeated_timeline;
            } else if (length != MPD_DASH_CAPACITY && length != MPD_DASH_COMPACT_UNSUPPORTED) {
                return length < 0 ? length : MPD_DASH_INVALID;
            }
        }
        if (storage->projected_length) {
            bool characters_valid = (storage->buffered_parse_flags & projected_characters_valid) != 0;
            const int32_t status = read_projected_snapshot(source, max_items, stream, workspace,
                storage->projected_length, storage->projected_run_count, storage->projected_has_timeline,
                storage->projected_has_repeated_timeline, &characters_valid, result);
            if (characters_valid)
                storage->buffered_parse_flags |= projected_characters_valid;
            if (status != MPD_DASH_COMPACT_UNSUPPORTED)
                return status;
        }
        mpd_log_emit(MPD_LOG_VERBOSE, "dash", "Falling back to a buffered MPD after source projection", 0);
    }

    storage->buffered = true;
    storage->buffered_parse_flags &= ~projected_characters_valid;
    storage->projected_has_timeline = false;
    storage->projected_has_repeated_timeline = false;
    storage->projected_length = storage->projected_run_count = 0;
    if (storage->buffered_length == 0) {
        if (!ensure_input(stream, source->length, grow_input, grow_context))
            return MPD_DASH_CAPACITY;
        // The resize callback preserves this cache block. Move it before reading either gap.
        if (retained.buffer_offset > 0) {
            uint8_t *input = stream->input;
            if (retained.buffer_offset >= retained.buffered) {
                __builtin_memcpy(input + retained.buffer_offset, input, (size_t)retained.buffered);
            } else {
                for (int32_t i = retained.buffered; i > 0; --i)
                    input[retained.buffer_offset + i - 1] = input[i - 1];
            }
        }
        int32_t offset = 0;
        while (offset < source->length) {
            if (retained.buffered > 0 && offset == retained.buffer_offset) {
                offset += retained.buffered;
                continue;
            }
            const int32_t end = offset < retained.buffer_offset ? retained.buffer_offset : source->length;
            const int32_t remaining = end - offset;
            const int32_t read = source->read_at(source->context, offset, stream->input + offset, remaining);
            if (read <= 0 || read > remaining)
                return MPD_DASH_INVALID;
            offset += read;
        }
        storage->buffered_length = offset;
        storage->buffered_parse_flags = 0;
    }

    mpd_dash_stream_snapshot value;
    if (!(storage->buffered_parse_flags & buffered_hint_known)) {
        const bool sparse = storage->buffered_length >= minimum_sparse_timeline_bytes &&
            dash_xml_has_sparse_hint(stream->input, storage->buffered_length);
        storage->buffered_parse_flags = buffered_hint_known | (sparse ? buffered_sparse_hint : 0);
    }
    bool characters_valid = (storage->buffered_parse_flags & buffered_characters_valid) != 0;
    const int32_t status = dash_read_buffered_source_snapshot(stream->input, storage->buffered_length,
        max_items, workspace, (storage->buffered_parse_flags & buffered_sparse_hint) != 0,
        &characters_valid, &value.snapshot);
    if (characters_valid)
        storage->buffered_parse_flags |= buffered_characters_valid;
    if (status >= 0) {
        value.source = (mpd_dash_source){0};
        value.runs = NULL;
        value.run_count = 0;
        *result = value;
    }
    return status;
}

int32_t mpd_dash_read_source_snapshot_utf8(const mpd_dash_source *source, int32_t max_items,
    mpd_dash_source_workspace *storage, const mpd_dash_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, mpd_dash_stream_snapshot *result)
{
    const int32_t status = read_source_snapshot(source, max_items, storage, workspace, grow_input, grow_context, result);
    if (status < 0)
        return mpd_log_result(MPD_LOG_DASH, status, MPD_LOG_DEBUG, "dash", "DASH snapshot from source");
    mpd_log_values(MPD_LOG_DEBUG, "dash", "Parsed DASH snapshot from source",
        "tracks", result->snapshot.document.track_count, "bytes", source->length);
    return status;
}
