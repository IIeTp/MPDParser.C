#ifndef MPD_HLS_COMPACT_H
#define MPD_HLS_COMPACT_H

#include "mpd-hls-resolved.h"

typedef struct {
    // Keep the sizing result intact. These fields describe a private encoding.
    int32_t bytes, values, period;
} mpd_hls_duration_storage;

typedef struct {
    mpd_hls_media_capacity rows;
    int32_t text_bytes, segment_urls, part_urls, history_spans;
    int32_t segment_runs, part_runs; // Safe capacities for the timing run arrays.
    // Included in text_bytes. Legacy sizing uses these plans for exact durations.
    mpd_hls_duration_storage segment_durations, part_durations;
} mpd_hls_media_storage;

// Measures a full, already expanded media playlist. The text bound uses the
// compact URL writer's normal order. Allocate runs using segment_runs and
// part_runs rather than the corresponding row counts. MAP and KEY bounds account for
// consecutive identical declarations. Use packed sizing for delta history
// or for on-the-fly variable expansion.
int32_t mpd_hls_measure_media_storage_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_media_storage *result);


typedef struct {
    int32_t first, parts_per_sequence;
    int64_t sequence, program_date_time, range_step;
    double duration;
    mpd_hls_byte_range range;
    int32_t discontinuity, part_index, map, key;
    uint32_t flags;
    union {
        int32_t superseded_count; // On PART runs, the number of superseded entries at the start.
        uint32_t bitrate_kbps; // On complete segment runs, the active EXT-X-BITRATE.
    };
} mpd_hls_compact_run;

typedef struct {
    mpd_hls_line *urls;
    mpd_hls_compact_run *runs;
    int32_t capacity, url_capacity, run_capacity;
} mpd_hls_compact_rows_buffer;

typedef struct {
    const mpd_hls_line *urls;
    const mpd_hls_compact_run *runs;
    const uint8_t *text;
    mpd_hls_live_text prefix;
    mpd_hls_line shared_url;
    int32_t count, run_count, text_length;
    int32_t duration_offset_plus_one; // Private row data reference.
} mpd_hls_compact_rows;

typedef struct {
    mpd_hls_compact_rows rows;
    int32_t first, count, output_first;
    int32_t map_delta, key_delta;
} mpd_hls_compact_span;

typedef struct {
    mpd_hls_live_workspace media;
    mpd_hls_compact_rows_buffer segments, parts;
    mpd_hls_compact_span *history; // Retained segment spans followed by part spans.
    int32_t history_capacity;
    const mpd_hls_variable_options *variables;
    const mpd_hls_variable_workspace *expansion;
    uint8_t *line;
    int32_t line_capacity;
    const mpd_hls_media_storage *storage; // Supply the sizing result with measured run capacities.
} mpd_hls_compact_workspace;

typedef struct {
    mpd_hls_live_snapshot media;
    mpd_hls_compact_rows segments, parts; // Newly written rows only.
    const mpd_hls_compact_span *history;
    int32_t history_count, history_segments, part_history_count, history_parts;
} mpd_hls_compact_snapshot;

// Reads media directly into caller-owned runs and URL offsets. The live
// snapshot describes metadata and logical counts. Use the accessor for rows.
// Pass the sizing result through workspace.storage to use its exact duration plan.
// Histories share only the referenced row/text buffers. They must stay alive
// until the last snapshot using a span is released. Old snapshot headers can
// be released immediately. Media metadata is owned by the new workspace.
// Run and URL capacities apply only to new rows. Packed sizing reports the
// number of slots needed for both retained segment and part spans.
// An optional expansion workspace and line scratch process DEFINE before
// playback. Expansion uses variable records and query-value bytes. The
// full expanded buffer and per-reference staging arrays are unused.
// The source and expansion scratch can be released after a successful read.
int32_t mpd_hls_read_compact_media_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *workspace, mpd_hls_compact_snapshot *result);

