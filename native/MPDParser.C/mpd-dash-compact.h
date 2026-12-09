#ifndef MPD_DASH_COMPACT_H
#define MPD_DASH_COMPACT_H

#include "mpd-dash-plan.h"

enum { MPD_DASH_COMPACT_UNSUPPORTED = -7 };
enum { MPD_DASH_COMPACT_VARIABLE_URLS = 1u };

typedef struct {
    int64_t time, duration;
    int32_t end; // Exclusive end position in the selected media window.
} mpd_dash_compact_run;

typedef struct {
    int32_t *url_ends;
    int32_t url_end_capacity;
    mpd_dash_compact_run *runs;
    int32_t run_capacity;
} mpd_dash_compact_workspace;

typedef struct {
    mpd_dash_track_plan track;
    mpd_dash_location constant_url;
    int64_t first_number;
    int32_t run_count, media_url_start;
    uint32_t flags;
} mpd_dash_compact_plan;

// SegmentTemplate only. Uses the same URL buffer, separate locations and
// window as the expanded plan. No workspace->segments entries are needed.
// Caller-owned URL ends and timing runs must stay unchanged while reading
// the result. Non-template tracks return MPD_DASH_COMPACT_UNSUPPORTED.
// For a direct call with now_utc_ticks zero and source_runs null, both run
// pointers may use the same allocation with no declared type (such as
// malloc storage) and the same slot capacity. Keep it separate from other
// inputs and outputs. The saved compact runs replace the timeline scratch.
// Batched calls need separate run buffers.
int32_t mpd_dash_plan_compact_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_workspace *compact, mpd_dash_compact_plan *result);

// Reads a zero-based position from a successful plan and its saved output.
int32_t mpd_dash_compact_segment(const mpd_dash_compact_plan *plan, const mpd_dash_compact_workspace *saved,
    int32_t position, mpd_dash_plan_segment *segment);

typedef bool (*mpd_dash_segment_visitor)(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length);

// Visits a SegmentTemplate with S rows in the same window and order as the
// expanded planner. Patterns and tracks without timing rows are unsupported.
// No segment or timing-run arrays are needed. The URL workspace keeps
// base, initialization, index and constant media locations. Variable URLs use
// the output buffer. Keep input, workspace and output spans disjoint.
// Callback rows and URLs last until the callback
// returns. The return value counts callbacks, including a stopping callback.
// On success result->segment_count describes the full selected window. A
// negative status may follow callbacks.
int32_t mpd_dash_visit_template_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *output, int32_t capacity, mpd_dash_segment_visitor visitor, void *context, mpd_dash_track_plan *result);

// Visits a zero-based range in plan order. Returning false stops the visit.
// The return value counts successful callbacks, including the stopping callback.
// A negative result is an error and may follow earlier callbacks.
// The segment is valid during its callback. The URL borrows stored_urls and
// is NULL for an empty URL. Keep the plan and all saved data unchanged.
int32_t mpd_dash_visit_compact_segments_utf8(const mpd_dash_compact_plan *plan,
    const mpd_dash_compact_workspace *saved, const uint8_t *stored_urls, int32_t first, int32_t count,
    mpd_dash_segment_visitor visitor, void *context);

// Visits packed SegmentList rows in order. Supply an independent URL buffer
// of max_url_bytes for rows with both a prefix and a suffix. The callback
// borrows the URL until it returns, and must leave the buffers unchanged.
int32_t mpd_dash_visit_packed_list_segments_utf8(const mpd_dash_packed_list_plan *plan,
    const mpd_dash_plan_segment *segments, int32_t segment_capacity, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context);

// Visits compact list rows, including affix plans, under the same callback
// and buffer contract. Supply a buffer of max_url_bytes for composed or packed URLs.
int32_t mpd_dash_visit_compact_list_segments_utf8(const mpd_dash_compact_list_plan *plan,
    const mpd_dash_compact_list_workspace *saved, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context);

// Visits dictionary list rows with the compact list callback contract.
int32_t mpd_dash_visit_dictionary_list_segments_utf8(const mpd_dash_dictionary_list_plan *plan,
    const mpd_dash_dictionary_list_workspace *saved, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context);

// Visits affine list rows with the same callback lifetime and return convention.
// Supply an independent buffer of max_url_bytes, or NULL to measure only.
int32_t mpd_dash_visit_affine_list_segments_utf8(const mpd_dash_affine_list_plan *plan, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context);

#endif
