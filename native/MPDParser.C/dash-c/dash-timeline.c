#include "dash-timeline.h"
#include "dash-live-internal.h"
#include "dash-file.h"
#include "dash-timeline-row.h"
#include "../mpd-decimal-integer.h"

static_assert(sizeof(mpd_dash_timeline_run) == 24, "Timeline record ABI");

enum {
    TIMELINE_INVALID = -1,
    TIMELINE_CAPACITY = -2,
    TIMELINE_FALLBACK = -3,
    TIMELINE_PATTERN = INT32_MIN
};

static inline int32_t timeline_end(dash_xml_view xml, int32_t timeline)
{
    if (!xml.text || xml.text_length <= 0 || !xml.tokens || !xml.names || timeline < 0 || timeline >= xml.token_count ||
        xml.names[timeline].namespace_id != 1 || xml.names[timeline].kind != MPD_DASH_SEGMENTTIMELINE)
        return TIMELINE_INVALID;
    return dash_xml_content_end(xml.tokens, xml.names, xml.token_count, timeline);
}

[[gnu::noinline]] static const uint8_t *read_qualified_row(const uint8_t *row,
    const dash_timeline_cursor *cursor, mpd_dash_timeline_run *output)
{
    return dash_read_prefixed_timeline_row(row, cursor->end, cursor->prefix, cursor->prefix_bytes, output);
}

[[gnu::noinline]] static bool read_duration_cycle(dash_xml_view xml, int32_t first, int32_t next,
    int32_t count, dash_timeline_cursor *cursor)
{
    if (next - first != 1 || xml.tokens[first].kind != MPD_XML_ATTRIBUTE ||
        xml.names[first].namespace_id != 0 || !dash_xml_name_is(xml, first, "q", 1))
        return false;
    const mpd_xml_token *attribute = xml.tokens + first;
    const unsigned size = (unsigned)attribute->length;
    if (size < 8 || size > 4 * dash_cycle_max_period || size % 4 != 0 ||
        attribute->offset < 0 || attribute->offset > xml.text_length - attribute->length ||
        count <= 0 || count % (int32_t)(size / 4) != 0)
        return false;
    uint64_t packed = 0;
    const uint8_t *digits = xml.text + attribute->offset;
    for (unsigned i = 0; i < size; i += 4) {
        int64_t duration;
        if (!mpd_read_short_decimal(digits + i, digits + i + 4, &duration) || duration <= 0)
            return false;
        packed |= (uint64_t)duration << (i / 4 * dash_cycle_digit_bits);
    }
    cursor->copies = count;
    cursor->repeated_duration = (int64_t)packed;
    cursor->repeated_time = -(int64_t)(size / 4 - 1) * dash_cycle_digit_bits;
    return true;
}

static inline int32_t read_next_row(dash_xml_view xml, dash_timeline_cursor *cursor, int32_t end,
    mpd_dash_timeline_run *output, bool certified_sparse, int32_t *skipped, bool extended)
{
    const mpd_xml_token *tokens = xml.tokens;
    const mpd_xml_resolved *names = xml.names;
    const uint8_t *text = xml.text;
    int32_t length = xml.text_length;
    for (;;) {
        if (cursor->copies > 0) {
            if (skipped) {
                *skipped += cursor->copies;
                cursor->copies = 0;
                continue;
            }
            --cursor->copies;
            const int64_t time = cursor->repeated_time;
            if (extended && time < 0) {
                const uint64_t packed = (uint64_t)cursor->repeated_duration;
                const uint64_t duration = packed & ((UINT64_C(1) << dash_cycle_digit_bits) - 1);
                cursor->repeated_duration = (int64_t)((packed >> dash_cycle_digit_bits) | (duration << -time));
                *output = (mpd_dash_timeline_run){.duration = (int64_t)duration};
                return 1;
            }
            if (time > 0)
                cursor->repeated_time += cursor->repeated_duration;
            *output = (mpd_dash_timeline_run){.time = time, .duration = cursor->repeated_duration};
            return 1;
        }
        if (cursor->row != cursor->end) {
            if (skipped) {
                *skipped += cursor->sparse_remaining;
                cursor->row = cursor->end;
                continue;
            }
            const uint8_t *row = dash_timeline_space(cursor->row, cursor->end);
            const uint8_t *after = extended && cursor->prefix_bytes ?
                read_qualified_row(row, cursor, output) :
                dash_read_plain_timeline_row(row, cursor->end, output);
            if (!after)
                return TIMELINE_INVALID;
            cursor->row = after;
            if (certified_sparse)
                --cursor->sparse_remaining;
            return 1;
        }
        if (cursor->token >= end)
            return 0;
        int32_t child = cursor->token;
        if (tokens[child].kind != MPD_XML_OPEN) {
            ++cursor->token;
            continue;
        }

        int32_t next = dash_xml_next_child(tokens, names, child, end);
        if (next < 0)
            return TIMELINE_INVALID;
        cursor->token = next;

        if (names[child].namespace_id == 1 && names[child].kind == MPD_DASH_TIMELINEENTRY) {
            if (tokens[child].flags & MPD_XML_DASH_TIMELINE_RUN) {
                const int32_t offset = tokens[child].offset, bytes = tokens[child].length;
                if (offset < 0 || bytes <= 0 || offset > length - bytes)
                    return TIMELINE_INVALID;
                cursor->row = text + offset;
                cursor->end = cursor->row + bytes;
                if (extended) {
                    cursor->prefix_bytes = 0;
                    const int32_t name_length = tokens[child].name_length;
                    if (name_length > 1) {
                        if (name_length < 3 || name_length >= bytes || cursor->row[0] != '<' ||
                            cursor->row[name_length - 1] != ':')
                            return TIMELINE_INVALID;
                        cursor->prefix_bytes = name_length - 1;
                        cursor->prefix = cursor->row + 1;
                    }
                }
                if (certified_sparse)
                    cursor->sparse_remaining = tokens[child].flags >> MPD_XML_DASH_TIMELINE_RUN_SHIFT;
                continue;
            }
            const int32_t first = child + 1;
            if (extended && (tokens[child].flags & MPD_XML_DASH_TIMELINE_CYCLE)) {
                const int32_t count = tokens[child].flags >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT;
                if (!read_duration_cycle(xml, first, next, count, cursor))
                    return TIMELINE_INVALID;
                continue;
            }
            if (next - first == 1 && tokens[first].kind == MPD_XML_ATTRIBUTE) {
                const mpd_xml_resolved *name = names + first;
                if (name->namespace_id == 0 && name->local_length == 1 &&
                    (uint32_t)name->local_offset < (uint32_t)length && text[name->local_offset] == 'd') {
                    const int32_t offset = tokens[first].offset;
                    const int32_t value_length = tokens[first].length;
                    if (offset < 0 || value_length < 0 || offset > length - value_length)
                        return TIMELINE_INVALID;
                    int64_t duration;
                    if (value_length <= 18 &&
                        mpd_read_short_decimal(text + offset, text + offset + value_length, &duration)) {
                        if (tokens[child].flags & MPD_XML_DASH_TIMELINE_REPEAT) {
                            const int32_t count = tokens[child].flags >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT;
                            if (count < 2)
                                return TIMELINE_INVALID;
                            cursor->copies = count - 1;
                            cursor->repeated_duration = duration;
                            cursor->repeated_time = 0;
                        }
                        *output = (mpd_dash_timeline_run){.duration = duration};
                        return 1;
                    }
                }
            }

            mpd_dash_timeline_run row = {0, 0, 0};
            for (int32_t a = child + 1; a < next && tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
                if (names[a].namespace_id == 4)
                    return TIMELINE_FALLBACK; // Let the XML reader handle XLink on S.
                if (names[a].namespace_id != 0 || names[a].local_length != 1) {
                    if (names[a].namespace_id == 0 && dash_xml_name_is(xml, a, "pE", 2))
                        return TIMELINE_PATTERN;
                    continue;
                }
                if (names[a].local_offset < 0 || names[a].local_offset >= length)
                    return TIMELINE_INVALID;

                uint8_t name = text[names[a].local_offset];
                if (name != 't' && name != 'd' && name != 'r') {
                    if (name == 'p')
                        return TIMELINE_PATTERN;
                    continue;
                }

                int32_t offset = tokens[a].offset;
                int32_t value_length = tokens[a].length;
                if (offset < 0 || value_length < 0 || offset > length - value_length)
                    return TIMELINE_INVALID;

                int64_t value;
                if (!mpd_read_decimal_i64(text + offset, text + offset + value_length, false, &value))
                    return TIMELINE_FALLBACK;

                if (name == 't')
                    row.time = value;
                else if (name == 'd')
                    row.duration = value > 0 ? value : 0;
                else {
                    if (value > INT32_MAX)
                        return TIMELINE_FALLBACK; // Large repeats use the compatibility timing clamp.
                    row.count = value;
                }
            }

            if (extended && (tokens[child].flags & MPD_XML_DASH_TIMELINE_REPEAT)) {
                const int32_t count = tokens[child].flags >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT;
                if (count < 2 || row.time <= 0 || row.duration <= 0 || row.count != 0 ||
                    row.time + (_BitInt(128))count * row.duration > INT64_MAX)
                    return TIMELINE_INVALID;
                cursor->copies = count - 1;
                cursor->repeated_duration = row.duration;
                cursor->repeated_time = row.time + row.duration;
            }
            *output = row;
            return 1;
        }
        if (names[child].namespace_id == 1 && dash_xml_name_is(xml, child, "Pattern", 7))
            return TIMELINE_PATTERN;
    }
}

