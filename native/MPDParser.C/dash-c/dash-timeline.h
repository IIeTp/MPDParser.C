#ifndef MPD_DASH_TIMELINE_INTERNAL_H
#define MPD_DASH_TIMELINE_INTERNAL_H

#include "dash-xml-view.h"
#include "../mpd-dash-live.h"

// The active run prefix is written in order. Source and runs may be the same.
int32_t mpd_plan_dash_timeline_dense(const mpd_dash_timeline_run *source, int32_t *run_count,
    int64_t period_last_start, int32_t budget, mpd_dash_timeline_run *runs);

typedef struct {
    int32_t declarations, segments, run_count, leading_skip;
} dash_timeline_window;

typedef struct {
    int32_t token, sparse_remaining, copies, prefix_bytes;
    int64_t repeated_duration;
    const uint8_t *row, *end, *prefix;
} dash_timeline_cursor;

enum { dash_timeline_checkpoint_capacity = 8 };

typedef struct {
    dash_timeline_cursor cursor;
    mpd_dash_timeline_run row;
    _BitInt(128) previous_end;
    int64_t next_time;
    int32_t declarations, preceding;
    bool next_valid;
} dash_timeline_checkpoint;

typedef struct {
    dash_timeline_checkpoint checkpoints[dash_timeline_checkpoint_capacity];
    int64_t bound, next_checkpoint;
    int32_t timeline, count, stride, validated_declarations, bound_dependent_at;
    bool live, validated;
} dash_timeline_index;

// Counts runs intersecting the requested window, writing up to capacity.
// The first retained run includes leading_skip earlier segments. All declarations are checked.
int32_t mpd_plan_dash_timeline_window(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs, int32_t capacity,
    dash_timeline_window *window, bool certified_sparse, dash_timeline_index *index, bool projected);

int32_t mpd_plan_dash_live_timeline_window(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs, int32_t capacity,
    const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing, bool certified_sparse,
    dash_timeline_window *window,
    mpd_dash_live_range *available, dash_timeline_index *index);

#endif
