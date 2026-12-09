#ifndef MPD_DASH_RECIPE_H
#define MPD_DASH_RECIPE_H

#include "mpd-dash-compact.h"

enum { MPD_DASH_RECIPE_TIMELINE = 1u, MPD_DASH_RECIPE_DURATION_CYCLE = 2u };

typedef struct {
    mpd_dash_compact_run *runs;
    int32_t run_capacity;
    mpd_dash_template_part *parts;
    int32_t part_capacity;
} mpd_dash_recipe_workspace;

typedef struct {
    mpd_dash_track_plan track; // url_bytes is the persisted URL storage.
    mpd_dash_location constant_url;
    int64_t first_number, bandwidth;
    int32_t run_count, source_offset, source_length, representation_offset, representation_length;
    int32_t part_count, max_url_bytes;
    uint32_t flags;
} mpd_dash_recipe_plan;

// Stores timing runs and one immutable resolved SegmentTemplate per track.
// Keeps separate base, initialization, media and index locations in the URL
// workspace. No segment or per-URL arrays are needed. Non-template tracks
// return MPD_DASH_COMPACT_UNSUPPORTED and can use the expanded API.
// Three equal byte spans are enough for workspace->scratch when that buffer
// is separate from the URL, template part and run storage. Each span must
// accommodate an individual resolved URL or decoded attribute.
// Keep the result's runs, parts and URL storage unchanged while using it.
// Pass NULL, zero and NULL for the reuse arguments when starting a new recipe.
// Shares previous_runs only when every run matches. On success with reused_runs
// true, pass that immutable array as the replay workspace's runs. The previous
// array must stay alive and be separate from the writable workspaces. A positive
// previous_run_count requires previous_runs and reused_runs. With no match the
// new runs go to recipe->runs, or the call fails with MPD_DASH_CAPACITY.
// A direct unclocked call with workspace->source_runs null and no previous
// runs may give workspace->runs and recipe->runs the same allocation with no
// declared type (for example, from malloc) and the same slot capacity. Keep it
// disjoint from all other inputs and outputs. A successful call replaces its
// timeline scratch with the recipe runs, which must stay alive and immutable
// through recipe use. Use separate buffers for batched requests.
// For an unclocked file-projected duration cycle, set both run capacities to
// zero to store timing in the URL workspace. Such a plan has
// MPD_DASH_RECIPE_DURATION_CYCLE and zero run_count. A CAPACITY result permits
// retrying with the regular scratch and recipe arrays.
int32_t mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_recipe_workspace *recipe, const mpd_dash_compact_run *previous_runs,
    int32_t previous_run_count, bool *reused_runs, mpd_dash_recipe_plan *result);

enum { MPD_DASH_PLAN_EXPANDED, MPD_DASH_PLAN_COMPACT, MPD_DASH_PLAN_RECIPE };

typedef struct {
    int32_t ordinal, mode;
    const mpd_dash_plan_options *options;
    const mpd_dash_plan_workspace *workspace;
    const mpd_dash_list_plan_workspace *list;
    const mpd_dash_compact_workspace *compact;
    const mpd_dash_recipe_workspace *recipe;
    const mpd_dash_compact_run *previous_runs;
    int32_t previous_run_count;
    bool *reused_runs;
    mpd_dash_track_plan *expanded_result;
    mpd_dash_compact_plan *compact_result;
    mpd_dash_recipe_plan *recipe_result;
} mpd_dash_track_plan_request;

// Plans tracks from one immutable snapshot in request order. Each request uses
// the corresponding single-track output and workspace. An explicit source_runs
// keeps that request's two-array contract. Otherwise runs and run_capacity
// replace workspace->runs and workspace->run_capacity for the duration of the
// call. The shared run scratch must be disjoint from all other inputs and
// outputs and can be released immediately. No result references it.
// Returns zero on success or the first negative status. completed receives the
// number of successful requests, whose individual output storage must stay
// alive while their results are used. URL, segment, compact and recipe storage
// follow the same ownership rules as the single-track APIs.
int32_t mpd_dash_plan_snapshot_tracks_utf8(const mpd_dash_snapshot *snapshot,
    const mpd_dash_track_plan_request *requests, int32_t request_count,
    mpd_dash_timeline_run *runs, int32_t run_capacity, int32_t *completed);

// Writes a zero-based media URL, returning its UTF-8 byte length or a negative
// status. A null output with zero capacity measures only. max_url_bytes is an
// upper bound for a reusable buffer. The output must not overlap plan storage
// and may be partially written on error. Optional segment describes the URL
// in the output (offset zero) and the segment's original number and timing.
int32_t mpd_dash_recipe_segment_utf8(const mpd_dash_recipe_plan *plan, const mpd_dash_recipe_workspace *saved,
    const uint8_t *stored_urls, int32_t position, uint8_t *output, int32_t capacity, mpd_dash_plan_segment *segment);

// Visits a zero-based recipe range with the same return convention as the compact
// visitor. A NULL output with capacity zero measures each URL. Each callback's
// segment and URL are valid during that callback. The visitor must leave the
// plan and all buffers unchanged. Supply optional scratch for a bound template.
// Output and scratch must be disjoint from each other and the plan's storage.
int32_t mpd_dash_visit_recipe_segments_utf8(const mpd_dash_recipe_plan *plan,
    const mpd_dash_recipe_workspace *saved, const uint8_t *stored_urls, int32_t first, int32_t count,
    uint8_t *output, int32_t capacity, uint8_t *scratch, int32_t scratch_capacity,
    mpd_dash_segment_visitor visitor, void *context);

#endif
