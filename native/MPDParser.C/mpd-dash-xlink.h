#ifndef MPD_DASH_XLINK_H
#define MPD_DASH_XLINK_H

#include "mpd-dash-live.h"

typedef struct {
    int32_t element, kind, href, actuate;
} mpd_dash_xlink;

// Finds the first unresolved XLink at or after first_token. Pass zero for
// the first search and element + 1 to continue. href and actuate index the
// borrowed XML tokens, with spans in snapshot->document.source. actuate is -1
// when absent. Foreign elements have kind MPD_DASH_OTHER. Returns 1 for a
// match, 0 at the end or a negative status.
int32_t mpd_dash_next_xlink_utf8(const mpd_dash_snapshot *snapshot, int32_t first_token,
    mpd_dash_xlink *result);

// Replaces a direct MPD Period with one caller-supplied DASH Period document.
// The snapshot must retain the original uncleaned in-memory input. The caller owns
// dereferencing and can read the result through the usual snapshot API.
// The output retains the fragment element's default namespace and keeps all
// original bytes outside the placeholder.
// Pass NULL and capacity zero to query the required bytes. There is no trailing
// NUL. The scratch token, name, nesting and scope arrays must be disjoint
// from one another and the other inputs and output. The output must be disjoint
// from both input byte ranges.
int32_t mpd_dash_replace_period_xlink_utf8(const mpd_dash_snapshot *snapshot, int32_t period,
    const uint8_t *fragment, int32_t fragment_length, const mpd_dash_workspace *scratch,
    uint8_t *output, int32_t capacity);

#endif