// Borrowed seekable source. read_at may return a short positive read.
// The workspace buffers must be disjoint from the descriptor, effective URL,
// source bytes, result buffers and each other. The reader needs one
// full LF-framed line in window. Retained holds the live URI references,
// current KEY and MAP attributes, and declarations and playlist type values
// needed through the end of the read. Declarations with no attribute updates
// may instead be stored directly in the output. Ignored comments need no retained space.
// pending and pending_capacity are reserved for ABI compatibility.
// A short buffer returns MPD_HLS_CAPACITY. Variable expansion and delta
// history use the contiguous interfaces; this route returns
// MPD_HLS_MEDIA_UNSUPPORTED for those inputs, before writing row or URL
// storage. Only already-expanded full media playlists are read here. Reuse
// the existing contiguous APIs for imported variables or previous snapshots.
// Output data owns its text. Source and scratch may be released after read.
typedef int32_t (*mpd_hls_read_at_fn)(void *context, int32_t offset, uint8_t *output, int32_t capacity);

typedef struct {
    mpd_hls_read_at_fn read_at;
    void *context;
    int32_t length;
    uint8_t *window, *retained, *pending;
    int32_t window_capacity, retained_capacity, pending_capacity;
} mpd_hls_seekable_source;

typedef struct {
    mpd_hls_media_storage storage;
    mpd_hls_seekable_source source;
    const uint8_t *effective_url;
    int32_t url_length;
    uint32_t private_flags;
} mpd_hls_prepared_media_source;

// Validates the input and measures storage in one call. After a successful
// prepare, allocate the result buffers from prepared->storage. Keep the
// prepared value, backing input and effective URL unchanged until reading
// finishes. Reading may modify its workspace on error.
int32_t mpd_hls_prepare_media_source_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_prepared_media_source *prepared);
int32_t mpd_hls_read_prepared_compact_media_source_utf8(const mpd_hls_prepared_media_source *prepared,
    const mpd_hls_compact_workspace *workspace,
    mpd_hls_compact_snapshot *result);

typedef void (*mpd_hls_stream_row_fn)(void *context, bool part, int32_t ordinal, const mpd_hls_live_segment *row);

typedef struct {
    uint8_t *segment_urls[2];
    mpd_hls_live_segment *parts;
    uint8_t *part_urls;
    int32_t part_capacity, url_capacity;
} mpd_hls_stream_row_workspace;

// Visit finalized media rows from a complete prepared source. Segments and
// parts have independent zero-based ordinals. Parts are delivered in order
// once their superseded state is known. Supply two segment URL buffers and
// space for pending parts and their URL buffers. Each URL buffer has
// url_capacity bytes. part_urls contains part_capacity consecutive buffers.
// A literal URL can borrow the current input window when no byte range
// needs it after the callback. Borrowed URLs can exceed url_capacity.
// Pending parts that outlive the window still need space in part_urls.
// The workspace holds playlist metadata with complete URLs. Row data lasts
// one callback.
// Keep the source, prepared data, and disjoint workspace spans unchanged during
// callbacks. A read or capacity error can follow rows already delivered.
int32_t mpd_hls_visit_prepared_media_source_utf8(const mpd_hls_prepared_media_source *prepared,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result);

typedef struct {
    const mpd_hls_prepared_media_source *prepared;
    const mpd_hls_live_workspace *workspace;
    const mpd_hls_stream_row_workspace *rows;
} mpd_hls_stream_history;

// Replay the skipped interval from a complete prepared playlist, then visit
// the update. The two sources may share their input windows and source
// scratch. Keep history and update row and metadata buffers disjoint from
// each other and from source storage. The update must declare EXT-X-SKIP.
// Each lane uses final output ordinals, beginning with retained rows.
// A negative result can follow callbacks from a partial replay.
int32_t mpd_hls_visit_delta_source_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_stream_history *history,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result);

typedef struct {
    uint8_t *map_url, *key_text;
    int32_t map_url_capacity, key_text_capacity;
    void (*map)(void *context, int32_t ordinal, const mpd_hls_live_map *map);
    void (*key)(void *context, int32_t ordinal, const mpd_hls_live_key *key);
} mpd_hls_stream_metadata_workspace;

