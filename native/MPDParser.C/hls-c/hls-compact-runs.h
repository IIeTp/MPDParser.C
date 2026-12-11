#ifndef MPD_HLS_COMPACT_RUNS_H
#define MPD_HLS_COMPACT_RUNS_H

#include "../mpd-hls-compact.h"
#include "mpd_hls.h"

#include <stdckdint.h>

typedef struct {
    int64_t sequence;
    mpd_hls_byte_range range;
    int32_t part_index;
} hls_compact_geometry;

static inline bool hls_compact_run_geometry(const mpd_hls_compact_run *run, int32_t distance,
    int32_t parts_per_sequence, int64_t range_step, hls_compact_geometry *geometry)
{
    int32_t step_sequence = distance;
    int32_t step_part = 0;
    if (parts_per_sequence != 0) {
        step_sequence = parts_per_sequence > 0 ? distance / parts_per_sequence : 0;
        step_part = parts_per_sequence > 0 ? distance % parts_per_sequence : distance;
    }
    geometry->part_index = run->part_index;
    geometry->range = run->range;
    if (ckd_add(&geometry->sequence, run->sequence, step_sequence) ||
        (step_part && ckd_add(&geometry->part_index, run->part_index, step_part)))
        return false;
    if (range_step != 0) {
        int64_t delta;
        if (ckd_mul(&delta, range_step, distance) ||
            ckd_add(&geometry->range.start, geometry->range.start, delta) ||
            ckd_add(&geometry->range.end, geometry->range.end, delta))
            return false;
    }
    return true;
}

static inline bool hls_compact_run_row(const mpd_hls_compact_run *run, int32_t ordinal, mpd_hls_live_segment *row)
{
    hls_compact_geometry geometry;
    if (!hls_compact_run_geometry(run, ordinal - run->first, run->parts_per_sequence, run->range_step, &geometry))
        return false;
    *row = (mpd_hls_live_segment){
        .duration = run->duration, .sequence = geometry.sequence, .program_date_time = run->program_date_time,
        .range = geometry.range, .discontinuity = run->discontinuity, .part_index = geometry.part_index,
        .map = run->map, .key = run->key, .flags = run->flags,
        .declared_bitrate_kbps = run->part_index < 0 ? run->bitrate_kbps : 0
    };
    return true;
}

// New rows carry run flags. Projection adds SUPERSEDED from the run's prefix count.
static inline bool hls_compact_metadata_matches(const mpd_hls_compact_run *run, const mpd_hls_live_segment *row)
{
    return run->program_date_time == row->program_date_time && run->discontinuity == row->discontinuity &&
        run->map == row->map && run->key == row->key && run->flags == row->flags &&
        (row->part_index >= 0 || run->bitrate_kbps == row->declared_bitrate_kbps);
}

static inline bool hls_compact_extend_geometry(mpd_hls_compact_run *run, int32_t index, const mpd_hls_live_segment *row)
{
    const int32_t distance = index - run->first;
    if ((uint32_t)run->parts_per_sequence <= 1 && !(row->flags & MPD_HLS_LIVE_HAS_RANGE)) {
        int64_t sequence;
        return row->part_index == run->part_index && !ckd_add(&sequence, run->sequence, distance) &&
            row->sequence == sequence;
    }
    const bool set_period = run->parts_per_sequence == -1 && row->sequence != run->sequence &&
        row->part_index == run->part_index;
    const int32_t period = set_period ? distance : run->parts_per_sequence;
    int64_t range_step = run->range_step;
    if (distance == 1 && ckd_sub(&range_step, row->range.start, run->range.start))
        return false;

    hls_compact_geometry expected;
    if (!hls_compact_run_geometry(run, distance, period, range_step, &expected) || expected.range.start != row->range.start ||
        expected.range.end != row->range.end || expected.sequence != row->sequence || expected.part_index != row->part_index)
        return false;
    if (distance == 1)
        run->range_step = range_step;
    if (set_period)
        run->parts_per_sequence = period;
    return true;
}

static inline bool hls_compact_extend_shape(mpd_hls_compact_run *run, int32_t index, const mpd_hls_live_segment *row)
{
    return hls_compact_metadata_matches(run, row) && hls_compact_extend_geometry(run, index, row);
}

static inline bool hls_compact_extend_run(mpd_hls_compact_run *run, int32_t index, const mpd_hls_live_segment *row)
{
    return hls_duration_bits(run->duration) == hls_duration_bits(row->duration) &&
        hls_compact_extend_shape(run, index, row);
}

static inline mpd_hls_compact_run hls_compact_start_run(const mpd_hls_live_segment *row,
    int32_t index)
{
    return (mpd_hls_compact_run){
        .first = index, .parts_per_sequence = row->part_index < 0 ? 0 : -1,
        .sequence = row->sequence, .program_date_time = row->program_date_time, .duration = row->duration,
        .range = row->range, .discontinuity = row->discontinuity, .part_index = row->part_index,
        .map = row->map, .key = row->key, .flags = row->flags,
        .bitrate_kbps = row->declared_bitrate_kbps
    };
}

#endif
