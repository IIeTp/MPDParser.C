#ifndef MPD_DASH_TIMELINE_INTERNAL_H
#define MPD_DASH_TIMELINE_INTERNAL_H

#include "dash-xml-view.h"
#include "dash-file.h"
#include "../mpd-dash-plan.h"

// The active run prefix is written in order. Source and runs may be the same.
int32_t mpd_plan_dash_timeline_dense(const mpd_dash_timeline_run *source, int32_t *run_count,
    int64_t period_last_start, int32_t budget, mpd_dash_timeline_run *runs);

typedef struct {
    int32_t declarations, segments, run_count, leading_skip;
} dash_timeline_window;

typedef struct {
    uint64_t durations;
    int32_t period, count;
} dash_duration_cycle;

// Reads a timeline which starts with a projected cycle and continues with the
// same implicit duration sequence through its remaining declarations.
bool dash_read_projected_duration_cycle(dash_xml_view xml, int32_t timeline, dash_duration_cycle *result);

typedef struct {
    int32_t token, sparse_remaining, copies, prefix_bytes;
    int64_t repeated_duration, repeated_time;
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

typedef int32_t (*dash_timing_run_visitor)(void *context, const mpd_dash_timeline_run *run,
    int32_t position, int32_t leading);

// The visitor receives the first selected one-based position in the run.
// Returns positive to continue, zero to stop or a negative status.
int32_t dash_visit_timeline_runs(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, dash_timeline_window *selection,
    bool certified_sparse, bool projected, const mpd_dash_live_metadata *metadata,
    const mpd_dash_live_timing *timing, mpd_dash_live_range *available,
    dash_source_timing_reader *source, dash_timing_run_visitor visitor, void *context);

// Writes timing into locations already selected and validated by the ordered list planner.
int32_t dash_write_ordered_list_timeline(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t count, int32_t max_declarations, mpd_dash_plan_segment *segments,
    bool certified_sparse, bool projected);

static inline int32_t dash_write_ordered_timing_run(mpd_dash_plan_segment *segments, int32_t count,
    int32_t written, mpd_dash_timeline_run run, int32_t leading)
{
    const int64_t length = run.count - leading;
    if (run.duration <= 0 || length <= 0 || length > count - written)
        return MPD_DASH_INVALID;

    const _BitInt(128) first = run.time + (_BitInt(128))leading * run.duration;
    if (first + (_BitInt(128))(length - 1) * run.duration > INT64_MAX)
        return MPD_DASH_ITEM_LIMIT;
    int64_t time = (int64_t)first;
    const int32_t end = written + (int32_t)length;
    for (;;) {
        segments[written].time = time;
        segments[written].duration = run.duration;
        if (++written == end)
            return end;
        time += run.duration;
    }
}

int32_t mpd_plan_dash_live_timeline_window(dash_xml_view xml, int32_t timeline, int64_t period_last_start,
    int32_t skip, int32_t budget, int32_t max_declarations, mpd_dash_timeline_run *runs, int32_t capacity,
    const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing, bool certified_sparse,
    dash_timeline_window *window,
    mpd_dash_live_range *available, dash_timeline_index *index);

#endif
