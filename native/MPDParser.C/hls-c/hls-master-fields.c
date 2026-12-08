#include "hls-master-internal.h"
#include "../mpd-bytes.h"

enum {
    VARIANT_CODECS, VARIANT_AUDIO, VARIANT_VIDEO, VARIANT_NAME, VARIANT_SUBTITLES, VARIANT_VIDEO_RANGE,
    VARIANT_BANDWIDTH, VARIANT_AVERAGE_BANDWIDTH, VARIANT_RESOLUTION, VARIANT_FRAME_RATE
};

enum {
    RENDITION_TYPE, RENDITION_GROUP_ID, RENDITION_NAME, RENDITION_URI, RENDITION_LANGUAGE,
    RENDITION_CHANNELS, RENDITION_CHARACTERISTICS, RENDITION_DEFAULT, RENDITION_AUTOSELECT, RENDITION_FORCED
};

enum { RENDITION_OTHER, RENDITION_VIDEO, RENDITION_AUDIO, RENDITION_SUBTITLES };

enum {
    MASTER_BANDWIDTH = 1,
    MASTER_AVERAGE_BANDWIDTH = 2,
    MASTER_RESOLUTION = 4,
    MASTER_FRAME_RATE = 8,
    MASTER_DEFAULT = 16,
    MASTER_AUTOSELECT = 32,
    MASTER_FORCED = 64,
    MASTER_UNICODE_RENDITION = 128
};

static_assert(sizeof(hls_master_fields) == 112, "HLS master fields ABI");

#define KEY_EQUAL(key, literal) mpd_bytes_equal((key), (const uint8_t *)(literal), sizeof(literal) - 1)

static int32_t find_variant_field(const uint8_t *key, size_t length)
{
    switch (length) {
    case 4:
        return KEY_EQUAL(key, "NAME") ? VARIANT_NAME : -1;
    case 5:
        if (KEY_EQUAL(key, "AUDIO"))
            return VARIANT_AUDIO;
        return KEY_EQUAL(key, "VIDEO") ? VARIANT_VIDEO : -1;
    case 6:
        return KEY_EQUAL(key, "CODECS") ? VARIANT_CODECS : -1;
    case 9:
        if (KEY_EQUAL(key, "BANDWIDTH"))
            return VARIANT_BANDWIDTH;
        return KEY_EQUAL(key, "SUBTITLES") ? VARIANT_SUBTITLES : -1;
    case 10:
        if (KEY_EQUAL(key, "RESOLUTION"))
            return VARIANT_RESOLUTION;
        return KEY_EQUAL(key, "FRAME-RATE") ? VARIANT_FRAME_RATE : -1;
    case 11:
        return KEY_EQUAL(key, "VIDEO-RANGE") ? VARIANT_VIDEO_RANGE : -1;
    case 17:
        return KEY_EQUAL(key, "AVERAGE-BANDWIDTH") ? VARIANT_AVERAGE_BANDWIDTH : -1;
    default:
        return -1;
    }
}

static int32_t find_rendition_field(const uint8_t *key, size_t length)
{
    switch (length) {
    case 3:
        return KEY_EQUAL(key, "URI") ? RENDITION_URI : -1;
    case 4:
        if (KEY_EQUAL(key, "TYPE"))
            return RENDITION_TYPE;
        return KEY_EQUAL(key, "NAME") ? RENDITION_NAME : -1;
    case 6:
        return KEY_EQUAL(key, "FORCED") ? RENDITION_FORCED : -1;
    case 7:
        return KEY_EQUAL(key, "DEFAULT") ? RENDITION_DEFAULT : -1;
    case 8:
        if (KEY_EQUAL(key, "GROUP-ID"))
            return RENDITION_GROUP_ID;
        if (KEY_EQUAL(key, "LANGUAGE"))
            return RENDITION_LANGUAGE;
        return KEY_EQUAL(key, "CHANNELS") ? RENDITION_CHANNELS : -1;
    case 10:
        return KEY_EQUAL(key, "AUTOSELECT") ? RENDITION_AUTOSELECT : -1;
    case 15:
        return KEY_EQUAL(key, "CHARACTERISTICS") ? RENDITION_CHARACTERISTICS : -1;
    default:
        return -1;
    }
}

#undef KEY_EQUAL

static bool read_integer(const uint8_t *begin, const uint8_t *end, int32_t *result)
{
    uint64_t number;
    if (end - begin <= 9) {
        // Nine decimal digits cannot exceed INT32_MAX.
        int64_t short_number;
        if (!mpd_read_short_decimal(begin, end, &short_number))
            return false;
        number = (uint64_t)short_number;
    } else if (!mpd_read_decimal_prefix(&begin, end, INT32_MAX, &number) || begin != end) {
        return false;
    }
    *result = (int32_t)number;
    return true;
}

static bool read_resolution(const uint8_t *value, int32_t length, int32_t *width, int32_t *height)
{
    const uint8_t *end = value + length;
    const uint8_t *separator = value;
    uint64_t parsed_width;
    if (length <= 10) {
        // A separator leaves at most nine bytes for the width.
        int64_t short_width;
        separator = mpd_read_short_decimal_prefix(value, end, &short_width);
        if (separator == value)
            return false;
        parsed_width = (uint64_t)short_width;
    } else if (!mpd_read_decimal_prefix(&separator, end, INT32_MAX, &parsed_width)) {
        return false;
    }
    if (separator == end || (*separator != 'x' && *separator != 'X'))
        return false;

    *width = (int32_t)parsed_width;
    return read_integer(separator + 1, end, height);
}

