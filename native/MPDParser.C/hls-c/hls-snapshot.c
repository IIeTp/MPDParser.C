#include "mpd_hls.h"
#include "../mpd-bytes.h"

enum {
    SNAPSHOT_NONE,
    SNAPSHOT_START,
    SNAPSHOT_SESSION_DATA,
    SNAPSHOT_DATE_RANGE,
    SNAPSHOT_SERVER_CONTROL,
    SNAPSHOT_PART_INFORMATION,
    SNAPSHOT_PRELOAD_HINT,
    SNAPSHOT_RENDITION_REPORT,
    SNAPSHOT_PART,
    SNAPSHOT_SKIP
};

enum {
    SNAPSHOT_COMPLETE_ATTRIBUTES = 1,
    SNAPSHOT_NATIVE_DURATION = 2,
    SNAPSHOT_INDEPENDENT = 4,
    SNAPSHOT_GAP = 8,
    SNAPSHOT_RANGE_DECLARED = 16,
    SNAPSHOT_EMPTY_REMOVED_RANGES = 32
};

static_assert(sizeof(hls_snapshot_tag) == 64, "HLS snapshot tag ABI");

#define EXACT_FIELD(text, length, literal) \
    ((length) == sizeof(literal) - 1 && mpd_match_ascii_prefix(text, length, literal, sizeof(literal) - 1, false))

static int32_t read_tag(const uint8_t *name, size_t length, bool is_media)
{
    if (EXACT_FIELD(name, length, "START"))
        return SNAPSHOT_START;
    if (!is_media)
        return EXACT_FIELD(name, length, "SESSION-DATA") ? SNAPSHOT_SESSION_DATA : SNAPSHOT_NONE;

    if (EXACT_FIELD(name, length, "SKIP"))
        return SNAPSHOT_SKIP;
    if (EXACT_FIELD(name, length, "DATERANGE"))
        return SNAPSHOT_DATE_RANGE;
    if (EXACT_FIELD(name, length, "SERVER-CONTROL"))
        return SNAPSHOT_SERVER_CONTROL;
    if (EXACT_FIELD(name, length, "PART-INF"))
        return SNAPSHOT_PART_INFORMATION;
    if (EXACT_FIELD(name, length, "PRELOAD-HINT"))
        return SNAPSHOT_PRELOAD_HINT;
    if (EXACT_FIELD(name, length, "RENDITION-REPORT"))
        return SNAPSHOT_RENDITION_REPORT;
    return SNAPSHOT_NONE;
}

// The general scanner omits empty values. Only an exact, top-level empty assignment
// distinguishes empty from missing RECENTLY-REMOVED-DATERANGES in the public snapshot.
static bool has_empty_removed_ranges(const uint8_t *attributes, const uint8_t *end)
{
    static const char empty_removed_ranges[] = "RECENTLY-REMOVED-DATERANGES=\"\"";
    if ((size_t)(end - attributes) < sizeof(empty_removed_ranges) - 1)
        return false;

    const uint8_t *token = attributes;
    bool quoted = false;
    for (const uint8_t *cursor = attributes; ; ++cursor) {
        if (cursor == end || (*cursor == ',' && !quoted)) {
            const uint8_t *trimmed = token;
            const uint8_t *trimmed_end = cursor;
            mpd_trim_utf8(&trimmed, &trimmed_end);
            if (!quoted && EXACT_FIELD(trimmed, (size_t)(trimmed_end - trimmed),
                                       empty_removed_ranges))
                return true;
            if (cursor == end)
                return false;
            token = cursor + 1;
        } else if (*cursor == '"') {
            quoted = !quoted;
        }
    }
}

static int32_t yes_flag(const uint8_t *attributes, mpd_hls_line field, int32_t flag)
{
    if (field.length != 3)
        return 0;

    const uint8_t *text = attributes + field.start;
    if ((text[0] | text[1] | text[2]) > 127)
        return SNAPSHOT_COMPLETE_ATTRIBUTES;
    return mpd_match_ascii_prefix(text, 3, "yes", 3, true) ? flag : 0;
}

