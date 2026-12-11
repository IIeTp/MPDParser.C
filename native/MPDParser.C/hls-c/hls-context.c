#include "hls-expansion-lines.h"
#include "mpd_hls.h"
#include "../mpd-log-internal.h"

static_assert(sizeof(mpd_hls_expansion_requirements) == 24 &&
    offsetof(mpd_hls_expansion_requirements, expanded_bytes) == 20, "HLS expansion requirements ABI");
enum {
    DEFINE_NAME, DEFINE_VALUE, DEFINE_IMPORT, DEFINE_QUERY,
    DEFAULT_EXPANDED_LIMIT = 64 * 1024 * 1024
};

static const mpd_hls_variable *find_variable(const mpd_hls_variable *values, int32_t count,
                                             const uint8_t *name, int32_t length)
{
    for (int32_t i = 0; i < count; ++i) {
        const mpd_hls_variable *value = values + i;
        if (value->name && value->name_length == length &&
            mpd_match_ascii_prefix(value->name, (size_t)length, (const char *)name, (size_t)length, false))
            return value;
    }
    return NULL;
}

static bool absolute_url(const uint8_t *url, int32_t length)
{
    if (!url || length <= 1 || (unsigned)((url[0] | 32) - 'a') > 25)
        return false;
    for (int32_t i = 1; i < length; ++i) {
        unsigned ch = url[i];
        if (ch == ':')
            return i < length - 1;
        if (ch == '+' || ch == '-' || ch == '.')
            continue;
        if ((ch | 32) - 'a' > 25 && ch - '0' > 9)
            return false;
    }
    return false;
}

static int32_t read_definition(const uint8_t *attributes, int32_t length,
    const mpd_hls_variable_options *options, mpd_hls_variable *variable, int32_t *encoded_length)
{
    mpd_hls_line fields[4];
    int32_t parsed = mpd_parse_hls_define_utf8(attributes, length, fields);
    if (parsed == 2)
        return 0;
    if (parsed != 1)
        return MPD_HLS_INVALID;

    unsigned mask = 0;
    for (int i = 0; i < 4; ++i)
        mask |= (unsigned)(fields[i].start >= 0) << i;
    *encoded_length = 0;
    if (mask == ((1u << DEFINE_NAME) | (1u << DEFINE_VALUE))) {
        *variable = (mpd_hls_variable){attributes + fields[DEFINE_NAME].start, fields[DEFINE_NAME].length,
            attributes + fields[DEFINE_VALUE].start, fields[DEFINE_VALUE].length};
    } else if (mask == (1u << DEFINE_IMPORT)) {
        const mpd_hls_line field = fields[DEFINE_IMPORT];
        const mpd_hls_variable *import = find_variable(options->master_variables, options->master_variable_count,
                                                     attributes + field.start, field.length);
        if (!import)
            return MPD_HLS_INVALID;
        *variable = (mpd_hls_variable){attributes + field.start, field.length, import->value, import->value_length};
    } else if (mask == (1u << DEFINE_QUERY)) {
        const mpd_hls_line field = fields[DEFINE_QUERY];
        const uint8_t *url = options->effective_url;
        if (!absolute_url(url, options->effective_url_length))
            return MPD_HLS_INVALID;
        mpd_hls_line raw;
        const uint8_t *name = attributes + field.start;
        int32_t needed = mpd_hls_find_query_variable_utf8(url, options->effective_url_length, name, field.length, &raw);
        if (needed <= 0)
            return MPD_HLS_INVALID;
        *variable = (mpd_hls_variable){name, field.length, url + raw.start, needed};
        if (needed != raw.length)
            *encoded_length = raw.length;
    } else {
        return MPD_HLS_INVALID;
    }
    return 1;
}

