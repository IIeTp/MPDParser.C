#include "mpd_media.h"
#include "../mpd-log-internal.h"

enum {
    WEBM_MISSING = -1,
    WEBM_MALFORMED = -2,
    WEBM_LIMIT = -3,
    WEBM_CAPACITY = -4
};

enum {
    WEBM_SEGMENT = 0x08538067,
    WEBM_CUES = 0x0c53bb6b,
    WEBM_CUE_POINT = 0x3b,
    WEBM_TRACK_POSITIONS = 0x37,
    WEBM_CLUSTER_POSITION = 0x71
};

typedef struct {
    uint64_t size;
    uint32_t id;
    int32_t payload;
    int32_t end;
    int unknown_size;
} webm_element;

static int read_vint(const uint8_t *input, int32_t *offset, int32_t end, int32_t max_width,
    uint64_t *value, int32_t *width)
{
    if (*offset >= end)
        return 0;

    uint32_t first = input[*offset];
    if (first >= 0x80) {
        ++*offset;
        *value = first & 0x7f;
        *width = 1;
        return 1;
    }
    if (first == 0)
        return 0;

    int32_t count = __builtin_clz(first) - 23;
    if (count > max_width || count > end - *offset)
        return 0;

    uint64_t result;
    if (count == 4) {
        result = mpd_be32(input + *offset) & UINT32_C(0x0fffffff);
    } else {
        result = first & ((UINT32_C(0x80) >> (count - 1)) - 1);
        for (int32_t i = 1; i < count; ++i)
            result = (result << 8) | input[*offset + i];
    }

    *offset += count;
    *value = result;
    *width = count;
    return 1;
}

// Clamping accepts the beginning of a Segment whose contents extend beyond the input window.
static int32_t read_element(const uint8_t *input, int32_t offset, int32_t end,
    int32_t *budget, webm_element *element)
{
    if (*budget <= 0)
        return WEBM_LIMIT;
    --*budget;

    uint64_t id;
    uint64_t size;
    int32_t width;
    if (!read_vint(input, &offset, end, 4, &id, &width) ||
        !read_vint(input, &offset, end, 8, &size, &width))
        return 0;

    uint64_t available = (uint32_t)(end - offset);
    element->id = (uint32_t)id;
    element->size = size;
    element->payload = offset;
    element->end = size >= available ? end : offset + (int32_t)size;
    // Preserve the reader's distinction: a one-byte 0xff size means 127.
    element->unknown_size = width >= 2 && size == ((UINT64_C(1) << (7 * width)) - 1);
    return 1;
}

static int32_t find_cluster_position(const uint8_t *input, int32_t cursor, int32_t end,
    int32_t *budget, uint64_t *position)
{
    while (end - cursor >= 2) {
        webm_element element;
        int32_t status = read_element(input, cursor, end, budget, &element);
        if (status <= 0)
            return status;

        cursor = element.unknown_size ? end : element.end;
        if (element.id != WEBM_TRACK_POSITIONS)
            continue;

        int32_t track_end = cursor;
        int32_t child = element.payload;
        while (track_end - child >= 2) {
            webm_element field;
            status = read_element(input, child, track_end, budget, &field);
            if (status == WEBM_LIMIT)
                return status;
            if (status == 0)
                break;

            if (field.id == WEBM_CLUSTER_POSITION && field.size <= 8 &&
                field.size <= (uint32_t)(track_end - field.payload)) {
                const uint8_t *bytes = input + field.payload;
                uint64_t raw = 0;
                if (field.size == 4) {
                    raw = mpd_be32(bytes);
                } else {
                    for (uint32_t i = 0; i < field.size; ++i)
                        raw = (raw << 8) | bytes[i];
                }

                if (raw <= INT64_MAX) {
                    *position = raw;
                    return 1;
                }
            }

            if (field.size == 0)
                break;
            child = field.end;
        }
    }

    return 0;
}

static int32_t classify_absent(const uint8_t *input, int32_t length)
{
    return mpd_contains_be32_marker(input, length, UINT32_C(0x1c53bb6b)) ? WEBM_MALFORMED : WEBM_MISSING;
}

