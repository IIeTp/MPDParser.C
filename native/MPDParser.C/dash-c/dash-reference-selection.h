#ifndef MPD_DASH_REFERENCE_SELECTION_INTERNAL_H
#define MPD_DASH_REFERENCE_SELECTION_INTERNAL_H

#include "../mpd-dash-plan.h"

typedef struct {
    uint64_t hash;
    int32_t offset, length;
} dash_url_hash;

typedef struct {
    const uint8_t *text;
    mpd_dash_list_row *rows;
    mpd_dash_plan_segment *segments;
    const mpd_dash_compact_list_workspace *compact;
    uint32_t *hash;
    uint32_t table_mask, index_mask;
    dash_url_hash previous;
    int32_t unique, range_stride;
    uint8_t *ordinals;
} dash_list_selector;

void dash_list_selector_begin(dash_list_selector *selector, const uint8_t *text, mpd_dash_list_row *rows,
    mpd_dash_plan_segment *segments, const mpd_dash_compact_list_workspace *compact,
    uint32_t *hash, int32_t hash_capacity, int32_t limit, int32_t range_stride);
bool dash_list_selector_keep(dash_list_selector *selector, const mpd_dash_list_row *row, uint32_t prefix,
    const uint32_t *packet_hash);

uint32_t dash_list_location_hash(const uint8_t *bytes, const mpd_dash_location *location);

int32_t mpd_select_dash_list_segments(const uint8_t *text, const mpd_dash_list_row *rows, int32_t count,
    int32_t first, int32_t last, uint32_t *table, int32_t table_capacity,
    mpd_dash_plan_segment *segments, int32_t segment_capacity);

#endif
