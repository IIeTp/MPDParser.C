#ifndef MPD_HLS_LIVE_H
#define MPD_HLS_LIVE_H

#include "hls-c/mpd_hls_utf8.h"

enum {
    MPD_HLS_LIVE_MISSING_HISTORY = -4,
    MPD_HLS_LIVE_STALE = -5
};

enum {
    MPD_HLS_LIVE_RANGE_VALID = 1u,
    MPD_HLS_LIVE_HAS_RANGE = 2u,
    MPD_HLS_LIVE_DURATION_VALID = 4u,
    MPD_HLS_LIVE_INDEPENDENT = 8u,
    MPD_HLS_LIVE_GAP = 16u,
    MPD_HLS_LIVE_SUPERSEDED = 32u
};

enum {
    MPD_HLS_LIVE_ENDLIST = 1u,
    MPD_HLS_LIVE_DELTA = 2u,
    MPD_HLS_LIVE_REMOVED_DATE_RANGES = 4u,
    MPD_HLS_LIVE_CAN_BLOCK_RELOAD = 8u,
    MPD_HLS_LIVE_CAN_SKIP_DATE_RANGES = 16u
};

enum {
    MPD_HLS_LIVE_KEY_METHOD,
    MPD_HLS_LIVE_KEY_URI,
    MPD_HLS_LIVE_KEY_FORMAT,
    MPD_HLS_LIVE_KEY_FORMAT_VERSIONS,
    MPD_HLS_LIVE_KEY_ID,
    MPD_HLS_LIVE_KEY_RAW_IV,
    MPD_HLS_LIVE_KEY_INLINE_PAYLOAD,
    MPD_HLS_LIVE_KEY_FIELD_COUNT
};

typedef struct {
    const uint8_t *bytes;
    int32_t length;
} mpd_hls_live_text;

typedef struct {
    mpd_hls_live_text url;
    double duration;
    int64_t sequence;
    int64_t program_date_time; // UTC ticks, -1 if absent.
    mpd_hls_byte_range range;
    int32_t discontinuity;
    int32_t part_index; // -1 for a complete segment.
    int32_t map; // Index in snapshot.maps, -1 if absent.
    int32_t key; // Index in snapshot.keys, -1 if absent.
    uint32_t flags;
    uint32_t declared_bitrate_kbps; // Active EXT-X-BITRATE, zero if absent. Stored for delta replay.
} mpd_hls_live_segment;

// The tag applies to complete segments without EXT-X-BYTERANGE.
static inline uint32_t mpd_hls_segment_bitrate_kbps(const mpd_hls_live_segment *segment)
{
    return (segment->flags & (MPD_HLS_LIVE_RANGE_VALID | MPD_HLS_LIVE_HAS_RANGE)) == MPD_HLS_LIVE_RANGE_VALID
        ? segment->declared_bitrate_kbps : 0;
}

typedef struct {
    mpd_hls_live_text url;
    mpd_hls_byte_range range;
    int32_t key;
    uint32_t flags;
} mpd_hls_live_map;

typedef struct {
    // URI is resolved. Inline payload and raw IV retain their input spelling.
    mpd_hls_live_text fields[MPD_HLS_LIVE_KEY_FIELD_COUNT];
    uint8_t iv[16];
    int32_t has_iv;
} mpd_hls_live_key;

typedef struct {
    mpd_hls_live_text attributes;
    mpd_hls_live_text id;
    mpd_hls_live_text url;
    int64_t last_msn; // Rendition report, -1 if absent.
    int64_t last_part;
    int32_t kind; // MPD_HLS_TAG_*.
} mpd_hls_live_declaration;

typedef struct {
    mpd_hls_live_map *maps;
    int32_t map_capacity;
    mpd_hls_live_key *keys;
    int32_t key_capacity;
    mpd_hls_live_declaration *declarations;
    int32_t declaration_capacity;
    uint8_t *bytes;
    int32_t byte_capacity;
} mpd_hls_live_workspace;

typedef struct {
    int32_t segment_count;
    int32_t part_count;
    const mpd_hls_live_map *maps;
    int32_t map_count;
    const mpd_hls_live_key *keys;
    int32_t key_count;
    const mpd_hls_live_declaration *declarations;
    int32_t declaration_count;
    mpd_hls_live_text playlist_type;
    mpd_hls_live_text removed_date_ranges;
    int64_t media_sequence;
    int64_t skipped_segments;
    int32_t discontinuity_sequence;
    int32_t target_duration; // -1 if absent.
    double duration; // Total duration of complete segments.
    double part_target; // Negative if absent.
    double hold_back;
    double part_hold_back;
    double can_skip_until;
    uint32_t flags;
    int32_t bytes_used;
} mpd_hls_live_snapshot;

typedef struct {
    int32_t segments, parts, maps, keys, declarations;
} mpd_hls_media_capacity;

#endif