static const uint8_t *read_part_leading_fields(const uint8_t *attributes, const uint8_t *end,
    hls_snapshot_tag *output)
{
    static const char duration_key[] = "DURATION=";
    static const char uri_key[] = "URI=\"";
    if ((size_t)(end - attributes) < sizeof duration_key - 1 ||
        !mpd_bytes_equal(attributes, (const uint8_t *)duration_key, sizeof duration_key - 1))
        return attributes;

    const uint8_t *duration = attributes + sizeof duration_key - 1;
    const uint8_t *separator = mpd_find_either_byte(duration, end, ',', '"');
    if (separator == duration || separator == end || *separator != ',')
        return attributes;
    const uint8_t *uri_field = separator + 1;
    if ((size_t)(end - uri_field) < sizeof uri_key - 1 ||
        !mpd_bytes_equal(uri_field, (const uint8_t *)uri_key, sizeof uri_key - 1))
        return attributes;

    const uint8_t *uri = uri_field + sizeof uri_key - 1;
    const uint8_t *quote = mpd_find_either_byte(uri, end, '"', '"');
    if (quote == uri || quote == end)
        return attributes;
    const uint8_t *delimiter = quote + 1;
    if (delimiter != end && *delimiter != ',')
        return attributes;

    output->raw_duration = (mpd_hls_line){(int32_t)(duration - attributes), (int32_t)(separator - duration)};
    output->uri = (mpd_hls_line){(int32_t)(uri - attributes), (int32_t)(quote - uri)};
    return delimiter == end ? end : delimiter + 1;
}

static void read_part(const uint8_t *attributes, int32_t length, hls_snapshot_tag *output, hls_decimal *decimal,
    bool stable_input)
{
    mpd_hls_line independent = {0};
    mpd_hls_line gap = {0};
    const uint8_t *end = attributes + length;
    // A proven leading pair follows the same delimiter rules as the general lexer.
    const uint8_t *cursor = stable_input ? read_part_leading_fields(attributes, end, output) : attributes;
    mpd_profile_work("fields.input", length);
    mpd_profile_work(cursor == attributes ? "fields.fallback" :
        cursor == end ? "fields.full" : "fields.partial", cursor - attributes);
    mpd_profile_work("fields.rest", end - cursor);
    const uint8_t *unchecked = cursor;
    mpd_hls_attribute record;
    while (mpd_hls_next_attribute(attributes, end, &cursor, &record)) {
        const uint8_t *key = attributes + record.key_start;
        const size_t key_length = (size_t)record.key_length;
        const mpd_hls_line value = {record.value_start, record.value_length};
        // A contiguous parsed attribute ends at the same delimiter as the loose range scan.
        if (key == unchecked)
            unchecked = cursor;
        if (EXACT_FIELD(key, key_length, "URI"))
            output->uri = value;
        else if (EXACT_FIELD(key, key_length, "DURATION"))
            output->raw_duration = value;
        else if (EXACT_FIELD(key, key_length, "BYTERANGE"))
            output->byte_range = value;
        else if (EXACT_FIELD(key, key_length, "INDEPENDENT"))
            independent = value;
        else if (EXACT_FIELD(key, key_length, "GAP"))
            gap = value;
    }

    output->flags |= yes_flag(attributes, independent, SNAPSHOT_INDEPENDENT) |
                     yes_flag(attributes, gap, SNAPSHOT_GAP);
    if (!stable_input)
        unchecked = attributes;
    if (output->byte_range.length == 0 && unchecked != end &&
        mpd_hls_has_map_byterange_utf8(unchecked, (int32_t)(end - unchecked)))
        output->flags |= SNAPSHOT_RANGE_DECLARED;

    const uint8_t *duration = attributes + output->raw_duration.start;
    if (hls_read_decimal_fields_short_fraction(duration, duration + output->raw_duration.length,
            &output->duration, decimal, true))
        output->flags |= SNAPSHOT_NATIVE_DURATION;
}

