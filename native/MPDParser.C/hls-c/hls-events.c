#include "mpd_hls.h"

enum {
    HLS_OTHER = 0,
    HLS_MEDIA_URI = 1,
    HLS_STRAY_URI = 2,
    HLS_MASTER_URI = 3,
    HLS_EXTINF = 4,
    HLS_BYTERANGE = 5,
    HLS_MAP = 6,
    HLS_KEY = 7,
    HLS_PROGRAM_DATE_TIME = 8,
    HLS_MEDIA_SEQUENCE = 9,
    HLS_DISCONTINUITY_SEQUENCE = 10,
    HLS_PLAYLIST_TYPE = 11,
    HLS_TARGETDURATION = 12,
    HLS_ENDLIST = 13,
    HLS_DISCONTINUITY = 14,
    HLS_DEFINE = 15,
    HLS_STREAM_INF = 16,
    HLS_I_FRAME_STREAM_INF = 17,
    HLS_MEDIA = 18,
    HLS_SESSION_KEY = 19,
    HLS_BITRATE = MPD_HLS_EVENT_BITRATE
};

enum {
    HLS_MASTER = 1,
    HLS_PENDING_URI = 2
};

typedef struct {
    bool master;
    bool pending_uri;
} hls_event_state;

static inline uint64_t pack_events(int32_t count, uint32_t state)
{
    return ((uint64_t)state << 32) | (uint32_t)count;
}

// Keep URI classification small enough to inline without the tag dispatch.
[[gnu::noinline]] static int32_t tag_kind(const uint8_t *line, size_t length, int32_t *prefix)
{
    // The caller has already checked the initial '#'.
    if (length < 8 || !mpd_match_ascii_prefix(line + 1, 3, "ext", 3, true))
        return HLS_OTHER;
    const uint8_t separator = line[4];
    if (separator != '-') {
        if ((separator | 0x20) == 'i' && mpd_match_ascii_prefix(line + 5, 3, "nf:", 3, true)) {
            *prefix = 8;
            return HLS_EXTINF;
        }
        return HLS_OTHER;
    }
    if (!mpd_match_ascii_prefix(line + 5, 2, "x-", 2, true))
        return HLS_OTHER;

    const uint8_t *suffix = line + 7;
    const size_t suffix_length = length - 7;
    // The dispatch below already matches the first byte of each lowercase tag.
#define PREFIX_EVENT(tag, kind) \
    if (mpd_match_ascii_prefix(suffix + 1, suffix_length - 1, (tag) + 1, sizeof(tag) - 2, true)) { \
        *prefix = (int32_t)(7 + sizeof(tag) - 1); \
        return kind; \
    }
#define EXACT_EVENT(tag, kind) \
    if (suffix_length == sizeof(tag) - 1 && \
        mpd_match_ascii_prefix(suffix + 1, suffix_length - 1, (tag) + 1, sizeof(tag) - 2, true)) { \
        *prefix = (int32_t)(7 + sizeof(tag) - 1); \
        return kind; \
    }

    switch (*suffix | 0x20) {
    case 'b':
        PREFIX_EVENT("byterange:", HLS_BYTERANGE)
        PREFIX_EVENT("bitrate:", HLS_BITRATE)
        break;
    case 'd':
        PREFIX_EVENT("discontinuity-sequence:", HLS_DISCONTINUITY_SEQUENCE)
        EXACT_EVENT("discontinuity", HLS_DISCONTINUITY)
        // Variable declarations are matched ordinally, including the shared prefix.
        if (mpd_match_ascii_prefix(line, length, "#EXT-X-DEFINE:", 14, false)) {
            *prefix = 14;
            return HLS_DEFINE;
        }
        if (length == 13 && mpd_match_ascii_prefix(line, length, "#EXT-X-DEFINE", 13, false)) {
            *prefix = 13;
            return HLS_DEFINE;
        }
        break;
    case 'e':
        EXACT_EVENT("endlist", HLS_ENDLIST)
        break;
    case 'i':
        PREFIX_EVENT("i-frame-stream-inf:", HLS_I_FRAME_STREAM_INF)
        break;
    case 'k':
        PREFIX_EVENT("key:", HLS_KEY)
        break;
    case 'm':
        PREFIX_EVENT("map:", HLS_MAP)
        PREFIX_EVENT("media-sequence:", HLS_MEDIA_SEQUENCE)
        PREFIX_EVENT("media:", HLS_MEDIA)
        break;
    case 'p':
        PREFIX_EVENT("program-date-time:", HLS_PROGRAM_DATE_TIME)
        PREFIX_EVENT("playlist-type:", HLS_PLAYLIST_TYPE)
        break;
    case 's':
        PREFIX_EVENT("stream-inf:", HLS_STREAM_INF)
        PREFIX_EVENT("session-key:", HLS_SESSION_KEY)
        break;
    case 't':
        PREFIX_EVENT("targetduration:", HLS_TARGETDURATION)
        break;
    default:
        break;
    }

#undef EXACT_EVENT
#undef PREFIX_EVENT
    return HLS_OTHER;
}

