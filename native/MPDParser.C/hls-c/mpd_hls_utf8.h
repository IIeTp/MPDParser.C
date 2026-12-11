#ifndef MPD_HLS_UTF8_H
#define MPD_HLS_UTF8_H

#include <stdint.h>

// All text offsets, lengths and capacities in this API count bytes. Input and
// fixed records belong to the caller. Outputs borrow slices of the input and
// retain no pointer after a call; preserve the input while using the slices.
enum {
    MPD_HLS_INVALID = -1,
    MPD_HLS_CAPACITY = -2,
    MPD_HLS_MEDIA_UNSUPPORTED = -3
};

enum {
    MPD_HLS_SCAN_MASTER = 1,
    MPD_HLS_SCAN_PENDING_URI = 2,
    MPD_HLS_CLASSIFY_HEADER = 1,
    MPD_HLS_CLASSIFY_MASTER = 2
};

enum {
    MPD_HLS_EVENT_OTHER, MPD_HLS_EVENT_MEDIA_URI, MPD_HLS_EVENT_STRAY_URI,
    MPD_HLS_EVENT_MASTER_URI, MPD_HLS_EVENT_EXTINF, MPD_HLS_EVENT_BYTERANGE,
    MPD_HLS_EVENT_MAP, MPD_HLS_EVENT_KEY, MPD_HLS_EVENT_PROGRAM_DATE_TIME,
    MPD_HLS_EVENT_MEDIA_SEQUENCE, MPD_HLS_EVENT_DISCONTINUITY_SEQUENCE,
    MPD_HLS_EVENT_PLAYLIST_TYPE, MPD_HLS_EVENT_TARGETDURATION,
    MPD_HLS_EVENT_ENDLIST, MPD_HLS_EVENT_DISCONTINUITY, MPD_HLS_EVENT_DEFINE,
    MPD_HLS_EVENT_STREAM_INF, MPD_HLS_EVENT_I_FRAME_STREAM_INF,
    MPD_HLS_EVENT_MEDIA, MPD_HLS_EVENT_SESSION_KEY, MPD_HLS_EVENT_BITRATE
};

enum {
    MPD_HLS_TAG_NONE, MPD_HLS_TAG_START, MPD_HLS_TAG_SESSION_DATA,
    MPD_HLS_TAG_DATE_RANGE, MPD_HLS_TAG_SERVER_CONTROL,
    MPD_HLS_TAG_PART_INFORMATION, MPD_HLS_TAG_PRELOAD_HINT,
    MPD_HLS_TAG_RENDITION_REPORT, MPD_HLS_TAG_PART, MPD_HLS_TAG_SKIP
};

enum {
    MPD_HLS_VARIANT_CODECS, MPD_HLS_VARIANT_AUDIO, MPD_HLS_VARIANT_VIDEO,
    MPD_HLS_VARIANT_NAME, MPD_HLS_VARIANT_SUBTITLES, MPD_HLS_VARIANT_VIDEO_RANGE,
    MPD_HLS_VARIANT_BANDWIDTH, MPD_HLS_VARIANT_AVERAGE_BANDWIDTH,
    MPD_HLS_VARIANT_RESOLUTION, MPD_HLS_VARIANT_FRAME_RATE
};

enum {
    MPD_HLS_RENDITION_TYPE, MPD_HLS_RENDITION_GROUP_ID, MPD_HLS_RENDITION_NAME,
    MPD_HLS_RENDITION_URI, MPD_HLS_RENDITION_LANGUAGE, MPD_HLS_RENDITION_CHANNELS,
    MPD_HLS_RENDITION_CHARACTERISTICS, MPD_HLS_RENDITION_DEFAULT,
    MPD_HLS_RENDITION_AUTOSELECT, MPD_HLS_RENDITION_FORCED
};

enum {
    MPD_HLS_RENDITION_OTHER, MPD_HLS_RENDITION_VIDEO, MPD_HLS_RENDITION_AUDIO,
    MPD_HLS_RENDITION_SUBTITLES
};

enum {
    MPD_HLS_MASTER_BANDWIDTH = 1,
    MPD_HLS_MASTER_AVERAGE_BANDWIDTH = 2,
    MPD_HLS_MASTER_RESOLUTION = 4,
    MPD_HLS_MASTER_FRAME_RATE = 8,
    MPD_HLS_MASTER_DEFAULT = 16,
    MPD_HLS_MASTER_AUTOSELECT = 32,
    MPD_HLS_MASTER_FORCED = 64,
    MPD_HLS_MASTER_UNICODE_RENDITION = 128
};

// Native HLS projections use fixed-width records and byte slices.
typedef struct {
    int32_t start;
    int32_t length;
} mpd_hls_line;

typedef struct {
    int32_t kind;
    int32_t line_start;
    int32_t line_length;
    int32_t value_start;
    int32_t value_length;
} mpd_hls_event;

typedef struct {
    int32_t key_start;
    int32_t key_length;
    int32_t value_start;
    int32_t value_length;
} mpd_hls_attribute;

typedef struct {
    int64_t start;
    int64_t end;
} mpd_hls_byte_range;