static bool read_frame_rate(const uint8_t *value, int32_t length, double *result)
{
    const uint8_t *end = value + length;
    if (length >= 4 && length <= 6 && value[2] == '.') {
        int64_t whole, fraction;
        if (!mpd_read_short_decimal(value, value + 2, &whole) ||
            !mpd_read_short_decimal(value + 3, end, &fraction))
            return false;
        if (fraction == 0) {
            *result = (double)whole;
            return true;
        }
        static const uint32_t scales[] = {10, 100, 1000};
        const uint32_t scale = scales[length - 4];
        *result = (double)(whole * scale + fraction) / (double)scale;
        return true;
    }
    return mpd_hls_read_plain_decimal_utf8(value, end, result);
}

static void read_variant(const uint8_t *source, hls_master_fields *output)
{
    const mpd_hls_line bandwidth = output->fields[VARIANT_BANDWIDTH];
    const uint8_t *raw_bandwidth = source + bandwidth.start;
    if (read_integer(raw_bandwidth, raw_bandwidth + bandwidth.length, &output->bandwidth))
        output->flags |= MASTER_BANDWIDTH;

    const mpd_hls_line average = output->fields[VARIANT_AVERAGE_BANDWIDTH];
    const uint8_t *raw_average = source + average.start;
    if (read_integer(raw_average, raw_average + average.length, &output->average_bandwidth))
        output->flags |= MASTER_AVERAGE_BANDWIDTH;

    const mpd_hls_line resolution = output->fields[VARIANT_RESOLUTION];
    if (read_resolution(source + resolution.start, resolution.length, &output->width, &output->height))
        output->flags |= MASTER_RESOLUTION;

    const mpd_hls_line rate = output->fields[VARIANT_FRAME_RATE];
    if (read_frame_rate(source + rate.start, rate.length, &output->frame_rate))
        output->flags |= MASTER_FRAME_RATE;
}

static int32_t read_yes(const uint8_t *source, mpd_hls_line field, int32_t flag)
{
    if (field.length != 3)
        return 0;
    const uint8_t *value = source + field.start;
    const uint32_t bytes = ((uint32_t)mpd_be16(value) << 8) | value[2];
    if ((bytes | 0x202020u) == 0x796573u) // "yes"
        return flag;
    return (bytes & 0x808080u) != 0 ? MASTER_UNICODE_RENDITION : 0;
}

static void read_rendition_type(const uint8_t *value, int32_t length, hls_master_fields *output)
{
    uint64_t leading;
    uint8_t last;
    if (length == 5) {
        leading = mpd_be32(value);
        last = value[4];
        if ((last | 0x20u) == 'o') {
            const uint32_t name = (uint32_t)leading | 0x20202020u;
            if (name == mpd_be32((const uint8_t *)"audi")) {
                output->rendition_type = RENDITION_AUDIO;
                return;
            }
            if (name == mpd_be32((const uint8_t *)"vide")) {
                output->rendition_type = RENDITION_VIDEO;
                return;
            }
        }
    } else if (length == 9) {
        leading = mpd_be64(value);
        last = value[8];
        if ((last | 0x20u) == 's' &&
            (leading | UINT64_C(0x2020202020202020)) == mpd_be64((const uint8_t *)"subtitle")) {
            output->rendition_type = RENDITION_SUBTITLES;
            return;
        }
    } else {
        return;
    }
    if ((leading & UINT64_C(0x8080808080808080)) != 0 || last > 127)
        output->flags |= MASTER_UNICODE_RENDITION;
}

static void read_rendition(const uint8_t *source, hls_master_fields *output)
{
    const mpd_hls_line type = output->fields[RENDITION_TYPE];
    read_rendition_type(source + type.start, type.length, output);

    output->flags |= read_yes(source, output->fields[RENDITION_DEFAULT], MASTER_DEFAULT) |
                     read_yes(source, output->fields[RENDITION_AUTOSELECT], MASTER_AUTOSELECT) |
                     read_yes(source, output->fields[RENDITION_FORCED], MASTER_FORCED);
}

[[clang::always_inline]] static inline void project_fields(const uint8_t *source, int32_t length,
    bool rendition, hls_master_fields *output)
{
    const uint8_t *cursor = source;
    const uint8_t *end = source + length;
    mpd_hls_attribute attribute;
    const uint8_t *key;
    [[clang::always_inline]]
    while (mpd_hls_next_attribute_with_key(source, end, &cursor, &attribute, &key)) {
        const size_t key_length = (size_t)attribute.key_length;
        const int32_t field = rendition ? find_rendition_field(key, key_length) : find_variant_field(key, key_length);
        if (field >= 0)
            output->fields[field] = (mpd_hls_line){attribute.value_start, attribute.value_length};
    }
}

void hls_master_project_fields(const uint8_t *source, int32_t length, bool rendition, hls_master_fields *output)
{
    *output = (hls_master_fields){0};
    if (length == 0)
        return;

    if (rendition) {
        project_fields(source, length, true, output);
        read_rendition(source, output);
    } else {
        project_fields(source, length, false, output);
        read_variant(source, output);
    }
}
