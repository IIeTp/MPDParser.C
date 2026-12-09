#ifndef MPD_DASH_PLAN_H
#define MPD_DASH_PLAN_H

#include "mpd-dash-live.h"

enum { MPD_DASH_ADDRESS_SINGLE, MPD_DASH_ADDRESS_TEMPLATE, MPD_DASH_ADDRESS_LIST, MPD_DASH_ADDRESS_BASE };
enum { MPD_DASH_LOCATION_RANGE = 1u, MPD_DASH_LOCATION_PER_SEGMENT_INDEX = 2u };

typedef struct {
    int32_t offset, length;
    int64_t first_byte, last_byte; // Inclusive when MPD_DASH_LOCATION_RANGE is set.
    uint32_t flags, reserved;
} mpd_dash_location;

typedef struct {
    mpd_dash_location resource;
    int64_t number, time, duration; // Time and duration are in plan.timescale units.
} mpd_dash_plan_segment;

typedef struct {
    const uint8_t *effective_url;
    int32_t effective_url_length;
    int32_t first, last; // One-based media positions. Zero selects the default endpoint.
    int64_t alternative; // BaseURL alternative in mixed-radix scope order.
    int32_t max_references, max_declarations;
    int64_t now_utc_ticks; // Supply UTC ticks since 0001-01-01 for DASH live availability, or zero.
} mpd_dash_plan_options;

typedef struct {
    mpd_dash_plan_segment *segments;
    int32_t segment_capacity;
    uint8_t *urls;
    int32_t url_capacity;
    uint8_t *scratch; // Five equal byte spans for expanded and compact plans. See the recipe API for scratch reuse.
    int32_t scratch_capacity;
    mpd_dash_template_part *parts;
    int32_t part_capacity;
    // A null source_runs streams an unclocked timeline or a live timeline with
    // clock metadata into runs and only needs space for intersecting runs.
    // An explicit source_runs needs space for every declaration. Direct plans
    // may use the same array for both pointers when raw rows can be overwritten.
    mpd_dash_timeline_run *source_runs, *runs;
    int32_t run_capacity; // Number of entries in each supplied timeline array.
} mpd_dash_plan_workspace;

typedef struct {
    // Decoded URL offsets and ranges. A negative start means no range.
    // Null with zero capacity reuses the output segment array for provisional
    // media rows. In that mode segment_capacity must cover rows before dedup/slicing.
    mpd_dash_list_row *references;
    int32_t reference_capacity;
    uint32_t *hash;
    int32_t hash_capacity; // Power of two, at least twice the smaller of media row count and last position.
} mpd_dash_list_plan_workspace;


typedef struct {
    mpd_dash_location base_url, media, initialization, index;
    int64_t timescale, presentation_time_offset;
    int32_t kind, segment_count, url_bytes;
} mpd_dash_track_plan;

// Produces ready UTF-8 URLs, one initialization and index resource, and a
// selected media window. SegmentBase exposes the index resource or range.
// Obtaining indexed media rows requires reading that index. Locations refer
// into the URL workspace. Use the snapshot returned by
// mpd_dash_read_snapshot_utf8. Supply list scratch for SegmentList tracks
// with media rows. A number- or time-dependent SegmentTemplate index sets
// MPD_DASH_LOCATION_PER_SEGMENT_INDEX with an empty singleton location.
// Track plans that require the unsupported DASH urlparam:2014 media scheme
// return MPD_DASH_UNSUPPORTED_DECLARATION. The snapshot still exposes the track.
int32_t mpd_dash_plan_snapshot_track_with_list_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_list_plan_workspace *list, mpd_dash_track_plan *result);