bool dash_read_projected_duration_cycle(dash_xml_view xml, int32_t timeline, dash_duration_cycle *result)
{
    const int32_t end = timeline_end(xml, timeline);
    if (end < 0)
        return false;
    dash_timeline_cursor cursor = {.token = timeline + 1};
    mpd_dash_timeline_run row;
    int32_t status = read_next_row(xml, &cursor, end, &row, false, NULL, true);
    if (status <= 0 || cursor.copies <= 0 || cursor.repeated_time >= 0)
        return false;

    const unsigned shift = (unsigned)-cursor.repeated_time;
    const unsigned period = shift / dash_cycle_digit_bits + 1;
    const unsigned bits = shift + dash_cycle_digit_bits;
    const uint64_t mask = (UINT64_C(1) << bits) - 1;
    const uint64_t digit = (UINT64_C(1) << dash_cycle_digit_bits) - 1;
    const uint64_t durations = (((uint64_t)cursor.repeated_duration << dash_cycle_digit_bits) |
        (uint64_t)row.duration) & mask;
    uint64_t phase = durations;
    int32_t count = 0;
    do {
        int32_t rows = 1;
        if (row.time != 0 || row.count != 0 || (uint64_t)row.duration != (phase & digit))
            return false;
        if (cursor.copies > 0) {
            // A marker supplies an integral number of cycles at this phase.
            if (cursor.repeated_time != -(int64_t)shift ||
                ((((uint64_t)cursor.repeated_duration << dash_cycle_digit_bits) |
                    (uint64_t)row.duration) & mask) != phase)
                return false;
            rows += cursor.copies;
            cursor.copies = 0;
        } else {
            phase = (phase >> dash_cycle_digit_bits) | ((phase & digit) << shift);
        }
        if (rows > INT32_MAX - count)
            return false;
        count += rows;
        status = read_next_row(xml, &cursor, end, &row, false, NULL, true);
    } while (status > 0);
    if (status != 0)
        return false;
    *result = (dash_duration_cycle){durations, (int32_t)period, count};
    return true;
}

typedef struct {
    int32_t first, end, groups;
    uint64_t count;
    int64_t uniform_duration;
    _BitInt(128) duration;
} dash_duration_pattern;

typedef struct {
    mpd_dash_timeline_run row;
    dash_duration_pattern pattern;
    uint64_t phase;
} dash_pattern_declaration;

static int32_t pattern_attribute(dash_xml_view xml, int32_t element, const char *name, int32_t length)
{
    for (int32_t i = element + 1; i < xml.token_count && xml.tokens[i].kind == MPD_XML_ATTRIBUTE; ++i) {
        if (xml.names[i].namespace_id == 0 && dash_xml_name_is(xml, i, name, length))
            return i;
    }
    return 0;
}

static bool pattern_integer(dash_xml_view xml, int32_t attribute, uint64_t maximum, uint64_t *value)
{
    const mpd_xml_token *token = xml.tokens + attribute;
    if (token->offset < 0 || token->length <= 0 || token->offset > xml.text_length - token->length)
        return false;
    const uint8_t *start = xml.text + token->offset;
    const uint8_t *end = start + token->length;
    const uint8_t *cursor = dash_timeline_space(start, end);
    if (cursor != end && *cursor == '+')
        ++cursor;
    if (mpd_read_decimal_prefix(&cursor, end, maximum, value) && dash_timeline_space(cursor, end) == end)
        return true;

    uint8_t decoded[32];
    int32_t length = mpd_decode_dash_xml_value_utf8(start, token->length, decoded, sizeof decoded, 1);
    if (length <= 0 || length > (int32_t)sizeof decoded)
        return false;
    end = decoded + length;
    cursor = dash_timeline_space(decoded, end);
    if (cursor != end && *cursor == '+')
        ++cursor;
    return mpd_read_decimal_prefix(&cursor, end, maximum, value) && dash_timeline_space(cursor, end) == end;
}

static bool pattern_value(dash_xml_view xml, int32_t element, const char *name, int32_t length,
    uint64_t maximum, uint64_t *value)
{
    int32_t attribute = pattern_attribute(xml, element, name, length);
    return !attribute || pattern_integer(xml, attribute, maximum, value);
}

