#ifndef MPD_DASH_LIVE_INTERNAL_H
#define MPD_DASH_LIVE_INTERNAL_H

#include "../mpd-dash-live.h"

enum { DASH_LIVE_FILTER_ACTIVE = 2 };
enum { sparse_snapshot_tag = 1u, timeline_snapshot_tag = 4u, buffered_sparse_tag = 8u };
enum { no_adaptation_property_tag = 16u, no_adaptation_base_tag = 32u,
    adaptation_absence_tags = no_adaptation_property_tag | no_adaptation_base_tag };
enum { required_url_parameters_tag = 64u, snapshot_content_tags = adaptation_absence_tags | required_url_parameters_tag };

typedef struct {
    _BitInt(128) earliest, upper, previous_end;
    int64_t preceding;
    bool unbounded;
} dash_live_filter;

// Shared by the array-based live window and the streaming timeline window.
int32_t dash_prepare_live_filter(const mpd_dash_live_metadata *metadata, const mpd_dash_live_timing *timing,
    dash_live_filter *filter);
// Returns 1 and fills available for a hit, 0 for no hit, or a negative status.
int32_t dash_filter_live_run(dash_live_filter *filter, mpd_dash_timeline_run row, mpd_dash_live_range *available);

#endif