static void read_skip(const uint8_t *attributes, int32_t length, hls_snapshot_tag *output)
{
    const uint8_t *cursor = attributes;
    const uint8_t *end = attributes + length;
    mpd_hls_attribute record;
    while (mpd_hls_next_attribute(attributes, end, &cursor, &record)) {
        const uint8_t *key = attributes + record.key_start;
        const size_t key_length = (size_t)record.key_length;
        const mpd_hls_line value = {record.value_start, record.value_length};
        if (EXACT_FIELD(key, key_length, "SKIPPED-SEGMENTS"))
            output->raw_skipped = value;
        else if (EXACT_FIELD(key, key_length, "RECENTLY-REMOVED-DATERANGES"))
            output->removed_ranges = value;
    }

    const uint8_t *skipped = attributes + output->raw_skipped.start;
    mpd_hls_read_sequence_utf8(skipped, skipped + output->raw_skipped.length, INT64_MAX, &output->skipped);
    if (output->removed_ranges.length == 0 && has_empty_removed_ranges(attributes, attributes + length))
        output->flags |= SNAPSHOT_EMPTY_REMOVED_RANGES;
}

static inline int32_t read_snapshot(const uint8_t *line, int32_t length, int32_t is_media,
    hls_snapshot_tag *output, hls_decimal *decimal, bool stable_input, bool parse_skip)
{
    if (length < 0 || output == NULL || (length != 0 && line == NULL)) {
        mpd_profile_work("snapshot.invalid", 0);
        return MPD_HLS_INVALID;
    }
    mpd_profile_work(is_media ? "snapshot.media" : "snapshot.master", length);
    static const uint8_t part_prefix[] = "#EXT-X-PART:";
    const bool part = is_media && (size_t)length >= sizeof part_prefix - 1 &&
        mpd_bytes_equal_short(line, part_prefix, sizeof part_prefix - 1);
    if (!part && !mpd_match_ascii_prefix(line, (size_t)length, "#EXT-X-", 7, false)) {
        mpd_profile_work("snapshot.unrelated", length);
        return SNAPSHOT_NONE;
    }

    const uint8_t *end = line + length;
    const uint8_t *name = line + 7;
    const uint8_t *separator = part ? name + 4 : mpd_find_either_byte(name, end, ':', ':');
    if (separator == end) {
        mpd_profile_work("snapshot.bare", length);
        return SNAPSHOT_NONE;
    }

    const int32_t kind = part ? SNAPSHOT_PART : read_tag(name, (size_t)(separator - name), is_media != 0);
#if defined(MPD_CORPUS_WORK)
    static const char *const events[] = {
        "snapshot.unknown", "snapshot.start", "snapshot.session", "snapshot.date", "snapshot.control",
        "snapshot.info", "snapshot.hint", "snapshot.report", "snapshot.part", "snapshot.skip"
    };
    static_assert(sizeof events / sizeof *events == SNAPSHOT_SKIP + 1);
    mpd_profile_work("snapshot.header", separator + 1 - line);
    mpd_profile_work(kind == SNAPSHOT_SKIP && !parse_skip ? "snapshot.deferred" : events[kind],
        end - separator - 1);
#endif
    if (kind == SNAPSHOT_NONE)
        return kind;

    const uint8_t *attributes = separator + 1;
    *output = (hls_snapshot_tag){.skipped = -1, .attributes_start = (int32_t)(attributes - line)};
    if (kind != SNAPSHOT_PART && kind != SNAPSHOT_SKIP)
        return kind;

    const int32_t attribute_length = (int32_t)(end - attributes);
    if (kind == SNAPSHOT_PART)
        read_part(attributes, attribute_length, output, decimal, stable_input);
    else if (parse_skip)
        read_skip(attributes, attribute_length, output);
    return kind;
}

int32_t hls_read_snapshot_with_decimal(const uint8_t *line, int32_t length, bool parse_skip,
    hls_snapshot_tag *output, hls_decimal *decimal)
{
    return read_snapshot(line, length, 1, output, decimal, true, parse_skip);
}

int32_t mpd_read_hls_snapshot_tag_utf8(const uint8_t *line, int32_t length, int32_t is_media, hls_snapshot_tag *output)
{
    const uintptr_t start = (uintptr_t)line;
    const uintptr_t result = (uintptr_t)output;
    const bool stable_input = length > 0 && result - start >= (uintptr_t)length &&
                              start - result >= sizeof(*output);
    return read_snapshot(line, length, is_media, output, NULL, stable_input, true);
}

#undef EXACT_FIELD