static int32_t define_variable(const uint8_t *attributes, int32_t length,
    const mpd_hls_variable_options *options, const mpd_hls_variable_workspace *work, int32_t count, int32_t *query_used)
{
    mpd_hls_variable variable;
    int32_t encoded_length;
    int32_t status = read_definition(attributes, length, options, &variable, &encoded_length);
    if (status <= 0)
        return status;
    if (encoded_length != 0) {
        if (variable.value_length > work->query_capacity - *query_used)
            return MPD_HLS_CAPACITY;
        uint8_t *value = work->query_values + *query_used;
        if (mpd_hls_decode_query_value_utf8(variable.value, encoded_length, value, variable.value_length) !=
            variable.value_length)
            return MPD_HLS_INVALID;
        variable.value = value;
        *query_used += variable.value_length;
    }

    if (mpd_hls_validate_variable_utf8(variable.name, variable.name_length, variable.value, variable.value_length) != 0 ||
        find_variable(work->variables, count, variable.name, variable.name_length))
        return MPD_HLS_INVALID;
    if (count == work->variable_capacity)
        return MPD_HLS_CAPACITY;
    work->variables[count] = variable;
    return 1;
}

static const mpd_hls_variable_options default_variable_options;

static bool valid_variable_options(const mpd_hls_variable_options *options)
{
    return options->master_variable_count >= 0 &&
        (options->master_variable_count == 0 || options->master_variables) && options->max_expanded_bytes >= 0;
}

static int64_t expansion_limit(const mpd_hls_variable_options *options)
{
    return options->max_expanded_bytes > 0 ? options->max_expanded_bytes : DEFAULT_EXPANDED_LIMIT;
}

typedef struct {
    const uint8_t *source;
    const mpd_hls_variable_options *options;
    mpd_hls_variable *scratch;
    int32_t scratch_capacity;
    mpd_hls_expansion_requirements sizes;
    int64_t expanded_length;
    int64_t query_bytes;
} expansion_measurement;

static int32_t measure_definition(expansion_measurement *measurement, const uint8_t *attributes, int32_t length)
{
    mpd_hls_variable variable;
    int32_t encoded_length;
    int32_t status = read_definition(attributes, length, measurement->options, &variable, &encoded_length);
    if (status <= 0)
        return status;

    if (encoded_length != 0) {
        if (mpd_hls_validate_variable_utf8(variable.name, variable.name_length, NULL, 0) != 0 ||
            mpd_hls_measure_query_variable_value_utf8(variable.value, encoded_length) != variable.value_length)
            return MPD_HLS_INVALID;
        measurement->query_bytes += variable.value_length;
        variable.value = NULL;
    } else if (mpd_hls_validate_variable_utf8(variable.name, variable.name_length, variable.value, variable.value_length) != 0) {
        return MPD_HLS_INVALID;
    }

    int32_t count = measurement->sizes.variables++;
    if (count <= measurement->scratch_capacity &&
        find_variable(measurement->scratch, count, variable.name, variable.name_length))
        return MPD_HLS_INVALID;
    if (count < measurement->scratch_capacity)
        measurement->scratch[count] = variable;
    return 0;
}

static int32_t measure_variable_token(void *state, variable_token token)
{
    expansion_measurement *measurement = state;
    ++measurement->sizes.tokens;
    const uint8_t *value = measurement->source + token.start;
    if (token.kind == VARIABLE_DEFINITION)
        return measure_definition(measurement, value, token.length);
    if (token.kind != VARIABLE_REFERENCE)
        return MPD_HLS_INVALID;

    // After scratch fills, keep counting definitions for an exact retry.
    if (measurement->sizes.variables > measurement->scratch_capacity)
        return 0;
    const mpd_hls_variable *variable = find_variable(measurement->scratch, measurement->sizes.variables,
                                                     value + 2, token.length - 3);
    if (!variable)
        return MPD_HLS_INVALID;
    ++measurement->sizes.edits;
    measurement->expanded_length += (int64_t)variable->value_length - token.length;
    return 0;
}

