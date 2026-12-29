#include "mpd_hls.h"
#include "../mpd-url-internal.h"

enum {
    VARIABLE_BYTE_LIMIT = -3
};

static_assert(sizeof(variable_token) == 12 && offsetof(variable_token, start) == 4, "HLS variable token ABI");
enum {
    QUERY_MISSING = -4,
    QUERY_NO_VALUE = -5,
    QUERY_EMPTY = -6,
    QUERY_INVALID_PERCENT = -7,
    QUERY_INVALID_UTF8 = -8
};

static_assert(sizeof(variable_edit_utf8) == 24 && offsetof(variable_edit_utf8, start) == 8 &&
               offsetof(variable_edit_utf8, value_length) == 16, "HLS variable edit ABI");

static bool exact(const uint8_t *start, size_t length, const char *literal, size_t literal_length)
{
    return length == literal_length && mpd_match_ascii_prefix(start, length, literal, literal_length, false);
}

static bool has_attribute_list(const uint8_t *start, size_t length)
{
#define TAG(tag) { tag, sizeof(tag) - 1 }
    static const struct {
        const char *prefix;
        size_t length;
    } tags[] = {
        TAG("#EXT-X-KEY"), TAG("#EXT-X-MAP"), TAG("#EXT-X-DATERANGE"), TAG("#EXT-X-MEDIA"),
        TAG("#EXT-X-STREAM-INF"), TAG("#EXT-X-I-FRAME-STREAM-INF"), TAG("#EXT-X-SESSION-DATA"),
        TAG("#EXT-X-SESSION-KEY"), TAG("#EXT-X-START"), TAG("#EXT-X-SERVER-CONTROL"),
        TAG("#EXT-X-PART-INF"), TAG("#EXT-X-PART"), TAG("#EXT-X-PRELOAD-HINT"), TAG("#EXT-X-SKIP"),
        TAG("#EXT-X-RENDITION-REPORT"), TAG("#EXT-X-CONTENT-STEERING"), TAG("#EXT-X-IMAGE-STREAM-INF"),
        TAG("#EXT-X-TILES")
    };
#undef TAG
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i) {
        if (exact(start, length, tags[i].prefix, tags[i].length))
            return true;
    }
    return false;
}

static bool is_hex_key(const uint8_t *start, const uint8_t *end)
{
    size_t length = (size_t)(end - start);
    return exact(start, length, "IV", 2) || exact(start, length, "KEYID", 5) ||
           exact(start, length, "SCTE35-CMD", 10) || exact(start, length, "SCTE35-OUT", 10) ||
           exact(start, length, "SCTE35-IN", 9);
}