// Selects one-based SegmentURL positions in declaration order. Repeated URLs and
// ranges remain separate media rows, even when they match Initialization. Empty
// media attributes use the resolved BaseURL. Timing is in media ticks. A
// declared duration starts at the presentation time offset and advances by
// media position. A SegmentTimeline uses its source times. To write timing
// directly to the selected rows, set workspace->runs to NULL and run_capacity
// to zero. On error, direct timing may have written a prefix in the caller's
// segment buffer. A supplied run workspace retains its capacity checks.
// Rows without declared timing have duration zero. Initialization
// is separate and inherits from the nearest SegmentList ancestor.
// This function performs no live-window filtering. Other addressing modes
// return MPD_DASH_COMPACT_UNSUPPORTED. No list hash scratch is required.
int32_t mpd_dash_plan_ordered_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace, mpd_dash_track_plan *result);

typedef struct mpd_sidx_entry mpd_sidx_entry;

// Resolves a same-resource SegmentBase index using caller-supplied bytes and an
// absolute offset in that resource. The bytes must cover any declared index
// range. A distinct index URL or a hierarchical SIDX is unsupported. Returns
// MPD_INDEX_* from media-c/mpd_media.h, which also defines the entry workspace.
// Only first, last, max_references and max_declarations are read from options.
// first and last select inclusive media positions. Entries must have space for
// the prefix through last, or the whole index for last == 0. The input ranges,
// scratch entries, segments and result must be disjoint; result may equal base.
// The result borrows base->url_bytes bytes in stored_urls. Keep them alive and
// unchanged. Time and PTO use a common exact timescale. On failure, only the
// scratch entries may have changed.
int32_t mpd_dash_complete_segment_base_sidx_utf8(const mpd_dash_track_plan *base, const uint8_t *stored_urls,
    const uint8_t *input, int32_t length, int64_t file_offset, const mpd_dash_plan_options *options,
    mpd_sidx_entry *entries, int32_t entry_capacity, mpd_dash_plan_segment *segments, int32_t segment_capacity,
    mpd_dash_track_plan *result);

enum { MPD_DASH_AUX_INDEX, MPD_DASH_AUX_BITSTREAM_SWITCHING };

// Resolves one SegmentTemplate index or switching URL, or one SegmentList row
// index, without materializing media. Supply the selected media number and time
// for variable templates. For a list, first selects the declared one-based row
// (zero selects row one). The returned location refers into workspace->urls.
// All-zero location means absent. A declared range 0-0 sets the range flag.
// SegmentBase indexes remain available through the normal track plan.
int32_t mpd_dash_read_auxiliary_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace, int32_t kind,
    const mpd_dash_segment_values *timing, mpd_dash_location *location);

typedef struct {
    mpd_dash_track_plan track;
    mpd_dash_location prefix;
    int32_t max_url_bytes;
} mpd_dash_packed_list_plan;

// Plans a SegmentList with caller-owned rows and URL bytes. Media locations
// store a suffix and use reserved for the length borrowed from prefix.
// Track-level locations remain contiguous. No result references the snapshot
// or scratch. Rows and hash have the same requirements as an in-place list;
// each of the five scratch spans also accommodates a complete resolved URL.
// Returns MPD_DASH_COMPACT_UNSUPPORTED for other addressing modes.
int32_t mpd_dash_plan_packed_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint32_t *hash, int32_t hash_capacity, mpd_dash_packed_list_plan *result);

// Returns the complete URL length, or copies it into an independent buffer
// when output is nonnull. stored_urls owns track.url_bytes readable bytes.
int32_t mpd_dash_write_packed_list_url_utf8(const mpd_dash_packed_list_plan *plan, const uint8_t *stored_urls,
    const mpd_dash_location *location, uint8_t *output, int32_t capacity);

typedef struct {
    int32_t offset, length;
    uint32_t prefix_bytes; // Prefix bytes in compact plans, opaque URL layout in affix plans.
} mpd_dash_list_url;

typedef struct {
    int64_t first, last;
} mpd_dash_list_range;

typedef struct {
    mpd_dash_list_url *rows;
    mpd_dash_list_range *ranges; // Optional. When present it has row_capacity entries.
    int32_t row_capacity;
} mpd_dash_compact_list_workspace;

