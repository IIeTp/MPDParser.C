#ifndef MPD_DASH_SEQUENCE_H
#define MPD_DASH_SEQUENCE_H

#include "mpd-dash-recipe.h"

enum {
    MPD_DASH_SEQUENCE_DECLARED_ONLY = 1u,
    MPD_DASH_SEQUENCE_CLOCK_FILTERED = 2u,
    MPD_DASH_SEQUENCE_MAY_BE_INCOMPLETE = 4u,
    MPD_DASH_SEQUENCE_HAS_EVENT = 1u,
    MPD_DASH_SEQUENCE_EVENT = 2u,
    MPD_DASH_SEQUENCE_HAS_ALIGNMENT = 4u,
    MPD_DASH_SEQUENCE_HAS_CADENCE = 8u,
    MPD_DASH_SEQUENCE_HAS_SAP_TYPE = 16u,
    MPD_DASH_SEQUENCE_REPRESENTATION_PROPERTY = 32u
};

typedef struct {
    mpd_dash_plan_options plan;
    int32_t max_parts;
} mpd_dash_sequence_options;

typedef struct {
    mpd_dash_recipe_workspace parents;
    uint8_t *url;
    int32_t url_capacity;
} mpd_dash_sequence_workspace;

typedef struct {
    uint32_t sap_type, cadence, flags;
    int32_t alignment_offset, alignment_length; // Raw attribute span in snapshot.document.source.
} mpd_dash_sequence_property;

typedef struct {
    int64_t sequence_number, sequence_time, sequence_duration;
    int64_t time, duration; // Nominal part time and duration in track.timescale units.
    uint32_t subnumber, part_count;
} mpd_dash_sequence_part;

typedef struct {
    bool (*property)(void *context, const mpd_dash_sequence_property *property);
    bool (*part)(void *context, const mpd_dash_sequence_part *part, const uint8_t *url, int32_t length);
} mpd_dash_sequence_callbacks;

typedef struct {
    // segment_count counts parents with at least one selected part. Locations
    // refer to the plan workspace's URL storage.
    mpd_dash_track_plan track;
    int32_t parts, properties;
    uint32_t flags;
} mpd_dash_sequence_plan;

// Visits declared hierarchical SegmentTemplate parts with finite S repeats.
// First and last select one-based declared parent positions (zero uses the
// default). With now_utc_ticks zero, enumerate declarations without filtering.
// Otherwise use the MPD's nominal part start and expiry boundaries, both
// inclusive. Dynamic MPDs need an availability epoch and a known Period start.
// MAY_BE_INCOMPLETE means that an adjusted start permits requesting the part
// while the MPD makes no promise that its whole body is already available.
// Exact media timestamps and server availability are outside the MPD plan.
// Clock metadata follows the planner's 100 ns units. A finite ATO that falls
// between these units is unsupported.
// Unknown clock anchors and unsupported declarations return
// MPD_DASH_UNSUPPORTED_DECLARATION. max_references limits the requested parents;
// max_parts limits eligible parts before callbacks.
// Keep input and workspaces disjoint. A NULL URL buffer with zero capacity
// requests lengths only. AdaptationSet and Representation properties precede
// parts. The Representation flag records each property's source scope.
// Callbacks may stop iteration by returning false. They must leave all input
// and storage unchanged.
// Callback records and URLs are borrowed until the callback returns.
// Success returns zero and counts callbacks invoked, including a stopping one.
// The property visitor is optional. On failure result remains unchanged.
// Scratch may contain an intermediate result and a prefix may have been visited.
int32_t mpd_dash_visit_sequence_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_sequence_options *options, const mpd_dash_plan_workspace *plan_work,
    const mpd_dash_sequence_workspace *workspace, const mpd_dash_sequence_callbacks *callbacks,
    void *context, mpd_dash_sequence_plan *result);

#endif