typedef struct {
    double frame_rate;
    int32_t bandwidth;
    int32_t average_bandwidth;
    int32_t width;
    int32_t height;
    int32_t flags;
    int32_t rendition_type;
    mpd_hls_line fields[10];
} hls_master_fields;

typedef struct {
    double duration;
    int64_t skipped;
    int32_t attributes_start;
    int32_t flags;
    mpd_hls_line uri;
    mpd_hls_line raw_duration;
    mpd_hls_line byte_range;
    mpd_hls_line raw_skipped;
    mpd_hls_line removed_ranges;
} hls_snapshot_tag;

typedef struct {
    mpd_hls_line video;
    mpd_hls_line audio;
    mpd_hls_line subtitle;
    int32_t dynamic_range;
} hls_codec_result;

typedef struct {
    int32_t kind;
    int32_t start;
    int32_t length;
} variable_token;

typedef struct {
    const uint8_t *value;
    int32_t start;
    int32_t length;
    int32_t value_length;
} variable_edit_utf8;

// Projection input and output share the slot. The caller only consumes the
// converted rows when the entire call succeeds.
typedef struct {
    union {
        double seconds;
        int64_t duration;
    } time;
    int64_t position;
} hls_projection_row;

// The low 32 bits are an int32_t count or status. The high 32 bits contain
// (fragment capacity << 1) | pending URI. The optional range count is an upper
// bound for compact media. Start=0 accepts an optional BOM and validates UTF-8.
uint64_t mpd_scan_hls_events_utf8(const uint8_t *source, int32_t length, int32_t start,
                                  mpd_hls_event *events, int32_t capacity, int32_t mode, int32_t *range_tags);
int32_t mpd_classify_hls_playlist_utf8(const uint8_t *source, int32_t length, int32_t flags);
int32_t mpd_scan_hls_lines_from_utf8(const uint8_t *source, int32_t length, mpd_hls_line *output,
                                     int32_t capacity, int32_t start);

int32_t mpd_hls_validate_typed_declarations_utf8(const uint8_t *source, int32_t length,
                                                  int32_t declaration_limit, int32_t media_limit);

// Snapshot input is the full line. Snapshots report fields relative to attributes_start.
int32_t mpd_read_hls_snapshot_tag_utf8(const uint8_t *line, int32_t length, int32_t is_media,
                                      hls_snapshot_tag *output);
int32_t mpd_parse_hls_attributes_utf8(const uint8_t *source, int32_t length,
                                      mpd_hls_attribute *output, int32_t capacity);
int32_t mpd_parse_hls_byte_range_utf8(const uint8_t *source, int32_t length, int64_t implicit_offset,
                                      mpd_hls_byte_range *output);
int32_t mpd_hls_has_map_byterange_utf8(const uint8_t *source, int32_t length);

// Key metadata preserves the seven slices for METHOD, URI, KEYFORMAT,
// KEYFORMATVERSIONS, KEYID, IV and the inline payload. IV has sixteen bytes.
int32_t mpd_hls_read_key_fields_utf8(const uint8_t *source, int32_t length,
                                     mpd_hls_line *fields, int32_t capacity, uint8_t *iv);
int32_t mpd_hls_decode_inline_key_utf8(const uint8_t *source, int32_t length, uint8_t *output, int32_t capacity);
int32_t mpd_hls_normalize_key_id_utf8(const uint8_t *source, int32_t length, uint8_t *output, int32_t capacity);
int32_t mpd_hls_program_date_time_utf8(const uint8_t *source, int32_t length, int64_t *utc_ticks);
int32_t mpd_project_hls_codecs_utf8(const uint8_t *source, int32_t length, uint8_t *normalized,
                                    int32_t capacity, hls_codec_result *result);

int32_t mpd_scan_hls_variable_lines_utf8(const uint8_t *source, int32_t length,
                                         mpd_hls_line *output, int32_t capacity);
// Four output slices for NAME, VALUE, IMPORT and QUERYPARAM. A negative start
// means absent, and a return value of two signals an unrecognized required field.
int32_t mpd_parse_hls_define_utf8(const uint8_t *source, int32_t length, mpd_hls_line *fields);
int32_t mpd_hls_plan_variable_tokens_utf8(const uint8_t *source, int32_t length, const mpd_hls_line *lines,
                                          int32_t line_count, variable_token *tokens, int32_t capacity);
int32_t mpd_hls_expand_variable_edits_utf8(const uint8_t *source, int32_t length, const variable_edit_utf8 *edits,
                                           int32_t edit_count, int64_t byte_limit, uint8_t *destination,
                                           int32_t capacity);
int32_t mpd_hls_validate_variable_utf8(const uint8_t *name, int32_t name_length,
                                       const uint8_t *value, int32_t value_length);
int32_t mpd_hls_find_query_variable_utf8(const uint8_t *url, int32_t url_length,
                                         const uint8_t *name, int32_t name_length, mpd_hls_line *raw_value);
int32_t mpd_hls_decode_query_value_utf8(const uint8_t *input, int32_t length, uint8_t *output, int32_t capacity);

int32_t mpd_hls_project_timeline(hls_projection_row *rows, int32_t count, int32_t first,
                                 int32_t last, int32_t initialize, int32_t max_references);

#endif