static int32_t next_pattern_run(dash_xml_view xml, int32_t token, int32_t end)
{
    while (token < end) {
        if (xml.tokens[token].kind == MPD_XML_OPEN && xml.names[token].namespace_id == 1 &&
            dash_xml_name_is(xml, token, "P", 1))
            return token;
        token = dash_xml_next_child(xml.tokens, xml.names, token, end);
        if (token < 0)
            return TIMELINE_INVALID;
    }
    return end;
}

static int32_t duration_pattern_row(dash_xml_view xml, int32_t element, mpd_dash_timeline_run *row)
{
    uint64_t duration = 0, repeat = 0, sequence = 1;
    if (!pattern_value(xml, element, "k", 1, UINT32_MAX, &sequence) || sequence != 1 ||
        pattern_attribute(xml, element, "ssp", 3))
        return MPD_DASH_UNSUPPORTED_DECLARATION;
    if (!pattern_value(xml, element, "d", 1, INT64_MAX, &duration) || !duration ||
        !pattern_value(xml, element, "r", 1, UINT32_MAX, &repeat))
        return TIMELINE_INVALID;
    *row = (mpd_dash_timeline_run){.duration = (int64_t)duration, .count = (int64_t)repeat + 1};
    return 0;
}

// Every P has already been validated by find_duration_pattern on the immutable XML view.
static mpd_dash_timeline_run validated_pattern_row(dash_xml_view xml, int32_t element)
{
    uint64_t duration = 0, repeat = 0;
    pattern_value(xml, element, "d", 1, INT64_MAX, &duration);
    pattern_value(xml, element, "r", 1, UINT32_MAX, &repeat);
    return (mpd_dash_timeline_run){.duration = (int64_t)duration, .count = (int64_t)repeat + 1};
}

static int32_t find_duration_pattern(dash_xml_view xml, int32_t begin, int32_t end, uint64_t id,
    dash_duration_pattern *output)
{
    int32_t match = -1;
    for (int32_t token = begin; token < end;) {
        if (dash_xml_element_kind(xml, token) == MPD_DASH_TIMELINEENTRY)
            break;
        if (xml.tokens[token].kind == MPD_XML_OPEN && xml.names[token].namespace_id == 1 &&
            dash_xml_name_is(xml, token, "Pattern", 7)) {
            uint64_t value;
            int32_t attribute = pattern_attribute(xml, token, "id", 2);
            if (!attribute || !pattern_integer(xml, attribute, UINT64_MAX, &value))
                return TIMELINE_INVALID;
            if (value == id) {
                if (match >= 0)
                    return TIMELINE_INVALID;
                match = token;
            }
        }
        token = dash_xml_next_child(xml.tokens, xml.names, token, end);
        if (token < 0)
            return TIMELINE_INVALID;
    }
    if (match < 0)
        return TIMELINE_INVALID;

    dash_duration_pattern pattern = {.end = dash_xml_content_end(xml.tokens, xml.names, xml.token_count, match)};
    if (pattern.end < 0 || pattern.end > end)
        return TIMELINE_INVALID;
    pattern.first = next_pattern_run(xml, match + 1, pattern.end);
    if (pattern.first < 0 || pattern.first == pattern.end)
        return TIMELINE_INVALID;
    int32_t token = pattern.first;
    while (token < pattern.end) {
        mpd_dash_timeline_run row;
        const int32_t status = duration_pattern_row(xml, token, &row);
        if (status < 0)
            return status;
        if (pattern.groups == 0)
            pattern.uniform_duration = row.duration;
        else if (pattern.uniform_duration != row.duration)
            pattern.uniform_duration = 0;
        ++pattern.groups;
        pattern.count += (uint64_t)row.count;
        pattern.duration += (_BitInt(128))row.count * row.duration;
        token = dash_xml_next_child(xml.tokens, xml.names, token, pattern.end);
        if (token < 0)
            return TIMELINE_INVALID;
        token = next_pattern_run(xml, token, pattern.end);
        if (token < 0)
            return token;
    }
    *output = pattern;
    return 0;
}

static int32_t next_pattern_declaration(dash_xml_view xml, int32_t begin, int32_t end,
    dash_timeline_cursor *cursor, dash_pattern_declaration *declaration)
{
    *declaration = (dash_pattern_declaration){0};
    if (cursor->copies > 0 || cursor->row != cursor->end)
        return read_next_row(xml, cursor, end, &declaration->row, false, NULL, true);

    while (cursor->token < end) {
        int32_t token = cursor->token;
        if (dash_xml_element_kind(xml, token) == MPD_DASH_TIMELINEENTRY) {
            int32_t attribute = pattern_attribute(xml, token, "p", 1);
            if (!attribute) {
                if (pattern_attribute(xml, token, "pE", 2))
                    return TIMELINE_INVALID;
                return read_next_row(xml, cursor, end, &declaration->row, false, NULL, true);
            }
            int32_t next = dash_xml_next_child(xml.tokens, xml.names, token, end);
            if (next < 0)
                return TIMELINE_INVALID;
            cursor->token = next;
            uint64_t id, time = 0, repeat = 0, phase = 0, sequence = 1;
            if (!pattern_integer(xml, attribute, UINT32_MAX, &id) ||
                !pattern_value(xml, token, "t", 1, INT64_MAX, &time) ||
                !pattern_value(xml, token, "pE", 2, UINT32_MAX, &phase))
                return TIMELINE_INVALID;
            if (!pattern_value(xml, token, "r", 1, INT32_MAX, &repeat) ||
                !pattern_value(xml, token, "k", 1, UINT32_MAX, &sequence) || sequence != 1 ||
                pattern_attribute(xml, token, "d", 1) || pattern_attribute(xml, token, "ssp", 3))
                return MPD_DASH_UNSUPPORTED_DECLARATION;
            for (int32_t a = token + 1; a < next && xml.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
                if (xml.names[a].namespace_id == 4)
                    return MPD_DASH_UNSUPPORTED_DECLARATION;
            }
            int32_t status = find_duration_pattern(xml, begin, token, id, &declaration->pattern);
            if (status < 0)
                return status;
            declaration->phase = phase % declaration->pattern.count;
            declaration->row = (mpd_dash_timeline_run){.time = (int64_t)time, .count = (int64_t)repeat};
            return 1;
        }
        cursor->token = dash_xml_next_child(xml.tokens, xml.names, token, end);
        if (cursor->token < 0)
            return TIMELINE_INVALID;
    }
    return 0;
}

typedef struct {
    int32_t token;
    int64_t count, duration;
    uint64_t group;
    _BitInt(128) offset;
} dash_pattern_position;