static inline int32_t classify_event(const uint8_t *text, int32_t length, hls_event_state *state, int32_t *prefix)
{
    if (*text == '#') {
        mpd_profile_work("tag.input", length);
        const int32_t kind = tag_kind(text, (size_t)length, prefix);
        mpd_profile_work(kind == HLS_EXTINF ? "tag.extinf" : kind == HLS_BYTERANGE ? "tag.byterange" :
                         kind == HLS_OTHER ? "tag.other" : "tag.named", length);
        if (!state->master && (kind == HLS_EXTINF || kind == HLS_BYTERANGE))
            state->pending_uri = true;
        return kind;
    }

    *prefix = 0;
    if (state->master)
        return HLS_MASTER_URI;
    if (!state->pending_uri)
        return HLS_STRAY_URI;
    state->pending_uri = false;
    return HLS_MEDIA_URI;
}

static inline void classify_line(const uint8_t *source, mpd_hls_line line,
    hls_event_state *state, mpd_hls_event *event)
{
    int32_t prefix = line.length;
    event->kind = classify_event(source + line.start, line.length, state, &prefix);
    event->line_start = line.start;
    event->line_length = line.length;
    event->value_start = line.start + prefix;
    event->value_length = line.length - prefix;
}

static inline void classify_media_line(const uint8_t *source, mpd_hls_line line,
    hls_event_state *state, hls_media_event *event)
{
    int32_t prefix = 0;
    const int32_t kind = classify_event(source + line.start, line.length, state, &prefix);
    *event = (hls_media_event){kind, line.start + prefix, line.length - prefix};
}

static uint64_t scan_events(const uint8_t *source, int32_t length, int32_t start,
                            mpd_hls_event *events, int32_t capacity, int32_t mode, int32_t *range_tags)
{
    if (start > length || (length != 0 && (source == NULL || (capacity != 0 && events == NULL))))
        return pack_events(MPD_HLS_INVALID, 0);

    hls_event_state state = {
        .master = (mode & HLS_MASTER) != 0,
        .pending_uri = (mode & HLS_PENDING_URI) != 0
    };
    if (length == 0)
        return pack_events(0, state.pending_uri);

    const uint8_t *cursor = source + start;
    const uint8_t *end = source + length;
    int32_t count = 0;
    int32_t ranges = 0;
    uint32_t fragments = 0;
    mpd_hls_line line;
    while (mpd_hls_next_line_utf8(source, end, &cursor, &line)) {
        if (count == capacity) {
            count = MPD_HLS_CAPACITY;
            break;
        }
        mpd_hls_event *event = events + count;
        classify_line(source, line, &state, event);
        fragments += event->kind == HLS_MAP || event->kind == HLS_MEDIA_URI;
        if (range_tags != NULL &&
            (event->kind == HLS_BYTERANGE || (event->kind == HLS_MAP &&
             mpd_hls_may_have_byterange(source + event->value_start, event->value_length))))
            ++ranges;
        ++count;
    }

    if (range_tags != NULL)
        *range_tags = ranges;
    return pack_events(count, (fragments << 1) | state.pending_uri);
}

