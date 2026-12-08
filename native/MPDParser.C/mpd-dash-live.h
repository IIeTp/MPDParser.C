#ifndef MPD_DASH_LIVE_H
#define MPD_DASH_LIVE_H

#include "mpd-dash-utf8.h"

enum {
    MPD_DASH_LIVE_DYNAMIC = 1u << 0,
    MPD_DASH_LIVE_AVAILABILITY_START = 1u << 1,
    MPD_DASH_LIVE_PUBLISH_TIME = 1u << 2,
    MPD_DASH_LIVE_BUFFER_DEPTH = 1u << 3,
    MPD_DASH_LIVE_UPDATE_PERIOD = 1u << 4,
    MPD_DASH_LIVE_OFFSET = 1u << 5,
    MPD_DASH_LIVE_COMPLETE = 1u << 6,
    MPD_DASH_LIVE_COMPLETE_VALUE = 1u << 7,
    MPD_DASH_LIVE_PRESENTATION_DURATION = 1u << 8
};

enum {
    MPD_DASH_LIVE_EFFECTIVE_OFFSET = 1u << 0,
    MPD_DASH_LIVE_UNTIMED = 1,
    MPD_DASH_SNAPSHOT_REUSED = 1
};

typedef struct {
    int64_t availability_start_utc_ticks;
    int64_t publish_utc_ticks;
    int64_t buffer_depth_ticks;
    int64_t update_period_ticks;
    int64_t availability_time_offset_ticks;
    int64_t presentation_duration_ticks;
    uint32_t flags;
    uint32_t reserved;
} mpd_dash_live_metadata;

typedef struct {
    mpd_dash_document document;
    mpd_dash_live_metadata live;
    const uint8_t *input;
    const mpd_xml_token *tokens;
    const mpd_xml_resolved *names;
    const mpd_dash_track *tracks;
    int32_t input_length;
    int32_t max_items;
    int32_t max_depth;
} mpd_dash_snapshot;

typedef struct {
    const mpd_dash_snapshot *snapshot;
    const int32_t *roles;
    int32_t adaptation, role_count, scratch_capacity;
    uint32_t flags, role_flags;
} mpd_dash_metadata_cache;

// Reuse inherited descriptors for successive tracks. Initialize the cache to
// zero for each snapshot, and keep the saved role prefix readable until reuse.
// Role storage is either the same buffer or a disjoint slice.
int32_t mpd_dash_track_metadata_cached_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    mpd_dash_metadata *result, int32_t *roles, int32_t role_capacity, uint8_t *scratch, int32_t scratch_capacity,
    mpd_dash_metadata_cache *cache);

// Returns the token index of the SCTE-214 supplementalCodecs attribute declared on this
// Representation, 0 when absent, or MPD_DASH_INVALID. Its source span belongs to the snapshot.
int32_t mpd_dash_track_supplemental_codecs_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal);

typedef struct {
    int64_t now_utc_ticks;
    int64_t period_start_ticks;
    int64_t timescale;
    int64_t presentation_time_offset;
    int64_t numbered_start_time;
    int64_t numbered_duration;
    int64_t numbered_count;
    int64_t availability_time_offset_ticks;
    uint32_t flags;
    uint32_t reserved;
} mpd_dash_live_timing;

typedef struct {
    int64_t first;
    int64_t last;
} mpd_dash_live_range;

// UTC values count 100 ns from 0001-01-01; durations and offsets use 100 ns.
// Flags indicate present fields. INT64_MAX denotes +INF and INT64_MIN denotes -INF.
// Malformed optional values are left absent.
int32_t mpd_dash_read_live_metadata_utf8(const mpd_dash_document *document, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, mpd_dash_live_metadata *result);

// A changed MPD is authoritative. An identical input (ignoring a UTF-8 BOM)
// with identical limits reuses the previous view and returns MPD_DASH_SNAPSHOT_REUSED.
// Input and record arrays are borrowed and stay immutable while their view is used.
// For a changed input, keep the previous view's storage separate from the new
// workspace if the previous view must remain available, including on failure.
// The result is assigned only on success and may alias previous.
int32_t mpd_dash_read_snapshot_utf8(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const mpd_dash_snapshot *previous, mpd_dash_snapshot *result);

// Reads a plan-oriented snapshot with shared records for eligible SegmentURL
// runs. The source remains borrowed, and token arrays can contain run markers.
// Use the snapshot with the native track planners. Keep the arrays, source
// and live.reserved immutable. Reuse requires a previous sparse snapshot.
// Ownership, failure and result aliasing follow the ordinary reader.
int32_t mpd_dash_read_sparse_snapshot_utf8(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const mpd_dash_snapshot *previous, mpd_dash_snapshot *result);

// Returns the inclusive one-based availability range. An empty range is {0, 0}.
// Explicit timelines use planned runs with positive counts, in segment order,
// whose end times are nondecreasing. Numbered mode uses run_count=0 and starts
// at numbered_start_time in source units. INT64_MAX may represent an open count.
// MPD_DASH_LIVE_UNTIMED indicates a static MPD or an absent availability epoch.
int32_t mpd_dash_live_window(const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing,
    const mpd_dash_timeline_run *runs, int32_t run_count, mpd_dash_live_range *result);

// Returns 1 for a finite value or INF as described above, 0 for an invalid value.
int32_t mpd_dash_parse_availability_offset_utf8(const uint8_t *source, int32_t length, int64_t *result);

// Returns 1 for a known Period@start or inferred start, 0 when unknown.
int32_t mpd_dash_read_period_start_utf8(const mpd_dash_document *document, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t period, int64_t *result);

#endif