// Each P is a run. Whole cycles are skipped without expanding any of their rows.
static dash_pattern_position locate_pattern_position(dash_xml_view xml, const dash_duration_pattern *pattern,
    uint64_t position)
{
    const uint64_t cycles = position / pattern->count;
    position %= pattern->count;
    dash_pattern_position location = {.token = pattern->first, .group = cycles * (uint64_t)pattern->groups,
        .offset = cycles * pattern->duration};
    for (;;) {
        const mpd_dash_timeline_run row = validated_pattern_row(xml, location.token);
        if (position < (uint64_t)row.count) {
            location.count = row.count - (int64_t)position;
            location.duration = row.duration;
            location.offset += (_BitInt(128))position * row.duration;
            return location;
        }
        position -= (uint64_t)row.count;
        location.offset += (_BitInt(128))row.count * row.duration;
        ++location.group;
        location.token = next_pattern_run(xml, xml.names[location.token].after_token, pattern->end);
    }
}

static void advance_pattern_position(dash_xml_view xml, const dash_duration_pattern *pattern,
    dash_pattern_position *location)
{
    location->offset += (_BitInt(128))location->count * location->duration;
    location->token = next_pattern_run(xml, xml.names[location->token].after_token, pattern->end);
    if (location->token == pattern->end)
        location->token = pattern->first;
    const mpd_dash_timeline_run row = validated_pattern_row(xml, location->token);
    location->count = row.count;
    location->duration = row.duration;
}

static int32_t read_pattern_rows(dash_xml_view xml, int32_t begin, int32_t end, mpd_dash_timeline_run *output,
    int32_t capacity, int32_t *required)
{
    dash_timeline_cursor cursor = {.token = begin};
    int32_t count = 0, status;
    _BitInt(128) next_time = 0;
    bool known_time = true;
    dash_pattern_declaration declaration;
    while ((status = next_pattern_declaration(xml, begin, end, &cursor, &declaration)) > 0) {
        if (declaration.row.time > 0) {
            next_time = declaration.row.time;
            known_time = true;
        }
        const dash_duration_pattern *pattern = &declaration.pattern;
        if (pattern->count == 0) {
            if (count == INT32_MAX)
                return MPD_DASH_ITEM_LIMIT;
            if (count < capacity)
                output[count] = declaration.row;
            ++count;
            if (declaration.row.count < 0) {
                known_time = false;
            } else if (known_time) {
                next_time = (int64_t)((uint64_t)next_time + ((uint64_t)declaration.row.count + 1) *
                    (uint64_t)declaration.row.duration);
            }
            continue;
        }
        int64_t remaining = declaration.row.count + 1;
        dash_pattern_position start = locate_pattern_position(xml, pattern, declaration.phase);
        const dash_pattern_position last = locate_pattern_position(xml, pattern, declaration.phase + remaining - 1);
        const _BitInt(128) last_start = last.offset - start.offset;
        const uint64_t groups = pattern->uniform_duration ? 1 : last.group - start.group + 1;
        if (groups > (uint64_t)(INT32_MAX - count) ||
            last_start + (known_time ? next_time : declaration.row.time) > INT64_MAX ||
            (known_time && next_time < 0))
            return MPD_DASH_ITEM_LIMIT;
        if (known_time)
            next_time += last_start + last.duration;
        if (pattern->uniform_duration)
            start.count = remaining;
        for (int32_t i = count; remaining > 0 && i < capacity; ++i) {
            const int64_t take = start.count < remaining ? start.count : remaining;
            output[i] = (mpd_dash_timeline_run){i == count ? declaration.row.time : 0, start.duration, take - 1};
            remaining -= take;
            if (remaining > 0)
                advance_pattern_position(xml, pattern, &start);
        }
        count += (int32_t)groups;
    }
    if (status < 0)
        return status;
    *required = count;
    return count <= capacity ? count : TIMELINE_CAPACITY;
}

int32_t mpd_dash_read_timeline_rows_utf8(const uint8_t *text, int32_t length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t timeline,
    mpd_dash_timeline_run *output, int32_t capacity, int32_t *required)
{
    if (capacity < 0 || (capacity != 0 && !output) || !required)
        return TIMELINE_INVALID;
    const dash_xml_view xml = {text, tokens, names, length, token_count};
    int32_t end = timeline_end(xml, timeline);
    if (end < 0)
        return end;

    int32_t count = 0, status;
    dash_timeline_cursor cursor = {.token = timeline + 1};
    mpd_dash_timeline_run row;
    while ((status = read_next_row(xml, &cursor, end, &row, false, NULL, true)) > 0) {
        if (count < capacity)
            output[count] = row;
        ++count;
    }
    if (status == TIMELINE_PATTERN)
        return read_pattern_rows(xml, timeline + 1, end, output, capacity, required);
    if (status < 0)
        return status;
    *required = count;
    return count <= capacity ? count : TIMELINE_CAPACITY;
}

typedef struct {
    int64_t time;
    bool valid;
} timeline_time;

static inline mpd_dash_timeline_run plan_row(mpd_dash_timeline_run run, int64_t following_time,
    int64_t period_last_start, int32_t remaining, timeline_time *next)
{
    int64_t time = run.time;
    if (time <= 0) {
        if (!next->valid)
            return (mpd_dash_timeline_run){0};
        time = next->time;
    }

    uint64_t duration = run.duration > 0 ? (uint64_t)run.duration : 0;
    uint64_t repeats = (uint64_t)run.count;
    if (run.count < 0) {
        repeats = 0;
        if (duration != 0) {
            int64_t bound = following_time > 0 ? following_time - 1 : period_last_start;
            if (bound > time) {
                repeats = ((uint64_t)bound - (uint64_t)time) / duration;
                if (repeats > INT32_MAX)
                    repeats = INT32_MAX;
            }
        }
    }

    // Int64.MaxValue repeats retain the original signed count wrap.
    uint64_t count = repeats + 1;
    int32_t emitted = 0;
    if (count <= INT64_MAX)
        emitted = count < (uint64_t)remaining ? (int32_t)count : remaining;
    if (emitted < remaining) {
        if (run.count >= 0) {
            next->time = (int64_t)((uint64_t)time + count * duration);
            next->valid = true;
        } else {
            _BitInt(128) end = (_BitInt(128))time + (_BitInt(128))count * duration;
            next->time = (int64_t)(uint64_t)end;
            next->valid = end >= INT64_MIN && end <= INT64_MAX;
        }
    }
    return (mpd_dash_timeline_run){time, (int64_t)duration, emitted};
}

static inline int32_t plan_timeline(const mpd_dash_timeline_run *source, int32_t run_count,
    int64_t period_last_start, int32_t budget, mpd_dash_timeline_run *plan, int32_t *dense_count)
{
    if (run_count <= 0 || budget <= 0) {
        if (dense_count)
            *dense_count = 0;
        return 0;
    }

    int32_t remaining = budget, written = 0;
    timeline_time next = {.valid = true};

    for (int32_t i = 0; i < run_count; ++i) {
        // Dense writes stop at or before i, so the lookahead remains raw.
        const mpd_dash_timeline_run run = source[i];
        int64_t following_time = run.count < 0 && i + 1 < run_count ? source[i + 1].time : 0;
        const mpd_dash_timeline_run planned = plan_row(run, following_time, period_last_start, remaining, &next);
        if (planned.count > 0) {
            int32_t output = dense_count ? written++ : i;
            plan[output] = planned;
            remaining -= (int32_t)planned.count;
            if (remaining == 0)
                break;
        }
    }

    if (dense_count)
        *dense_count = written;
    return budget - remaining;
}