static int32_t measure_expansion(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, mpd_hls_variable *scratch, int32_t scratch_capacity,
    mpd_hls_expansion_requirements *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_expansion_requirements){0};
    if (length <= 0 || !source || scratch_capacity < 0 || (scratch_capacity > 0 && !scratch) ||
        mpd_validate_utf8(source, length) < 0)
        return MPD_HLS_INVALID;
    if (!options)
        options = &default_variable_options;
    if (!valid_variable_options(options))
        return MPD_HLS_INVALID;

    expansion_measurement measurement = {
        .source = source, .options = options, .scratch = scratch, .scratch_capacity = scratch_capacity,
        .expanded_length = length
    };
    const uint8_t *end = source + length;
    const uint8_t *cursor = source;
    mpd_hls_line line;
    int32_t first_reference;
    while (mpd_hls_next_variable_line_utf8(source, end, &cursor, &line, &first_reference)) {
        ++measurement.sizes.lines;
        int32_t status = mpd_hls_visit_variable_line_utf8(source, line,
            first_reference, measure_variable_token, &measurement);
        if (status < 0)
            return status;
    }
    if (measurement.sizes.variables > scratch_capacity) {
        result->variables = measurement.sizes.variables;
        return MPD_HLS_CAPACITY;
    }
    if (measurement.expanded_length > expansion_limit(options) || measurement.expanded_length > INT32_MAX)
        return MPD_HLS_EXPANDED_LIMIT;

    // Each decoded query value belongs to a distinct key, so their total fits in the URL length.
    measurement.sizes.query_bytes = (int32_t)measurement.query_bytes;
    if (measurement.sizes.edits != 0)
        measurement.sizes.expanded_bytes = (int32_t)measurement.expanded_length;
    *result = measurement.sizes;
    return 0;
}

int32_t mpd_hls_measure_expansion_utf8(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, mpd_hls_variable *scratch, int32_t scratch_capacity,
    mpd_hls_expansion_requirements *result)
{
    const int32_t status = measure_expansion(source, length, options, scratch, scratch_capacity, result);
    if (status < 0)
        return mpd_log_result(MPD_LOG_HLS_VARIABLES, status, MPD_LOG_TRACE, "hls.variables", "HLS variable expansion sizing");
    if (result->edits)
        mpd_log_values(MPD_LOG_TRACE, "hls.variables", "Measured HLS variable expansion",
            "substitutions", result->edits, "expanded_bytes", result->expanded_bytes);
    return status;
}

typedef struct {
    int32_t edit_count, expanded_bytes, variable_count;
} mpd_hls_prepared_expansion;

typedef struct {
    const uint8_t *source;
    const mpd_hls_variable_options *options;
    const mpd_hls_variable_workspace *work;
    int32_t variable_count, query_used;
} expansion_table;

// An accepted definition returns zero. An accepted reference returns one and its value.
static inline int32_t apply_variable_token(expansion_table *table, variable_token token,
    const mpd_hls_variable **reference)
{
    const uint8_t *value = table->source + token.start;
    if (token.kind == VARIABLE_DEFINITION) {
        const int32_t added = define_variable(value, token.length, table->options, table->work,
            table->variable_count, &table->query_used);
        if (added < 0)
            return added;
        table->variable_count += added;
        return 0;
    }
    if (token.kind != VARIABLE_REFERENCE)
        return MPD_HLS_INVALID;
    *reference = find_variable(table->work->variables, table->variable_count, value + 2, token.length - 3);
    return *reference ? 1 : MPD_HLS_INVALID;
}

static int32_t prepare_expansion_utf8(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, const mpd_hls_variable_workspace *work,
    mpd_hls_prepared_expansion *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_prepared_expansion){0};
    if (length <= 0 || !source || !work ||
        work->edit_capacity < 0 || (work->edit_capacity > 0 && !work->edits) ||
        work->variable_capacity < 0 || (work->variable_capacity > 0 && !work->variables) ||
        work->query_capacity < 0 || (work->query_capacity > 0 && !work->query_values) ||
        mpd_validate_utf8(source, length) < 0)
        return MPD_HLS_INVALID;

    if (!options)
        options = &default_variable_options;
    if (!valid_variable_options(options))
        return MPD_HLS_INVALID;

    int32_t lines = mpd_scan_hls_variable_lines_utf8(source, length, work->lines, work->line_capacity);
    if (lines < 0)
        return lines;
    int32_t tokens = mpd_hls_plan_variable_tokens_utf8(source, length, work->lines, lines, work->tokens,
                                                      work->token_capacity);
    if (tokens < 0)
        return tokens;
    expansion_table table = {.source = source, .options = options, .work = work};
    int32_t edits = 0;
    for (int32_t i = 0; i < tokens; ++i) {
        const variable_token token = work->tokens[i];
        const mpd_hls_variable *variable;
        const int32_t status = apply_variable_token(&table, token, &variable);
        if (status < 0)
            return status;
        if (status == 0)
            continue;
        if (edits == work->edit_capacity)
            return MPD_HLS_CAPACITY;
        work->edits[edits++] = (variable_edit_utf8){variable->value, token.start, token.length, variable->value_length};
    }

    int32_t size = mpd_hls_expand_variable_edits_utf8(source, length, work->edits, edits, expansion_limit(options),
                                                     NULL, 0);
    if (size < 0)
        return size;
    *result = (mpd_hls_prepared_expansion){edits, size, table.variable_count};
    return 0;
}

