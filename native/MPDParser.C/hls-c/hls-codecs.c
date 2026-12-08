#include "mpd_hls.h"

enum {
    CODEC_OTHER,
    CODEC_VIDEO,
    CODEC_AUDIO,
    CODEC_SUBTITLE,
    CODEC_DOLBY_VISION,
    CODEC_AV1,
    CODEC_VP9
};

enum {
    HLS_CODEC_DV = 1,
    HLS_CODEC_HDR10 = 2,
    HLS_CODEC_UNICODE = -3
};

static_assert(sizeof(hls_codec_result) == 28, "HLS codec result ABI");

static int codec_kind(const uint8_t *prefix, size_t length)
{
#define IS(codec) mpd_match_ascii_prefix(prefix, length, codec, sizeof(codec) - 1, true)
    switch (length) {
    case 3:
        switch (*prefix | 0x20) {
        case 'a':
            if (IS("av1"))
                return CODEC_AV1;
            return IS("aac") ? CODEC_AUDIO : CODEC_OTHER;
        case 'd':
            return IS("dts") ? CODEC_AUDIO : CODEC_OTHER;
        case 'm':
            return IS("mp3") ? CODEC_AUDIO : CODEC_OTHER;
        case 's':
            return IS("srt") ? CODEC_SUBTITLE : CODEC_OTHER;
        case 'v':
            if (IS("vp9"))
                return CODEC_VP9;
            return IS("vp8") ? CODEC_VIDEO : CODEC_OTHER;
        default:
            return CODEC_OTHER;
        }
    case 4:
        switch (*prefix | 0x20) {
        case 'a':
            if (IS("av01"))
                return CODEC_AV1;
            if (IS("avc1") || IS("avc2") || IS("avc3") || IS("avc4"))
                return CODEC_VIDEO;
            return IS("ac-3") || IS("ac-4") || IS("alac") ? CODEC_AUDIO : CODEC_OTHER;
        case 'c':
            return IS("c608") ? CODEC_SUBTITLE : CODEC_OTHER;
        case 'd':
            if (IS("dvh1") || IS("dvhe"))
                return CODEC_DOLBY_VISION;
            if (IS("dtsc") || IS("dtse") || IS("dtsh") || IS("dtsl"))
                return CODEC_AUDIO;
            return IS("dfxp") ? CODEC_SUBTITLE : CODEC_OTHER;
        case 'e':
            return IS("ec-3") || IS("eac3") ? CODEC_AUDIO : CODEC_OTHER;
        case 'f':
            return IS("flac") ? CODEC_AUDIO : CODEC_OTHER;
        case 'h':
            return IS("hev1") || IS("hev2") || IS("hvc1") || IS("h263") || IS("h264")
                ? CODEC_VIDEO : CODEC_OTHER;
        case 'm':
            if (IS("mp4v"))
                return CODEC_VIDEO;
            return IS("mp4a") ? CODEC_AUDIO : CODEC_OTHER;
        case 'o':
            return IS("opus") ? CODEC_AUDIO : CODEC_OTHER;
        case 's':
            return IS("stpp") || IS("sami") ? CODEC_SUBTITLE : CODEC_OTHER;
        case 't':
            return IS("tx3g") || IS("ttml") ? CODEC_SUBTITLE : CODEC_OTHER;
        case 'v':
            return IS("vp09") ? CODEC_VP9 : CODEC_OTHER;
        case 'w':
            return IS("wvtt") ? CODEC_SUBTITLE : CODEC_OTHER;
        default:
            return CODEC_OTHER;
        }
    case 6:
        if (IS("theora"))
            return CODEC_VIDEO;
        return IS("vorbis") ? CODEC_AUDIO : CODEC_OTHER;
    default:
        return CODEC_OTHER;
    }
#undef IS
}