int32_t mpd_plan_dash_timeline(const mpd_dash_timeline_run *source, int32_t run_count,
    int64_t period_last_start, int32_t budget, mpd_dash_timeline_run *plan)
{
    return plan_timeline(source, run_count, period_last_start, budget, plan, NULL);
}

int32_t mpd_plan_dash_timeline_dense(const mpd_dash_timeline_run *source, int32_t *run_count,
    int64_t period_last_start, int32_t budget, mpd_dash_timeline_run *runs)
{
    return plan_timeline(source, *run_count, period_last_start, budget, runs, run_count);
}

typedef struct {
    mpd_dash_plan_segment *segments;
    int32_t count, written;
} ordered_timing_output;

typedef struct {
    dash_timing_run_visitor visitor;
    void *context;
    dash_source_timing_reader *source;
    int32_t status;
} timing_run_visit;

static inline void visit_timing_run(timing_run_visit *visit, const mpd_dash_timeline_run *run, int32_t position,
    int32_t leading)
{
    if (visit->status > 0)
        visit->status = visit->visitor(visit->context, run, position, leading);
}

static inline int32_t read_window_timing_row(dash_xml_view xml, dash_timeline_cursor *cursor, int32_t end,
    mpd_dash_timeline_run *row, bool certified_sparse, int32_t *skipped, bool extended, timing_run_visit *visit)
{
    dash_source_timing_reader *source = visit ? visit->source : NULL;
    if (!source)
        return read_next_row(xml, cursor, end, row, certified_sparse, skipped, extended);
    if (skipped) {
        *skipped += source->rows;
        source->rows = 0;
    }
    if (source->rows == 0)
        return 0;
    const int32_t status = dash_stream_timing_row(source, row);
    if (status <= 0)
        return status < 0 ? status : MPD_DASH_INVALID;
    --source->rows;
    return 1;
}

[[gnu::always_inline]] static inline void store_window_run(const dash_timeline_window *window,
    mpd_dash_timeline_run *runs, int32_t capacity, const mpd_dash_timeline_run *pending, ordered_timing_output *ordered)
{
    if (ordered) {
        if (ordered->written >= 0) {
            // Validate the full timeline before reporting a timing error from this run.
            const int32_t leading = window->run_count == 1 ? window->leading_skip : 0;
            ordered->written = dash_write_ordered_timing_run(ordered->segments, ordered->count,
                ordered->written, *pending, leading);
        }
    } else if (window->run_count <= capacity) {
        runs[window->run_count - 1] = *pending;
    }
}

[[gnu::always_inline]] static inline void retain_window_run(dash_timeline_window *window, mpd_dash_timeline_run *runs, int32_t capacity,
    mpd_dash_timeline_run *pending, mpd_dash_timeline_run planned, int32_t skip, ordered_timing_output *ordered)
{
    if (window->run_count == 0) {
        window->leading_skip = skip;
    } else {
        const _BitInt(128) step = pending->duration;
        if (step == planned.duration && pending->time + pending->count * step == planned.time &&
            (planned.count == 1 || planned.time + (planned.count - 1) * step <= INT64_MAX)) {
            // A representable endpoint keeps later overflow from surfacing
            // ahead of URL writes for earlier declarations.
            pending->count += planned.count;
            return;
        }
        store_window_run(window, runs, capacity, pending, ordered);
    }
    *pending = planned;
    ++window->run_count;
}

static int32_t pattern_end_lower_bound(dash_xml_view xml, const dash_pattern_declaration *declaration,
    _BitInt(128) origin, int32_t count, _BitInt(128) bound)
{
    int32_t first = 0, last = count;
    while (first < last) {
        const int32_t middle = first + (last - first) / 2;
        const dash_pattern_position end = locate_pattern_position(xml, &declaration->pattern,
            declaration->phase + (uint64_t)middle + 1);
        if (origin + end.offset < bound)
            first = middle + 1;
        else
            last = middle;
    }
    return first;
}

[[gnu::always_inline]] static inline void retain_pattern_range(dash_xml_view xml, const dash_pattern_declaration *declaration,
    _BitInt(128) origin, int32_t first, int32_t last, dash_timeline_window *window,
    mpd_dash_timeline_run *runs, int32_t capacity, mpd_dash_timeline_run *pending, ordered_timing_output *ordered)
{
    const dash_duration_pattern *pattern = &declaration->pattern;
    dash_pattern_position position = locate_pattern_position(xml, pattern, declaration->phase + (uint64_t)first);
    int32_t remaining = last - first;
    if (pattern->uniform_duration)
        position.count = remaining;
    while (remaining > 0 && window->run_count <= capacity) {
        int32_t take = position.count < remaining ? (int32_t)position.count : remaining;
        retain_window_run(window, runs, capacity, pending,
            (mpd_dash_timeline_run){(int64_t)(origin + position.offset), position.duration, take}, 0, ordered);
        remaining -= take;
        if (remaining > 0)
            advance_pattern_position(xml, pattern, &position);
    }
}