int32_t mpd_hls_visit_variable_line_utf8(const uint8_t *source, mpd_hls_line slice,
    int32_t first_reference, mpd_hls_variable_token_sink sink, void *state)
{
    const uint8_t *line = source + slice.start;
    const uint8_t *end = line + slice.length;
    const uint8_t *trimmed = line;
    const uint8_t *trimmed_end = end;
    mpd_profile_work("variable.input", slice.length);
    mpd_trim_utf8(&trimmed, &trimmed_end);
    size_t trimmed_length = (size_t)(trimmed_end - trimmed);
    if (trimmed_length == 0) {
        mpd_profile_work("variable.empty", 0);
        return 0;
    }

    if (mpd_match_ascii_prefix(trimmed, trimmed_length, "#EXT-X-DEFINE", 13, false)) {
        if (trimmed_length == 13) {
            mpd_profile_work("variable.incomplete", trimmed_length);
            return sink(state, (variable_token){VARIABLE_INVALID_DECLARATION, 0, 0});
        }
        if (trimmed[13] == ':') {
            mpd_profile_work("variable.definition", trimmed_length);
            return sink(state, (variable_token){VARIABLE_DEFINITION, (int32_t)(trimmed + 14 - source),
                (int32_t)(trimmed_length - 14)});
        }
    }

    bool attribute_list = *trimmed == '#';
    const uint8_t *scanned = line;
    if (attribute_list) {
        const uint8_t *colon = mpd_find_either_byte(trimmed, trimmed_end, ':', ':');
        mpd_profile_work(colon == trimmed_end ? "variable.bare" : "variable.colon",
            colon - trimmed + (colon != trimmed_end));
        if (colon == trimmed_end || !has_attribute_list(trimmed, (size_t)(colon - trimmed))) {
            mpd_profile_work("variable.ignored", trimmed_length);
            return 0;
        }
        scanned = colon + 1;
    }
    mpd_profile_work(attribute_list ? "variable.attributes" : "variable.uri", trimmed_length);

    const uint8_t *attribute_start = scanned;
    const uint8_t *equal = NULL;
    bool quoted = false;
    const uint8_t *cursor = scanned;
    if (first_reference > scanned - source) {
        cursor = source + first_reference;
        mpd_profile_work("variable.hint", cursor - scanned);
    }
    while (end - cursor >= 2) {
        const uint8_t *token = mpd_find_either_byte(cursor, end - 1, '{', '{');
        mpd_profile_work(token == end - 1 ? "variable.absent" : "variable.brace", token - cursor + (token != end - 1));
        if (token == end - 1)
            break;
        if (token[1] != '$') {
            mpd_profile_work("variable.literal", 0);
            cursor = token + 1;
            continue;
        }

        cursor = token + 2;
        if (attribute_list) {
            mpd_profile_work("variable.context", token - scanned);
            for (; scanned < token; ++scanned) {
                if (*scanned == '"')
                    quoted = !quoted;
                else if (!quoted && *scanned == ',') {
                    attribute_start = scanned + 1;
                    equal = NULL;
                } else if (!quoted && *scanned == '=')
                    equal = scanned;
            }

            if (equal == NULL || !(quoted ||
                (end - equal >= 3 && equal[1] == '0' && (equal[2] | 0x20) == 'x') ||
                is_hex_key(attribute_start, equal))) {
                mpd_profile_work("variable.excluded", 0);
                continue;
            }
        }

        const uint8_t *close = mpd_find_either_byte(cursor, end, '}', '}');
        if (close == end) {
            mpd_profile_work("variable.unterminated", end - cursor);
            return sink(state, (variable_token){VARIABLE_UNTERMINATED_REFERENCE, 0, 0});
        }

        mpd_profile_work("variable.reference", close + 1 - token);
        int32_t status = sink(state, (variable_token){VARIABLE_REFERENCE, (int32_t)(token - source),
            (int32_t)(close + 1 - token)});
        if (status != 0) {
            mpd_profile_work("variable.stopped", 0);
            return status;
        }
        cursor = close + 1;
    }
    return 0;
}

typedef struct {
    variable_token *tokens;
    int32_t capacity;
    int32_t count;
} variable_token_writer;

static int32_t write_variable_token(void *state, variable_token token)
{
    variable_token_writer *writer = state;
    if (writer->count == writer->capacity)
        return MPD_HLS_CAPACITY;
    writer->tokens[writer->count++] = token;
    return token.kind == VARIABLE_INVALID_DECLARATION || token.kind == VARIABLE_UNTERMINATED_REFERENCE;
}

int32_t mpd_hls_plan_variable_tokens_utf8(const uint8_t *source, int32_t length,
                                     const mpd_hls_line *lines, int32_t line_count,
                                     variable_token *tokens, int32_t capacity)
{
    if (length < 0 || line_count < 0 || capacity < 0 || (length != 0 && source == NULL) ||
        (line_count != 0 && lines == NULL) || (capacity != 0 && tokens == NULL))
        return MPD_HLS_INVALID;
    variable_token_writer writer = {.tokens = tokens, .capacity = capacity};
    for (int32_t i = 0; i < line_count; ++i) {
        if (lines[i].start < 0 || lines[i].length <= 0 ||
            lines[i].start > length || lines[i].length > length - lines[i].start)
            return MPD_HLS_INVALID;
        int32_t status = mpd_hls_visit_variable_line_utf8(source, lines[i], -1, write_variable_token, &writer);
        if (status != 0)
            return status < 0 ? status : writer.count;
    }
    return writer.count;
}