typedef struct {
    mpd_dash_packed_list_plan packed;
    int32_t first_number;
} mpd_dash_compact_list_plan;

// A dictionary list stores one byte per selected URL ordinal and one record per
// distinct packed URL. The ordinal and range capacities cover provisional rows.
// A dictionary can hold up to 256 records. The ranges array is optional and its
// elements use the range stride selected for the plan.
typedef struct {
    uint8_t *ordinals;
    mpd_dash_list_url *urls;
    mpd_dash_list_range *ranges;
    int32_t row_capacity, url_capacity;
} mpd_dash_dictionary_list_workspace;

typedef struct {
    mpd_dash_compact_list_plan list;
    int32_t url_count;
} mpd_dash_dictionary_list_plan;

static_assert(offsetof(mpd_dash_dictionary_list_workspace, row_capacity) == 3 * sizeof(void *),
    "DASH dictionary workspace ABI");
static_assert(offsetof(mpd_dash_dictionary_list_plan, url_count) == sizeof(mpd_dash_compact_list_plan),
    "DASH dictionary plan ABI");


// Uses the same URL storage as the packed list and writes compact rows instead
// of workspace->segments. The row capacity covers the in-place provisional rows.
// A null ranges array is sufficient for range-free rows. An accepted byte range
// in the provisional rows requires a ranges array, or the plan returns CAPACITY.
int32_t mpd_dash_plan_compact_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity,
    mpd_dash_compact_list_plan *result);

// Compact rows that can also share the anchor URL's suffix. Use the same
// compact row accessors and packed URL writer to reconstruct complete URLs.
int32_t mpd_dash_plan_affix_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity,
    mpd_dash_compact_list_plan *result);

enum { MPD_DASH_RANGE_STORAGE_UNSUPPORTED = -8 };

// Uses the compact row workspace with 8-, 12- or 16-byte range records.
// If supplied, ranges points to aligned storage for row_capacity * range_stride
// bytes. Store the result and workspaces together and use the read functions
// for all layouts. The 8-byte layout holds a uint32 start and inclusive
// length minus one. The 12-byte layout holds a 64-bit start. Both reserve
// UINT32_MAX as the absent length. Retry a wider layout on
// MPD_DASH_RANGE_STORAGE_UNSUPPORTED.
int32_t mpd_dash_plan_compact_ranges_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, int32_t range_stride,
    bool share_suffix, mpd_dash_compact_list_plan *result);

// Projects one row. Its location uses the packed URL arena and can be passed
// to mpd_dash_write_packed_list_url_utf8 with plan->packed.
int32_t mpd_dash_compact_list_segment(const mpd_dash_compact_list_plan *plan,
    const mpd_dash_compact_list_workspace *saved, int32_t position, mpd_dash_plan_segment *segment);

int32_t mpd_dash_dictionary_list_segment(const mpd_dash_dictionary_list_plan *plan,
    const mpd_dash_dictionary_list_workspace *saved, int32_t position, mpd_dash_plan_segment *segment);

typedef struct {
    mpd_dash_track_plan track;
    int32_t first_number, recipe_offset, recipe_bytes, max_url_bytes;
} mpd_dash_affine_list_plan;

// Proves exact decimal progressions in the normalized URLs of a SegmentList.
// The URL arena owns the recipe, base and initialization. Segment, range and
// hash arrays are unnecessary. MPD_DASH_COMPACT_UNSUPPORTED permits a retry
// with the same snapshot and the ordinary compact list planner.
int32_t mpd_dash_plan_affine_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace, mpd_dash_affine_list_plan *result);

// Returns the URL length. NULL output with capacity zero measures only.
int32_t mpd_dash_affine_list_segment_utf8(const mpd_dash_affine_list_plan *plan, const uint8_t *stored_urls,
    int32_t position, uint8_t *output, int32_t capacity, mpd_dash_plan_segment *segment);

#endif