[[gnu::always_inline]] static inline int32_t plan_pattern_window_impl(dash_xml_view xml, int32_t begin, int32_t end,
    int64_t period_last_start, int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs,
    int32_t capacity, dash_timeline_window *window, dash_live_filter *filter, int32_t live_status,
    mpd_dash_live_range *available, ordered_timing_output *ordered)
{
    dash_timeline_window result = {0};
    dash_timeline_cursor cursor = {.token = begin};
    mpd_dash_live_range live = {0};
    timeline_time next_time = {.valid = true};
    mpd_dash_timeline_run pending = {0};
    dash_pattern_declaration entry, following;
    int32_t remaining = budget;
    int32_t status = next_pattern_declaration(xml, begin, end, &cursor, &entry);
    while (status > 0) {
        status = next_pattern_declaration(xml, begin, end, &cursor, &following);
        if (status < 0)
            return status;
        ++result.declarations;
        if (remaining > 0 && result.declarations <= max_declarations) {
            const int32_t preceding = budget - remaining;
            if (entry.pattern.count == 0) {
                const mpd_dash_timeline_run row = plan_row(entry.row, following.row.time, period_last_start,
                    remaining, &next_time);
                remaining -= (int32_t)row.count;
                if (filter) {
                    if (live_status == DASH_LIVE_FILTER_ACTIVE && row.count > 0) {
                        mpd_dash_live_range hit;
                        const int32_t filtered = dash_filter_live_run(filter, row, &hit);
                        if (filtered < 0)
                            live_status = filtered;
                        else if (filtered > 0) {
                            if (live.first == 0)
                                live.first = hit.first;
                            live.last = hit.last;
                            const int64_t first = hit.first > skip ? hit.first : (int64_t)skip + 1;
                            if (first <= hit.last)
                                retain_window_run(&result, runs, capacity, &pending, row,
                                    (int32_t)(first - preceding - 1), ordered);
                        }
                    }
                } else if (row.count > skip) {
                    retain_window_run(&result, runs, capacity, &pending, row, skip, ordered);
                    skip = 0;
                } else {
                    skip -= (int32_t)row.count;
                }
            } else {
                const int64_t time = entry.row.time > 0 ? entry.row.time : next_time.time;
                if (time < 0 || (entry.row.time == 0 && !next_time.valid))
                    return MPD_DASH_ITEM_LIMIT;
                const int64_t declared = entry.row.count + 1;
                const int32_t take = declared < remaining ? (int32_t)declared : remaining;
                const dash_duration_pattern *pattern = &entry.pattern;
                const dash_pattern_position start = locate_pattern_position(xml, pattern, entry.phase);
                const _BitInt(128) origin = (_BitInt(128))time - start.offset;
                const dash_pattern_position final = locate_pattern_position(xml, pattern, entry.phase + (uint64_t)take - 1);
                const _BitInt(128) final_start = origin + final.offset;
                if (final_start > INT64_MAX)
                    return MPD_DASH_ITEM_LIMIT;
                const _BitInt(128) end_time = final_start + final.duration;
                next_time = (timeline_time){(int64_t)end_time, end_time <= INT64_MAX};
                remaining -= take;
                int32_t first = 0, last = 0;
                if (filter) {
                    if (live_status == DASH_LIVE_FILTER_ACTIVE) {
                        const _BitInt(128) first_end = (_BitInt(128))time + start.duration;
                        if (filter->preceding != 0 && first_end < filter->previous_end) {
                            live_status = MPD_DASH_INVALID;
                        } else {
                            if (end_time >= filter->earliest && (filter->unbounded || first_end <= filter->upper)) {
                                first = first_end >= filter->earliest ? 0
                                    : pattern_end_lower_bound(xml, &entry, origin, take, filter->earliest);
                                last = filter->unbounded || end_time <= filter->upper ? take
                                    : pattern_end_lower_bound(xml, &entry, origin, take, filter->upper + 1);
                                if (first < last) {
                                    if (live.first == 0)
                                        live.first = (int64_t)preceding + first + 1;
                                    live.last = (int64_t)preceding + last;
                                    if (skip > preceding + first)
                                        first = skip - preceding;
                                }
                            }
                            filter->preceding += take;
                            filter->previous_end = end_time;
                        }
                    }
                } else if (take > skip) {
                    first = skip;
                    last = take;
                    skip = 0;
                } else {
                    skip -= take;
                }
                if (first < last && result.run_count <= capacity)
                    retain_pattern_range(xml, &entry, origin, first, last, &result, runs, capacity, &pending, ordered);
            }
        }
        entry = following;
    }
    if (status < 0)
        return status;
    if (result.declarations > max_declarations)
        return MPD_DASH_ITEM_LIMIT;
    result.segments = budget - remaining;
    if (filter && result.segments > 0 && live_status < 0)
        return live_status;
    if (result.run_count > 0)
        store_window_run(&result, runs, capacity, &pending, ordered);
    if (available)
        *available = live;
    *window = result;
    return 0;
}

[[gnu::noinline]] static int32_t plan_pattern_window(dash_xml_view xml, int32_t begin, int32_t end,
    int64_t period_last_start, int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs,
    int32_t capacity, dash_timeline_window *window, dash_live_filter *filter, int32_t live_status,
    mpd_dash_live_range *available)
{
    return plan_pattern_window_impl(xml, begin, end, period_last_start, skip, budget, max_declarations,
        runs, capacity, window, filter, live_status, available, NULL);
}

[[gnu::noinline]] static int32_t plan_ordered_pattern_window(dash_xml_view xml, int32_t begin, int32_t end,
    int64_t period_last_start, int32_t skip, int32_t budget, int32_t max_declarations,
    dash_timeline_window *window, ordered_timing_output *ordered)
{
    // The ordinary scan may have reached a pattern after emitting earlier rows.
    ordered->written = 0;
    return plan_pattern_window_impl(xml, begin, end, period_last_start, skip, budget, max_declarations,
        NULL, ordered->count, window, NULL, 0, NULL, ordered);
}

[[gnu::always_inline]] static inline int32_t plan_pattern_window_for_output(dash_xml_view xml, int32_t begin,
    int32_t end, int64_t period_last_start, int32_t skip, int32_t budget, int32_t max_declarations,
    mpd_dash_timeline_run *runs, int32_t capacity, dash_timeline_window *window, dash_live_filter *filter,
    int32_t live_status, mpd_dash_live_range *available, ordered_timing_output *ordered, bool visiting)
{
    if (visiting)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    if (ordered)
        return plan_ordered_pattern_window(xml, begin, end, period_last_start, skip, budget, max_declarations,
            window, ordered);
    return plan_pattern_window(xml, begin, end, period_last_start, skip, budget, max_declarations,
        runs, capacity, window, filter, live_status, available);
}

static void save_timeline_checkpoint(dash_timeline_index *index, const dash_timeline_checkpoint *checkpoint)
{
    index->checkpoints[index->count++] = *checkpoint;
    if (index->count == dash_timeline_checkpoint_capacity) {
        // Keep evenly spaced checkpoints as the validated prefix grows.
        index->count /= 2;
        for (int32_t i = 0; i < index->count; ++i)
            index->checkpoints[i] = index->checkpoints[i * 2 + 1];
        index->stride *= 2;
    }
    index->next_checkpoint = (int64_t)checkpoint->declarations + index->stride;
}

static const dash_timeline_checkpoint *starting_checkpoint(const dash_timeline_index *index,
    const dash_live_filter *filter, int32_t skip, int32_t budget, int32_t declaration_limit)
{
    for (int32_t i = index->count; i > 0; --i) {
        const dash_timeline_checkpoint *checkpoint = index->checkpoints + i - 1;
        if (checkpoint->declarations < declaration_limit && checkpoint->preceding < budget &&
            (filter ? checkpoint->previous_end < filter->earliest : checkpoint->preceding <= skip))
            return checkpoint;
    }
    return NULL;
}