static int32_t expand_with_context(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, const mpd_hls_variable_workspace *work, mpd_hls_expansion *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_expansion){0};
    if (!work || work->expanded_capacity < 0 || (work->expanded_capacity > 0 && !work->expanded))
        return MPD_HLS_INVALID;

    mpd_hls_prepared_expansion prepared;
    int32_t status = prepare_expansion_utf8(source, length, options, work, &prepared);
    if (status < 0)
        return status;
    if (prepared.edit_count != 0) {
        if (!work->expanded || prepared.expanded_bytes > work->expanded_capacity)
            return MPD_HLS_CAPACITY;
        int64_t limit = expansion_limit(options ? options : &default_variable_options);
        int32_t written = mpd_hls_expand_variable_edits_utf8(source, length, work->edits, prepared.edit_count,
                                                            limit, work->expanded, work->expanded_capacity);
        if (written != prepared.expanded_bytes)
            return MPD_HLS_INVALID;
        source = work->expanded;
    }
    *result = (mpd_hls_expansion){source, prepared.expanded_bytes, prepared.variable_count};
    return 0;
}

int32_t mpd_hls_expand_with_context_utf8(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, const mpd_hls_variable_workspace *work, mpd_hls_expansion *result)
{
    const int32_t status = expand_with_context(source, length, options, work, result);
    if (status < 0)
        return mpd_log_result(MPD_LOG_HLS_VARIABLES, status, MPD_LOG_TRACE, "hls.variables", "HLS variable expansion");
    if (result->source != source)
        mpd_log_values(MPD_LOG_DEBUG, "hls.variables", "Expanded playlist variables",
            "input_bytes", length, "output_bytes", result->source_length);
    return status;
}

typedef struct {
    expansion_table table;
    int64_t expanded_length;
    int32_t edit_count;
} replay_preparation;

static int32_t validate_replay_token(void *state, variable_token token)
{
    replay_preparation *preparation = state;
    const mpd_hls_variable *variable;
    const int32_t status = apply_variable_token(&preparation->table, token, &variable);
    if (status <= 0)
        return status;
    preparation->expanded_length += (int64_t)variable->value_length - token.length;
    ++preparation->edit_count;
    return 0;
}

static void next_variable_slice(mpd_hls_expansion_lines *lines, const uint8_t *end)
{
    if (!mpd_hls_next_variable_line_utf8(lines->source, end, &lines->scan_cursor,
        &lines->next_variable, &lines->first_reference))
        lines->next_variable = (mpd_hls_line){0};
}

int32_t mpd_hls_prepare_expansion_replay_utf8(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, const mpd_hls_variable_workspace *work,
    mpd_hls_expansion_lines *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_expansion_lines){0};
    if (length <= 0 || !source || !work ||
        work->variable_capacity < 0 || (work->variable_capacity > 0 && !work->variables) ||
        work->query_capacity < 0 || (work->query_capacity > 0 && !work->query_values) ||
        mpd_validate_utf8(source, length) < 0)
        return MPD_HLS_INVALID;
    if (!options)
        options = &default_variable_options;
    if (!valid_variable_options(options))
        return MPD_HLS_INVALID;

    const uint8_t *end = source + length;
    mpd_hls_expansion_lines lines = {
        .source = source, .scan_cursor = source, .variables = work->variables, .length = length
    };
    next_variable_slice(&lines, end);

    replay_preparation preparation = {
        .table = {.source = source, .options = options, .work = work}, .expanded_length = length
    };
    for (mpd_hls_expansion_lines scan = lines; scan.next_variable.length != 0; next_variable_slice(&scan, end)) {
        const int32_t status = mpd_hls_visit_variable_line_utf8(source, scan.next_variable,
            scan.first_reference, validate_replay_token, &preparation);
        if (status < 0)
            return status;
    }
    if (preparation.expanded_length > expansion_limit(options) || preparation.expanded_length > INT32_MAX)
        return MPD_HLS_EXPANDED_LIMIT;

    lines.variable_count = preparation.table.variable_count;
    lines.edit_count = preparation.edit_count;
    *result = lines;
    return 0;
}