static int32_t dynamic_range(int kind, const uint8_t *dot, const uint8_t *end)
{
    if (kind == CODEC_DOLBY_VISION)
        return HLS_CODEC_DV;
    if (kind != CODEC_AV1 && kind != CODEC_VP9)
        return 0;

    const int index = kind == CODEC_AV1 ? 3 : 1;
    const uint8_t *part = dot;
    const uint8_t *begin = dot;
    for (int i = 0; i < index; ++i) {
        if (part == end)
            return 0;
        begin = part + 1;
        part = mpd_find_either_byte(begin, end, '.', '.');
    }
    while (begin < part && *begin == '0')
        ++begin;
    if (kind == CODEC_AV1)
        return part - begin == 2 && begin[0] == '1' && begin[1] == '0' ? HLS_CODEC_HDR10 : 0;
    return part - begin == 1 && *begin == '2' ? HLS_CODEC_HDR10 : 0;
}

static void clear_none(const uint8_t *source, mpd_hls_line *codec)
{
    if (codec->length == 4 && mpd_match_ascii_prefix(source + codec->start, 4, "none", 4, false))
        *codec = (mpd_hls_line){0};
}

int32_t mpd_project_hls_codecs_utf8(const uint8_t *source, int32_t length, uint8_t *normalized,
                               int32_t capacity, hls_codec_result *result)
{
    if (length < 0 || capacity < 0 || result == NULL ||
        (length != 0 && source == NULL) || (capacity != 0 && normalized == NULL))
        return MPD_HLS_INVALID;

    hls_codec_result projection = {0};
    if (length == 0) {
        *result = projection;
        return 0;
    }

    const uint8_t *end = source + length;
    const uint8_t *read = source;
    int32_t written = 0;
    int32_t token_count = 0;
    mpd_hls_line first = {0};
    mpd_hls_line second = {0};
    while (read < end) {
        const uint8_t *token = read;
        const uint8_t *comma = mpd_find_either_byte(token, end, ',', ',');
        read = comma == end ? end : comma + 1;
        const uint8_t *token_end = comma;
        mpd_trim_utf8(&token, &token_end);
        if (token == token_end)
            continue;

        const mpd_hls_line range = {(int32_t)(token - source), (int32_t)(token_end - token)};
        if (token_count == 0)
            first = range;
        else if (token_count == 1)
            second = range;

        const uint8_t *dot = mpd_find_either_byte(token, token_end, '.', '.');
        for (const uint8_t *prefix = token; prefix < dot; ++prefix) {
            if (*prefix > 127)
                return HLS_CODEC_UNICODE;
        }
        const int kind = codec_kind(token, (size_t)(dot - token));
        if (projection.video.length == 0 &&
            (kind == CODEC_VIDEO || kind == CODEC_DOLBY_VISION || kind == CODEC_AV1 || kind == CODEC_VP9)) {
            projection.video = range;
            projection.dynamic_range = dynamic_range(kind, dot, token_end);
        } else if (projection.audio.length == 0 && kind == CODEC_AUDIO) {
            projection.audio = range;
        } else if (projection.subtitle.length == 0 && kind == CODEC_SUBTITLE) {
            projection.subtitle = range;
        }

        const bool avc = mpd_match_ascii_prefix(token, (size_t)range.length, "avc", 3, true);
        const int32_t size = avc ? 3 : range.length;
        const int32_t separator = token_count == 0 ? 0 : 2;
        if (separator > capacity - written || size > capacity - written - separator)
            return MPD_HLS_CAPACITY;
        if (separator != 0) {
            normalized[written++] = ',';
            normalized[written++] = ' ';
        }
        if (avc) {
            normalized[written++] = 'A';
            normalized[written++] = 'V';
            normalized[written++] = 'C';
        } else {
            for (const uint8_t *unit = token; unit < token_end; ++unit)
                normalized[written++] = *unit;
        }
        ++token_count;
    }

    if (projection.video.length == 0 && projection.audio.length == 0 &&
        projection.subtitle.length == 0 && token_count == 2) {
        projection.video = first;
        projection.audio = second;
        clear_none(source, &projection.video);
        clear_none(source, &projection.audio);
    }
    *result = projection;
    return written;
}
