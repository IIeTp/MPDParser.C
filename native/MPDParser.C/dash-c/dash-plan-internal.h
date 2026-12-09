#ifndef MPD_DASH_PLAN_INTERNAL_H
#define MPD_DASH_PLAN_INTERNAL_H

#include "../mpd-dash-live.h"
#include "../mpd-dash-recipe.h"
#include "dash-xml-view.h"

bool dash_read_short_range_utf8(const uint8_t *input, int32_t length, int64_t *first, int64_t *last);

int32_t dash_plan_sequence_recipe(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_recipe_workspace *recipe, mpd_dash_recipe_plan *result);

enum {
    DASH_PERIOD_START_UNREAD = 2,
    DASH_PERIOD_START_SCRATCH = 128
};

typedef struct {
    int64_t ticks;
    int32_t status;
} dash_period_start;

typedef struct {
    int64_t start, mpd_duration, successor_start;
    int32_t period, scratch_capacity, mpd_duration_status;
    int32_t successor, successor_start_status;
    bool known, over_start_capacity, check_start_capacity, mpd_duration_cached;
} dash_period_scan;

typedef struct {
    int32_t template_element, list, base, first_representation;
} dash_address_sources;

typedef struct {
    int32_t period, adaptation;
    dash_address_sources period_sources, adaptation_sources;
    int32_t period_base, adaptation_base, base_period, default_period_base;
    int32_t property_adaptation, last_segment_number, last_segment_element;
    int32_t inherited_base_parent, inherited_base;
    bool with_base_urls;
} dash_addressing_cache;

enum { dash_shared_base_scope_count = 3 };
typedef struct {
    int64_t alternative, remainder;
    int32_t scope, child;
} dash_base_selection;

// Collect the private AdaptationSet absence flags for a multi-track snapshot.
int32_t dash_catalog_document(dash_xml_view view, int32_t root, int32_t limit, mpd_dash_track *output,
    int32_t capacity, uint32_t *adaptation_absence, bool has_xlink);

int32_t dash_select_base_urls_cached(dash_xml_view view, const int32_t *scopes, int32_t scope_count,
    int64_t alternative, int32_t *output, dash_base_selection cache[dash_shared_base_scope_count]);

// Optional default BaseURL token indices for the Period, AdaptationSet and Representation.
int32_t dash_select_track_addressing(dash_xml_view view, mpd_dash_track track, int32_t *first_base_urls,
    uint32_t adaptation_flags, mpd_dash_addressing *result);
int32_t dash_select_track_addressing_cached(dash_xml_view view, mpd_dash_track track, int32_t *first_base_urls,
    dash_addressing_cache *cache, uint32_t adaptation_flags, mpd_dash_addressing *result);

bool dash_xml_uses_url_parameter_scheme(dash_xml_view view, int32_t descriptor);
bool dash_track_requires_url_parameters(dash_xml_view view, int32_t root, mpd_dash_track track);

// The optional start is populated only when duration inference traverses the period.
int32_t dash_resolve_period_timing(dash_xml_view view, int32_t root, int32_t selected,
    uint8_t *scratch, int32_t scratch_capacity, int32_t *scratch_required, int64_t *ticks,
    dash_period_start *period_start);
int32_t dash_resolve_period_timing_cached(dash_xml_view view, int32_t root, int32_t selected,
    uint8_t *scratch, int32_t scratch_capacity, int32_t *scratch_required, int64_t *ticks,
    dash_period_start *period_start, dash_period_scan *scan);
int32_t dash_read_period_start_cached(const mpd_dash_document *document, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t period, int64_t *result, dash_period_scan *scan);

#endif