typedef struct {
    const mpd_hls_expansion_lines *lines;
    uint8_t *output;
    int64_t length;
    int32_t capacity, position;
    bool replaced;
} line_replay;

static void append_replay(line_replay *replay, const uint8_t *bytes, int32_t length)
{
    const int64_t next = replay->length + length;
    if (replay->output && length != 0 && next <= replay->capacity)
        __builtin_memcpy(replay->output + replay->length, bytes, (size_t)length);
    replay->length = next;
}

typedef struct {
    hls_source_expansion *state;
    expansion_table table;
    line_replay replay;
    int32_t raw_length;
} source_expansion_block;

static int32_t own_source_definition(source_expansion_block *block, const uint8_t **text, int32_t length)
{
    const uintptr_t offset = (uintptr_t)*text - (uintptr_t)block->table.source;
    if (length == 0 || offset >= (uint32_t)block->raw_length)
        return 0;
    hls_source_expansion *state = block->state;
    const mpd_hls_source_variable_workspace *work = state->workspace;
    if (length > work->definition_capacity - state->definition_bytes)
        return MPD_HLS_CAPACITY;
    uint8_t *owned = work->definitions + state->definition_bytes;
    __builtin_memcpy(owned, *text, (size_t)length);
    state->definition_bytes += length;
    *text = owned;
    return 0;
}

static int32_t expand_source_token(void *context, variable_token token)
{
    source_expansion_block *block = context;
    const int32_t previous = block->table.variable_count;
    const mpd_hls_variable *reference;
    const int32_t status = apply_variable_token(&block->table, token, &reference);
    if (status < 0)
        return status;
    if (status == 0) {
        if (block->table.variable_count == previous)
            return 0;
        // Definitions in this window must survive the next raw refill.
        mpd_hls_variable *variable = block->table.work->variables + previous;
        const int32_t name = own_source_definition(block, &variable->name, variable->name_length);
        return name < 0 ? name : own_source_definition(block, &variable->value, variable->value_length);
    }

    line_replay *replay = &block->replay;
    append_replay(replay, block->table.source + replay->position, token.start - replay->position);
    append_replay(replay, reference->value, reference->value_length);
    replay->position = token.start + token.length;
    replay->replaced = true;
    block->state->expanded_length += (int64_t)reference->value_length - token.length;
    return replay->length > replay->capacity ? MPD_HLS_CAPACITY : 0;
}

int32_t hls_expand_source_block(hls_source_expansion *state, bool restart, bool raw_validated,
    const uint8_t *raw, int32_t raw_length, const uint8_t **expanded, int32_t *expanded_length)
{
    if (restart) {
        if (!valid_variable_options(&state->options))
            return MPD_HLS_INVALID;
        state->expanded_length = 0;
        state->variable_count = state->query_used = state->definition_bytes = 0;
    }
    if (!raw_validated && mpd_validate_utf8(raw, raw_length) < 0)
        return MPD_HLS_INVALID;
    state->expanded_length += raw_length;
    const mpd_hls_source_variable_workspace *work = state->workspace;
    source_expansion_block block = {
        .state = state, .raw_length = raw_length,
        .table = {.source = raw, .options = &state->options, .work = &work->variables,
            .variable_count = state->variable_count, .query_used = state->query_used},
        .replay = {.output = work->block, .capacity = work->block_capacity}
    };
    const uint8_t *cursor = raw, *end = raw + raw_length;
    mpd_hls_line slice;
    int32_t first;
    while (mpd_hls_next_variable_line_utf8(raw, end, &cursor, &slice, &first)) {
        const int32_t status = mpd_hls_visit_variable_line_utf8(raw, slice, first, expand_source_token, &block);
        if (status < 0)
            return status;
    }
    if (state->expanded_length > expansion_limit(&state->options) || state->expanded_length > INT32_MAX)
        return MPD_HLS_EXPANDED_LIMIT;
    state->variable_count = block.table.variable_count;
    state->query_used = block.table.query_used;
    if (!block.replay.replaced) {
        *expanded = raw;
        *expanded_length = raw_length;
        return 0;
    }
    append_replay(&block.replay, raw + block.replay.position, raw_length - block.replay.position);
    if (block.replay.length > block.replay.capacity)
        return MPD_HLS_CAPACITY;
    *expanded = block.replay.length != 0 ? work->block : raw;
    *expanded_length = (int32_t)block.replay.length;
    return 0;
}