static void copy_characters(uint8_t *destination, const uint8_t *source, int32_t length)
{
    if (length != 0)
        __builtin_memcpy(destination, source, (size_t)length);
}

int32_t mpd_hls_expand_variable_edits_utf8(const uint8_t *source, int32_t length,
                                            const variable_edit_utf8 *edits, int32_t edit_count, int64_t byte_limit,
                                            uint8_t *destination, int32_t capacity)
{
    if (length < 0 || edit_count < 0 || byte_limit <= 0 || capacity < 0 ||
        (length != 0 && source == NULL) || (edit_count != 0 && edits == NULL) ||
        (capacity != 0 && destination == NULL))
        return MPD_HLS_INVALID;

    int32_t input = 0;
    int64_t written = 0;
    for (int32_t i = 0; i < edit_count; ++i) {
        const variable_edit_utf8 edit = edits[i];
        if (edit.start < input || edit.start > length || edit.length < 3 || edit.length > length - edit.start ||
            edit.value_length < 0 || (edit.value_length != 0 && edit.value == NULL))
            return MPD_HLS_INVALID;

        const int32_t prefix = edit.start - input;
        const int64_t next = written + prefix + edit.value_length;
        if (next > byte_limit || next > INT32_MAX)
            return VARIABLE_BYTE_LIMIT;
        if (destination != NULL) {
            if (next > capacity)
                return MPD_HLS_CAPACITY;
            if (prefix != 0)
                copy_characters(destination + written, source + input, prefix);
            copy_characters(destination + written + prefix, edit.value, edit.value_length);
        }
        written = next;
        input = edit.start + edit.length;
    }

    const int32_t suffix = length - input;
    const int64_t total = written + suffix;
    if (total > byte_limit || total > INT32_MAX)
        return VARIABLE_BYTE_LIMIT;
    if (destination != NULL) {
        if (total > capacity)
            return MPD_HLS_CAPACITY;
        if (suffix != 0)
            copy_characters(destination + written, source + input, suffix);
    }
    return (int32_t)total;
}

static bool valid_variable_scalar(uint32_t scalar)
{
    return scalar >= 0x20 && (unsigned)(scalar - 0x7f) > 0x20 && scalar != '"';
}

static bool valid_variable_value(const uint8_t *value, int32_t length)
{
    if (length < 0 || (length != 0 && value == NULL))
        return false;
    for (int32_t i = 0; i < length; ) {
        uint32_t scalar;
        const int32_t width = mpd_read_utf8_scalar(value + i, length - i, &scalar);
        if (width <= 0 || !valid_variable_scalar(scalar))
            return false;
        i += width;
    }
    return true;
}

int32_t mpd_hls_validate_variable_utf8(const uint8_t *name, int32_t name_length,
                                  const uint8_t *value, int32_t value_length)
{
    if (name == NULL || name_length <= 0)
        return 1;
    for (int32_t i = 0; i < name_length; ++i) {
        uint8_t c = name[i];
        if ((unsigned)(c - '0') > 9 && (unsigned)((c | 0x20) - 'a') > 25 && c != '-' && c != '_')
            return 1;
    }
    return valid_variable_value(value, value_length) ? 0 : 2;
}

static bool equal_units(const uint8_t *left, const uint8_t *right, int32_t length)
{
    for (int32_t i = 0; i < length; ++i) {
        if (left[i] != right[i])
            return false;
    }
    return true;
}

static bool append_query_characters(const uint8_t *source, int32_t length, int32_t written,
                                    const uint8_t *name, int32_t name_length, bool *matches,
                                    uint8_t *output, int32_t capacity)
{
    if (*matches && (length > name_length - written ||
        (length != 0 && !equal_units(source, name + written, length))))
        *matches = false;

    if (output != NULL) {
        if (length > capacity - written)
            return false;
        copy_characters(output + written, source, length);
    }
    return true;
}