static int32_t parse_webm_cues_window(const uint8_t *input, int32_t length, int64_t range_start,
    mpd_webm_range *ranges, int32_t capacity, int32_t max_elements, int32_t max_ranges, int32_t max_depth,
    int32_t first, int32_t end_exclusive)
{
    if (first < 0 || end_exclusive < first)
        return WEBM_MALFORMED;
    if (max_depth < 4)
        return WEBM_LIMIT;
    if (length < 4 || !input)
        return WEBM_MISSING;
    if (range_start < 0)
        return classify_absent(input, length);

    int32_t segment_payload = -1;
    int64_t segment_size = -1;
    int32_t cues_start = -1;
    int32_t cues_end = 0;
    int32_t cursor = 0;
    do {
        webm_element element;
        int32_t status = read_element(input, cursor, length, &max_elements, &element);
        if (status == WEBM_LIMIT)
            return status;
        if (status == 0)
            break;

        if (element.id == WEBM_CUES) {
            cues_start = element.payload;
            cues_end = element.unknown_size ? length : element.end;
            mpd_log_values(MPD_LOG_TRACE, "matroska", "Found Cues element",
                "payload_offset", cues_start, "payload_size", cues_end - cues_start);
            break;
        }

        if (element.id == WEBM_SEGMENT && segment_payload < 0) {
            segment_payload = element.payload;
            if (!element.unknown_size)
                segment_size = (int64_t)element.size;

            // Cluster positions are relative to the first Segment's payload.
            cursor = element.payload;
        } else {
            cursor = element.unknown_size ? length : element.end;
        }
    } while (length - cursor >= 2);

    if (cues_start < 0 || segment_size < 0)
        return classify_absent(input, length);

    int32_t count = 0;
    int32_t written = 0;
    uint64_t previous = 0;
    uint64_t next_after_window = 0;
    for (cursor = cues_start; cues_end - cursor >= 2;) {
        webm_element cue;
        int32_t status = read_element(input, cursor, cues_end, &max_elements, &cue);
        if (status == WEBM_LIMIT)
            return status;
        if (status == 0 || cue.id != WEBM_CUE_POINT)
            break;

        if (count >= max_ranges)
            return WEBM_LIMIT;

        cursor = cue.unknown_size ? cues_end : cue.end;
        uint64_t position;
        status = find_cluster_position(input, cue.payload, cursor, &max_elements, &position);
        if (status == WEBM_LIMIT)
            return status;

        if (status == 0 || (count > 0 && position <= previous))
            continue;

        if (count >= first && count < end_exclusive) {
            if (written >= capacity)
                return WEBM_CAPACITY;
            if (!ranges)
                return WEBM_MALFORMED;

            ranges[written++].start = (int64_t)position;
        } else if (count == end_exclusive) {
            next_after_window = position;
        }

        ++count;
        previous = position;
    }

    int64_t media_start;
    int64_t file_end;
    if (count == 0 || segment_size == 0 || previous >= (uint64_t)segment_size ||
        !mpd_add_offset(range_start, (uint32_t)segment_payload, &media_start) ||
        !mpd_add_offset(media_start, (uint64_t)(segment_size - 1), &file_end))
        return classify_absent(input, length);

    // Every accepted position, including the first after the window, lies within the checked file end.
    for (int32_t i = 0; i < written - 1; ++i) {
        ranges[i].start += media_start;
        ranges[i].end = media_start + ranges[i + 1].start - 1;
    }
    if (written > 0) {
        ranges[written - 1].start += media_start;
        ranges[written - 1].end = next_after_window > 0 ? media_start + (int64_t)next_after_window - 1 : file_end;
    }
    return written;
}

int32_t mpd_parse_webm_cues_window(const uint8_t *input, int32_t length, int64_t range_start,
    mpd_webm_range *ranges, int32_t capacity, int32_t max_elements, int32_t max_ranges, int32_t max_depth,
    int32_t first, int32_t end_exclusive)
{
    const int32_t status = parse_webm_cues_window(input, length, range_start, ranges, capacity, max_elements,
        max_ranges, max_depth, first, end_exclusive);
    switch (status) {
    case WEBM_MISSING:
        mpd_log_emit(MPD_LOG_TRACE, "matroska", "WebM Cues not found in the supplied bytes", status);
        break;
    case WEBM_CAPACITY:
        mpd_log_emit(MPD_LOG_TRACE, "matroska", "WebM Cues workspace too small", status);
        break;
    case WEBM_LIMIT:
        mpd_log_emit(MPD_LOG_ERROR, "matroska", "WebM Cues element, range or depth limit exceeded", status);
        break;
    case WEBM_MALFORMED:
        mpd_log_emit(MPD_LOG_ERROR, "matroska", "Invalid WebM Cues data or arguments", status);
        break;
    default:
        mpd_log_values(MPD_LOG_DEBUG, "matroska", "Parsed WebM Cues window",
            "first", first, "ranges", status);
        break;
    }
    return status;
}