static int32_t replay_token(void *state, variable_token token)
{
    line_replay *replay = state;
    if (token.kind == VARIABLE_DEFINITION)
        return 0;
    if (token.kind != VARIABLE_REFERENCE)
        return MPD_HLS_INVALID;

    const mpd_hls_expansion_lines *lines = replay->lines;
    const uint8_t *source = lines->source;
    // Preparation verified that each reference already had a unique definition.
    const mpd_hls_variable *variable = find_variable(lines->variables, lines->variable_count,
        source + token.start + 2, token.length - 3);
    if (!variable)
        return MPD_HLS_INVALID;
    // Both the input and every value were validated in preparation. The ASCII
    // token boundaries preserve UTF-8, and values cannot introduce CR or LF.
    append_replay(replay, source + replay->position, token.start - replay->position);
    append_replay(replay, variable->value, variable->value_length);
    replay->position = token.start + token.length;
    replay->replaced = true;
    return 0;
}

static int32_t read_expansion_line(mpd_hls_expansion_lines *lines, uint8_t *scratch, int32_t scratch_capacity,
    mpd_hls_expansion_line *line, bool measure)
{
    if (lines->offset == lines->length)
        return 0;

    const uint8_t *start = lines->source + lines->offset;
    const uint8_t *end = lines->source + lines->length;
    const uint8_t *line_end = start;
    if (lines->next_variable.start == lines->offset && lines->next_variable.length != 0)
        line_end += lines->next_variable.length;
    if (line_end != end && *line_end != '\n')
        line_end = mpd_find_either_byte(line_end, end, '\n', '\n');
    const int32_t line_end_offset = (int32_t)(line_end - lines->source);
    const int32_t next_offset = line_end_offset + (line_end < end);
    if (lines->next_variable.length == 0 || lines->next_variable.start >= line_end_offset) {
        *line = (mpd_hls_expansion_line){start, (int32_t)(line_end - start), false};
        lines->offset = next_offset;
        return 1;
    }

    mpd_hls_expansion_lines next = *lines;
    line_replay replay = {.lines = lines, .output = scratch, .capacity = scratch_capacity, .position = lines->offset};
    // Variable syntax stops at either CR or LF. Playback consumes one LF line
    // and may contain several of those slices, including their literal CRs.
    do {
        const int32_t status = mpd_hls_visit_variable_line_utf8(lines->source, next.next_variable,
            next.first_reference, replay_token, &replay);
        if (status < 0)
            return status;
        next_variable_slice(&next, end);
    } while (next.next_variable.length != 0 && next.next_variable.start < line_end_offset);

    if (replay.replaced)
        append_replay(&replay, lines->source + replay.position, line_end_offset - replay.position);
    else
        replay.length = line_end - start;
    const bool uses_scratch = replay.replaced && replay.length != 0;
    *line = (mpd_hls_expansion_line){uses_scratch ? scratch : start, (int32_t)replay.length, uses_scratch};
    if (uses_scratch && !measure && (!scratch || replay.length > scratch_capacity)) {
        line->bytes = NULL;
        return MPD_HLS_CAPACITY;
    }
    next.offset = next_offset;
    *lines = next;
    return 1;
}

int32_t mpd_hls_measure_expansion_line_scratch_utf8(mpd_hls_expansion_lines lines)
{
    int32_t max_length = 0;
    mpd_hls_expansion_line line;
    int32_t status;
    while ((status = read_expansion_line(&lines, NULL, 0, &line, true)) > 0) {
        if (line.scratch_backed && line.length > max_length)
            max_length = line.length;
    }
    return status < 0 ? status : max_length;
}

int32_t mpd_hls_next_expansion_line_utf8(mpd_hls_expansion_lines *lines,
    uint8_t *scratch, int32_t scratch_capacity, mpd_hls_expansion_line *line)
{
    return read_expansion_line(lines, scratch, scratch_capacity, line, false);
}