// Also visit MAP and KEY records in their respective output order. Row map
// and key indices refer to the metadata callback ordinals. The metadata
// buffers hold the active records and must stay disjoint from other storage.
// The snapshot reports both counts with null map and key arrays.
int32_t mpd_hls_visit_prepared_media_source_with_metadata_utf8(const mpd_hls_prepared_media_source *prepared,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    const mpd_hls_stream_metadata_workspace *metadata, mpd_hls_stream_row_fn callback,
    void *context, mpd_hls_live_snapshot *result);

// Scratch records used by the declaration visitor.
typedef struct {
    uint32_t hash;
    int32_t offset, length, next;
} mpd_hls_source_date_range;

typedef struct {
    int32_t offset, length, date;
} mpd_hls_source_date_update;

typedef struct {
    mpd_hls_source_date_range *dates;
    mpd_hls_source_date_update *updates;
    int32_t *buckets, *positions;
    int32_t date_capacity, update_capacity, bucket_capacity, position_capacity;
    uint8_t *lookup, *merged;
    int32_t lookup_capacity, merged_capacity;
    void (*declaration)(void *context, int32_t ordinal, const mpd_hls_live_declaration *row);
} mpd_hls_stream_declaration_workspace;

// Visit a complete media source without variable substitution. One date slot
// is needed per distinct ID (or ID-less declaration), one update slot per
// repeated ID, and one position per non-date declaration in workspace.
// bucket_capacity is a power of two. lookup holds one input attribute list
// and merged holds one merged list. Keep the source unchanged and storage
// disjoint for the call. A declaration and its text last one callback.
// Declarations are emitted in output order after the last media row.
// On success the snapshot reports their count and a null declarations pointer.
// An error can follow callbacks from a partial read.
int32_t mpd_hls_visit_media_source_with_declarations_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_live_workspace *workspace,
    const mpd_hls_stream_row_workspace *rows, const mpd_hls_stream_declaration_workspace *declarations,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result);

enum { MPD_HLS_PACKED_URL_HEADER_BYTES = 1376 };

typedef struct {
    int32_t bytes, header_bytes;
    uint8_t header[MPD_HLS_PACKED_URL_HEADER_BYTES];
} mpd_hls_packed_url_storage;

typedef struct {
    mpd_hls_media_storage media;
    mpd_hls_packed_url_storage segments, parts;
} mpd_hls_packed_media_storage;

typedef struct {
    mpd_hls_packed_media_storage storage;
    mpd_hls_seekable_source source;
    const uint8_t *effective_url;
    int32_t url_length;
    uint32_t private_flags;
} mpd_hls_prepared_packed_media_source;

// Uses the seekable reader contract and owns the same metadata and row output.
// The prepared plan can choose packed or ordinary URL storage for each row type.
// Allocate the caller's workspace from prepared->storage.media.
int32_t mpd_hls_prepare_packed_media_source_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_prepared_packed_media_source *prepared);
int32_t mpd_hls_read_prepared_packed_media_source_utf8(const mpd_hls_prepared_packed_media_source *prepared,
    const mpd_hls_compact_workspace *workspace, mpd_hls_compact_snapshot *result);

typedef struct {
    mpd_hls_variable_workspace variables;
    uint8_t *definitions, *block;
    int32_t definition_capacity, block_capacity;
} mpd_hls_source_variable_workspace;

typedef struct {
    const mpd_hls_variable_options *options;
    const mpd_hls_source_variable_workspace *workspace;
} mpd_hls_source_variables;

// Prepare complete history for a delta that needs variable substitution.
int32_t mpd_hls_prepare_media_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_source_variables *variables,
    mpd_hls_prepared_media_source *prepared);

// Each playlist has its own definitions. Pass NULL for a playlist prepared
// without substitution or an update that uses no variables. History options
// must match preparation. The two sources may share expansion buffers.
int32_t mpd_hls_visit_delta_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_stream_history *history,
    const mpd_hls_source_variables *history_variables, const mpd_hls_source_variables *update_variables,
    const mpd_hls_live_workspace *workspace, const mpd_hls_stream_row_workspace *rows,
    mpd_hls_stream_row_fn callback, void *context, mpd_hls_live_snapshot *result);