[[gnu::noinline]] static int32_t coalesce_repetitions(int32_t copies, int64_t duration,
    int32_t remaining, int32_t declarations, int32_t max_declarations, timeline_time next,
    const dash_timeline_index *index)
{
    if (remaining <= 1 || !next.valid || declarations >= max_declarations)
        return 0;
    int32_t take = copies + 1;
    if (take > remaining)
        take = remaining;
    if (take > max_declarations - declarations)
        take = max_declarations - declarations;
    if (index && index->next_checkpoint > declarations && take > index->next_checkpoint - declarations)
        take = (int32_t)(index->next_checkpoint - declarations);
    // Implicit time can wrap on the original scalar path.
    if (take <= 1 || (_BitInt(128))next.time + (_BitInt(128))take * duration > INT64_MAX)
        return 0;
    return take - 1;
}

[[gnu::always_inline]] static inline int32_t plan_xml_window(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs, int32_t capacity,
    dash_timeline_window *window, bool certified_sparse, dash_live_filter *filter, int32_t live_status,
    mpd_dash_live_range *available, dash_timeline_index *index, bool extended, ordered_timing_output *ordered,
    timing_run_visit *visit)
{
    int32_t end = timeline_end(xml, timeline);
    if (end < 0)
        return end;

    dash_timeline_window result = {0};
    mpd_dash_live_range live = {0};
    timeline_time next_time = {.valid = true};
    mpd_dash_timeline_run pending = {0};
    int32_t remaining = budget;
    dash_timeline_cursor cursor = {.token = timeline + 1};
    mpd_dash_timeline_run buffered_rows[2];
    mpd_dash_timeline_run *row = &buffered_rows[0], *following = &buffered_rows[1];
    const dash_timeline_checkpoint *checkpoint = NULL;
    if (index && filter && live_status != DASH_LIVE_FILTER_ACTIVE)
        index = NULL;
    if (index) {
        if (index->timeline != timeline || index->live != (filter != NULL) ||
            (!filter && index->bound != period_last_start)) {
            index->timeline = timeline;
            index->live = filter != NULL;
            index->validated = false;
            index->count = 0;
            index->stride = 128;
            index->next_checkpoint = index->stride;
            index->bound_dependent_at = INT32_MAX;
        } else if (index->bound != period_last_start) {
            const int32_t count = index->count;
            while (index->count > 0 &&
                index->checkpoints[index->count - 1].declarations > index->bound_dependent_at)
                --index->count;
            if (index->count == 0) {
                index->stride = 128;
                index->next_checkpoint = index->stride;
            } else if (index->count != count) {
                index->next_checkpoint = (int64_t)index->checkpoints[index->count - 1].declarations + index->stride;
            }
        }
        index->bound = period_last_start;
        checkpoint = starting_checkpoint(index, filter, skip, budget, max_declarations);
    }

    int32_t status = 1;
    if (checkpoint) {
        cursor = checkpoint->cursor;
        *row = checkpoint->row;
        next_time = (timeline_time){checkpoint->next_time, checkpoint->next_valid};
        result.declarations = checkpoint->declarations;
        remaining -= checkpoint->preceding;
        if (filter) {
            // Every previous end is below the current availability window.
            filter->previous_end = checkpoint->previous_end;
            filter->preceding = checkpoint->preceding;
        } else {
            skip -= checkpoint->preceding;
        }
    } else {
        status = read_window_timing_row(xml, &cursor, end, row, certified_sparse, NULL, extended, visit);
    }
    while (status > 0) {
        if (index && result.declarations == index->next_checkpoint && remaining > 0 &&
            result.declarations < max_declarations && (!filter || live_status == DASH_LIVE_FILTER_ACTIVE)) {
            const dash_timeline_checkpoint point = {
                .cursor = cursor, .row = *row, .previous_end = filter ? filter->previous_end : 0,
                .next_time = next_time.time, .next_valid = next_time.valid, .declarations = result.declarations,
                .preceding = budget - remaining
            };
            save_timeline_checkpoint(index, &point);
        }
        if (extended && cursor.copies > 0 && remaining > 1 && cursor.repeated_time >= 0) {
            const bool explicit_time = cursor.repeated_time > 0;
            const timeline_time start = explicit_time ? (timeline_time){row->time, true} : next_time;
            const int32_t extra = coalesce_repetitions(cursor.copies, row->duration, remaining,
                result.declarations, max_declarations, start, index);
            if (extra > 0) {
                row->count = extra;
                cursor.copies -= extra;
                if (explicit_time)
                    cursor.repeated_time += (int64_t)extra * row->duration;
                result.declarations += extra;
            }
        }
        status = read_window_timing_row(xml, &cursor, end, following, certified_sparse, NULL, extended, visit);
        if (status < 0)
            return status == TIMELINE_PATTERN
                ? plan_pattern_window_for_output(xml, timeline + 1, end, period_last_start, skip, budget,
                    max_declarations, runs, capacity, window, filter, live_status, available, ordered, visit != NULL)
                : status;
        ++result.declarations;
        if (remaining > 0 && result.declarations <= max_declarations) {
            const int64_t following_time = status > 0 ? following->time : 0;
            if (filter && index && row->count < 0 && row->duration > 0 && following_time <= 0 &&
                result.declarations - 1 < index->bound_dependent_at)
                index->bound_dependent_at = result.declarations - 1;
            const mpd_dash_timeline_run planned = plan_row(*row, following_time, period_last_start,
                remaining, &next_time);
            int32_t preceding = budget - remaining;
            remaining -= (int32_t)planned.count;
            if (filter) {
                if (live_status == DASH_LIVE_FILTER_ACTIVE && planned.count > 0) {
                    mpd_dash_live_range hit;
                    int32_t filtered = dash_filter_live_run(filter, planned, &hit);
                    if (filtered < 0)
                        live_status = filtered;
                    else if (filtered > 0) {
                        if (live.first == 0)
                            live.first = hit.first;
                        live.last = hit.last;
                        int64_t first = hit.first > skip ? hit.first : (int64_t)skip + 1;
                        if (first <= hit.last) {
                            const int32_t leading = (int32_t)(first - preceding - 1);
                            if (visit) {
                                mpd_dash_timeline_run selected = planned;
                                selected.count = hit.last - preceding;
                                visit_timing_run(visit, &selected, (int32_t)first, leading);
                            } else {
                                retain_window_run(&result, runs, capacity, &pending, planned, leading, ordered);
                            }
                        }
                    }
                }
            } else if (planned.count > skip) {
                if (visit) {
                    visit_timing_run(visit, &planned, preceding + skip + 1, skip);
                } else {
                    retain_window_run(&result, runs, capacity, &pending, planned, skip, ordered);
                }
                skip = 0;
            } else {
                skip -= (int32_t)planned.count;
            }
        }
        mpd_dash_timeline_run *consumed = row;
        row = following;
        following = consumed;
        if (index && index->validated && (remaining == 0 || result.declarations >= max_declarations)) {
            result.declarations = index->validated_declarations;
            break;
        }
        if (certified_sparse && status > 0 && (remaining == 0 || result.declarations >= max_declarations)) {
            // Count the lookahead row, then bypass spans already validated by
            // the sparse lexer. Ordinary rows can still report late errors.
            do {
                ++result.declarations;
                status = read_window_timing_row(xml, &cursor, end, row, true, &result.declarations, extended, visit);
            } while (status > 0);
        }
    }
    if (status < 0)
        return status == TIMELINE_PATTERN
            ? plan_pattern_window_for_output(xml, timeline + 1, end, period_last_start, skip, budget,
                max_declarations, runs, capacity, window, filter, live_status, available, ordered, visit != NULL)
            : status;
    // Validate the unselected tail before reporting declaration or live errors.
    if (result.declarations > max_declarations)
        return MPD_DASH_ITEM_LIMIT;

    result.segments = budget - remaining;
    if (filter && result.segments > 0 && live_status < 0)
        return live_status;
    if (result.run_count > 0)
        store_window_run(&result, runs, capacity, &pending, ordered);
    if (index) {
        index->validated = true;
        index->validated_declarations = result.declarations;
    }
    if (available)
        *available = live;
    *window = result;
    return 0;
}