int32_t mpd_hls_read_media_event_batch(const uint8_t *source, const uint8_t *end,
    const uint8_t **cursor, bool *pending_uri, hls_media_event *events, int32_t capacity)
{
    hls_event_state state = {.pending_uri = *pending_uri};
    int32_t count = 0;
    mpd_hls_line line;
    while (count < capacity && mpd_hls_next_line_utf8(source, end, cursor, &line))
        classify_media_line(source, line, &state, events + count++);
    *pending_uri = state.pending_uri;
    return count;
}

bool mpd_hls_read_media_event_line(const uint8_t *source, const uint8_t *end,
    bool *pending_uri, hls_media_event *event)
{
    mpd_hls_line line;
    if (!mpd_hls_trim_line_utf8(source, source, end, &line))
        return false;
    hls_event_state state = {.pending_uri = *pending_uri};
    classify_media_line(source, line, &state, event);
    *pending_uri = state.pending_uri;
    return true;
}

int32_t mpd_hls_read_master_event_batch(const uint8_t *source, const uint8_t *end,
    const uint8_t **cursor, mpd_hls_event *events, int32_t capacity)
{
    hls_event_state state = {.master = true};
    int32_t count = 0;
    mpd_hls_line line;
    while (count < capacity && mpd_hls_next_line_utf8(source, end, cursor, &line))
        classify_line(source, line, &state, events + count++);
    return count;
}

bool mpd_hls_read_master_track_tag_at(const uint8_t *source, const uint8_t *end, const uint8_t *start,
    mpd_hls_event *event)
{
    const size_t length = (size_t)(end - start);
    if (length < 8 || !mpd_match_ascii_prefix(start, length, "#ext-x-", 7, true))
        return false;

    int32_t kind, prefix;
#define TRACK_PREFIX(tag, event_kind) \
    if (!mpd_match_ascii_prefix(start + 8, length - 8, (tag) + 1, sizeof(tag) - 2, true)) \
        return false; \
    kind = event_kind; \
    prefix = (int32_t)(7 + sizeof(tag) - 1); \
    break

    switch (start[7] | 0x20) {
    case 'i':
        TRACK_PREFIX("i-frame-stream-inf:", HLS_I_FRAME_STREAM_INF);
    case 'm':
        TRACK_PREFIX("media:", HLS_MEDIA);
    case 's':
        TRACK_PREFIX("stream-inf:", HLS_STREAM_INF);
    default:
        return false;
    }
#undef TRACK_PREFIX

    // The full tag prefix matched, so it cannot contain a newline or be trimmed.
    const uint8_t *value = start + prefix;
    const uint8_t *line_end = mpd_find_either_byte(value, end, '\n', '\n');
    // The matched colon always precedes line_end, even for an empty value.
    const uint8_t last = line_end[-1];
    if ((unsigned)(last - 0x21) >= 0x5f) {
        if (last == '\r' && (unsigned)(line_end[-2] - 0x21) < 0x5f)
            --line_end;
        else
            mpd_trim_utf8(&start, &line_end);
    }
    *event = (mpd_hls_event){
        kind, (int32_t)(start - source), (int32_t)(line_end - start),
        (int32_t)(value - source), (int32_t)(line_end - value)
    };
    return true;
}

uint64_t mpd_scan_hls_events_utf8(const uint8_t *source, int32_t length, int32_t start,
                                  mpd_hls_event *events, int32_t capacity, int32_t mode, int32_t *range_tags)
{
    if (range_tags != NULL)
        *range_tags = 0;
    if (length < 0 || (uint32_t)start > (uint32_t)length || capacity < 0 ||
        (length != 0 && source == NULL) || (capacity != 0 && events == NULL) ||
        (mode & ~(HLS_MASTER | HLS_PENDING_URI)) != 0)
        return pack_events(MPD_HLS_INVALID, 0);
    if (length == 0)
        return pack_events(0, (mode & HLS_PENDING_URI) != 0);

    if (start == 0)
        start = (int32_t)(mpd_skip_utf8_bom(source, length) - source);
    if (!mpd_utf8_is_valid(source + start, source + length))
        return pack_events(MPD_HLS_INVALID, 0);

    return scan_events(source, length, start, events, capacity, mode, range_tags);
}