// Expand variables while visiting a complete seekable media playlist. The
// expansion buffers follow the same contract as the context-aware source
// reader. The callback and output lifetimes match the prepared source visitor.
// With zero declaration capacity, validation can finish after row callbacks.
int32_t mpd_hls_visit_media_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_variable_options *options,
    const mpd_hls_source_variable_workspace *expansion_workspace, const mpd_hls_live_workspace *workspace,
    const mpd_hls_stream_row_workspace *rows, mpd_hls_stream_row_fn callback, void *context,
    mpd_hls_live_snapshot *result);

// Expands DEFINE during sizing and playback of a full media snapshot. Delta
// updates use the contiguous APIs with a previous snapshot.
// From variables, supply only the variable records and query-value workspace.
// definitions owns the referenced variable names and values from raw blocks.
// block holds one expanded raw window. A short buffer returns MPD_HLS_CAPACITY.
// Keep the source, effective URL, options and imported variables unchanged
// through read. The source window, retained and pending buffers, DEFINE
// scratch, borrowed options and result workspace must be disjoint.
// The result owns its text. Source and scratch can be released after read.
int32_t mpd_hls_prepare_packed_media_source_with_context_utf8(const mpd_hls_seekable_source *source,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_variable_options *options,
    const mpd_hls_source_variable_workspace *expansion_workspace,
    mpd_hls_prepared_packed_media_source *prepared);
int32_t mpd_hls_read_prepared_packed_media_source_with_context_utf8(
    const mpd_hls_prepared_packed_media_source *prepared, const mpd_hls_variable_options *options,
    const mpd_hls_source_variable_workspace *expansion_workspace, const mpd_hls_compact_workspace *workspace,
    mpd_hls_compact_snapshot *result);

// Measures storage for unchanged source, URL, and previous snapshot. Only
// variable options, replay workspace and line scratch are read from expansion.
// Rows and text are allocated by the caller after sizing. The URL plan can
// hold ordinary, shared, or packed URLs per row type. History capacity counts
// both kinds of retained span. Segment and part capacities count only new rows.
// Packed URL bytes are stored in the workspace. The source and expansion
// scratch can be released after a successful read.
int32_t mpd_hls_measure_packed_media_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *expansion, mpd_hls_packed_media_storage *result);
// Optionally includes a range column for consecutive explicit segment ranges.
// Use the returned plan with mpd_hls_read_packed_media_utf8 and read rows through
// the accessors. The segment duration slot describes this private column when selected.
int32_t mpd_hls_measure_packed_media_with_ranges_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *expansion, mpd_hls_packed_media_storage *result);

int32_t mpd_hls_read_packed_media_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *workspace, const mpd_hls_packed_media_storage *storage,
    mpd_hls_compact_snapshot *result);

// Returns the full URL for ordinary or packed rows in caller storage, or its
// size with output=NULL and capacity=0. Pass row=NULL to read just the URL.
int32_t mpd_hls_write_compact_media_row_utf8(const mpd_hls_compact_snapshot *snapshot, bool part, int32_t ordinal,
    mpd_hls_live_segment *row, uint8_t *output, int32_t capacity);

typedef bool (*mpd_hls_compact_row_visitor)(void *context, int32_t ordinal, const mpd_hls_live_segment *row,
    const uint8_t *url, int32_t url_bytes);

// Visits a contiguous range in output order. Reuses one URL buffer and
// cached row layout. The row and URL are valid only during the callback.
// The row is NULL when include_fields is false. With output=NULL and
// capacity=0, url is NULL and url_bytes gives the required size. When the
// row is present, row.url follows the point accessor. The callback may
// return false to stop. Returns the number of callbacks, including the
// stopping callback, or a negative status. An error may follow earlier callbacks.
// The snapshot and all referenced buffers must remain unchanged during the visit.
int32_t mpd_hls_visit_compact_media_rows_utf8(const mpd_hls_compact_snapshot *snapshot, bool part,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity, bool include_fields,
    mpd_hls_compact_row_visitor visitor, void *context);

#endif