// The same decoder can compare a key, measure a value, or write a value.
static int32_t decode_query_component(const uint8_t *source, const uint8_t *end,
                                      const uint8_t *name, int32_t name_length, bool *matches,
                                      uint8_t *output, int32_t capacity, bool variable_value)
{
    const uint8_t *first = mpd_find_either_byte(source, end, '%', '%');
    // Validate syntax first so a malformed triplet wins over invalid UTF-8 in the component.
    for (const uint8_t *percent = first; percent < end; ) {
        if (mpd_uri_escaped_byte(percent, (size_t)(end - percent)) < 0)
            return QUERY_INVALID_PERCENT;
        percent = mpd_find_either_byte(percent + 3, end, '%', '%');
    }

    int32_t written = 0;
    const uint8_t *current = source;
    const uint8_t *percent = first;
    while (true) {
        int32_t literal_length = (int32_t)(percent - current);
        if (variable_value ? !valid_variable_value(current, literal_length) : !mpd_utf8_is_valid(current, percent))
            return QUERY_INVALID_UTF8;
        if (!append_query_characters(current, literal_length, written, name, name_length, matches, output, capacity))
            return MPD_HLS_CAPACITY;
        written += literal_length;
        if (percent == end)
            break;

        uint32_t scalar;
        uint8_t units[4];
        const int32_t unit_count = mpd_uri_escaped_utf8(percent, (size_t)(end - percent), units, &scalar);
        if (unit_count == 0 || (variable_value && !valid_variable_scalar(scalar)))
            return QUERY_INVALID_UTF8;
        current = percent + 3 * unit_count;

        if (!append_query_characters(units, unit_count, written, name, name_length, matches, output, capacity))
            return MPD_HLS_CAPACITY;
        written += unit_count;
        percent = mpd_find_either_byte(current, end, '%', '%');
    }

    *matches = *matches && written == name_length;
    return written;
}

int32_t mpd_hls_find_query_variable_utf8(const uint8_t *url, int32_t url_length,
                                    const uint8_t *name, int32_t name_length, mpd_hls_line *raw_value)
{
    if (url == NULL || url_length <= 0 || name_length < 0 ||
        (name_length != 0 && name == NULL) || raw_value == NULL)
        return MPD_HLS_INVALID;

    const uint8_t *url_end = url + url_length;
    const uint8_t *opening = mpd_find_either_byte(url, url_end, '?', '#');
    const uint8_t *pair = url_end;
    const uint8_t *end = url_end;
    if (opening < url_end && *opening == '?') {
        pair = opening + 1;
        end = mpd_find_either_byte(pair, url_end, '#', '#');
    }

    // Split preserves empty components, including the sole component of an empty query.
    while (true) {
        const uint8_t *pair_end = mpd_find_either_byte(pair, end, '&', '&');
        const uint8_t *equal = mpd_find_either_byte(pair, pair_end, '=', '=');
        bool matches = true;
        int32_t result = decode_query_component(pair, equal, name, name_length, &matches, NULL, 0, false);
        if (result < 0)
            return result;
        if (matches) {
            if (equal == pair_end)
                return QUERY_NO_VALUE;
            const uint8_t *value = equal + 1;
            if (value == pair_end)
                return QUERY_EMPTY;
            raw_value->start = (int32_t)(value - url);
            raw_value->length = (int32_t)(pair_end - value);
            matches = false;
            return decode_query_component(value, pair_end, NULL, 0, &matches, NULL, 0, false);
        }
        if (pair_end == end)
            break;
        pair = pair_end + 1;
    }
    return QUERY_MISSING;
}

int32_t mpd_hls_decode_query_value_utf8(const uint8_t *input, int32_t length, uint8_t *output, int32_t capacity)
{
    if (length < 0 || capacity < 0 || (length != 0 && input == NULL) || (capacity != 0 && output == NULL))
        return MPD_HLS_INVALID;
    if (length == 0)
        return 0;
    if (capacity == 0)
        return MPD_HLS_CAPACITY;

    bool matches = false;
    return decode_query_component(input, input + length, NULL, 0, &matches, output, capacity, false);
}

int32_t mpd_hls_measure_query_variable_value_utf8(const uint8_t *input, int32_t length)
{
    bool matches = false;
    return decode_query_component(input, input + length, NULL, 0, &matches, NULL, 0, true);
}