int32_t mpd_plan_dash_timeline_window(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs, int32_t capacity,
    dash_timeline_window *window, bool certified_sparse, dash_timeline_index *index, bool projected)
{
    // Buffered sparse runs use the spelling of their enclosing Timeline.
    // Only the file projector can emit folded rows.
    if (certified_sparse && !projected && xml.tokens && timeline >= 0 && timeline < xml.token_count &&
        xml.tokens[timeline].name_length == (int32_t)(sizeof "SegmentTimeline" - 1)) {
        return plan_xml_window(xml, timeline, period_last_start, skip, budget, max_declarations, runs, capacity,
            window, true, NULL, 0, NULL, index, false, NULL, NULL);
    }
    return plan_xml_window(xml, timeline, period_last_start, skip, budget, max_declarations, runs, capacity,
        window, certified_sparse, NULL, 0, NULL, index, true, NULL, NULL);
}

int32_t dash_visit_timeline_runs(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, dash_timeline_window *selection,
    bool certified_sparse, bool projected, const mpd_dash_live_metadata *metadata,
    const mpd_dash_live_timing *timing, mpd_dash_live_range *available,
    dash_source_timing_reader *source, dash_timing_run_visitor visitor, void *context)
{
    timing_run_visit visit = {.visitor = visitor, .context = context, .source = source, .status = 1};
    const bool extended = metadata || !certified_sparse || projected || !xml.tokens || timeline < 0 ||
        timeline >= xml.token_count || xml.tokens[timeline].name_length != (int32_t)(sizeof "SegmentTimeline" - 1);
    dash_live_filter filter;
    const int32_t live_status = metadata ? dash_prepare_live_filter(metadata, timing, &filter) : 0;
    const int32_t status = plan_xml_window(xml, timeline, period_last_start, skip, budget, max_declarations,
        NULL, 0, selection, certified_sparse || source, metadata ? &filter : NULL, live_status, available,
        NULL, extended, NULL, &visit);
    return status < 0 ? status : visit.status < 0 ? visit.status : 0;
}

int32_t mpd_plan_dash_live_timeline_window(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs, int32_t capacity,
    const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing, bool certified_sparse,
    dash_timeline_window *window,
    mpd_dash_live_range *available, dash_timeline_index *index)
{
    dash_live_filter filter;
    int32_t status = dash_prepare_live_filter(metadata, timing, &filter);
    return plan_xml_window(xml, timeline, period_last_start, skip, budget, max_declarations, runs, capacity,
        window, certified_sparse, &filter, status, available, index, true, NULL, NULL);
}

int32_t dash_write_ordered_list_timeline(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t count, int32_t max_declarations, mpd_dash_plan_segment *segments,
    bool certified_sparse, bool projected)
{
    dash_timeline_window window;
    ordered_timing_output ordered = {.segments = segments, .count = count};
    const bool extended = !certified_sparse || projected || !xml.tokens || timeline < 0 ||
        timeline >= xml.token_count || xml.tokens[timeline].name_length != (int32_t)(sizeof "SegmentTimeline" - 1);
    const int32_t budget = skip + count;
    const int32_t status = plan_xml_window(xml, timeline, period_last_start, skip, budget, max_declarations,
        NULL, count, &window, certified_sparse, NULL, 0, NULL, NULL, extended, &ordered, NULL);
    if (status < 0)
        return status;
    if (window.segments != budget)
        return MPD_DASH_INVALID;
    if (ordered.written < 0)
        return ordered.written;
    return ordered.written == count ? 0 : MPD_DASH_INVALID;
}

static inline int32_t fill_timeline(const mpd_dash_timeline_run *plan, int32_t run_count,
    int64_t *times, int64_t *durations, int32_t capacity, int write_durations)
{
    if (capacity < 0)
        return -2;

    int32_t written = 0;
    for (int32_t i = 0; i < run_count; ++i) {
        const mpd_dash_timeline_run *run = &plan[i];
        if ((uint64_t)run->count > (uint64_t)(capacity - written))
            return -2;

        uint64_t time = (uint64_t)run->time;
        uint64_t duration = (uint64_t)run->duration;
        int32_t end = written + (int32_t)run->count;
        for (; written < end; ++written) {
            times[written] = (int64_t)time;
            if (write_durations)
                durations[written] = run->duration;
            time += duration;
        }
    }

    return written;
}

int32_t mpd_fill_dash_timeline(const mpd_dash_timeline_run *plan, int32_t run_count,
    int64_t *times, int64_t *durations, int32_t capacity)
{
    if (durations)
        return fill_timeline(plan, run_count, times, durations, capacity, 1);
    return fill_timeline(plan, run_count, times, NULL, capacity, 0);
}

int64_t mpd_count_dash_duration_segments(int64_t period_ticks, int64_t timescale, int64_t duration)
{
    if (period_ticks <= 0 || timescale <= 0 || duration <= 0)
        return 0;

    unsigned _BitInt(128) period = (unsigned _BitInt(128))(uint64_t)period_ticks * (uint64_t)timescale;
    unsigned _BitInt(128) segment = (unsigned _BitInt(128))(uint64_t)duration * UINT64_C(10000000);
    if (period <= segment)
        return 1;

    // Consumers cap one-shot windows at Int32.MaxValue and must still detect
    // that a prepared representation requires more references than that.
    if (period > segment * INT32_MAX)
        return (int64_t)INT32_MAX + 1;
    if (period <= UINT64_MAX)
        return (int64_t)(((uint64_t)period - 1) / (uint64_t)segment) + 1;

    // The usual case uses a 64-bit divide. This exact fallback avoids a
    // compiler-specific 128-bit division runtime for extreme timescales.
    int32_t lo = 2;
    int32_t hi = INT32_MAX;
    while (lo < hi) {
        int32_t mid = lo + (hi - lo) / 2;
        if (period <= segment * (uint32_t)mid)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}
