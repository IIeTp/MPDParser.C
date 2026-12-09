#ifndef MPD_DASH_STREAM_H
#define MPD_DASH_STREAM_H

#include "mpd-dash-compact.h"

#include <stddef.h>

// Write a smaller MPD with equivalent template timelines for ready-plan consumers.
// Supply the intended plan's max_declarations to check the original XML row count.
// A positive return gives the output length. Call the regular snapshot reader on
// those bytes for full XML validation and plan construction. Keep the output alive
// with that snapshot. Its source offsets describe the compact byte sequence.
// Zero requests the original reader when the input is unsupported, the result
// does not shrink or the output buffer is too small. Negative means bad arguments.
// Do not use partial output on failure. Source and destination must be disjoint.
int32_t mpd_dash_stream_compact_utf8(const uint8_t *source, int32_t length,
    int32_t max_declarations, uint8_t *output, int32_t capacity);

// Read up to capacity bytes from offset. A short positive read is allowed.
// The source must have a stable length and contents through planning.
typedef int32_t (*mpd_dash_read_at_fn)(void *context, int32_t offset, uint8_t *destination, int32_t capacity);

enum {
    MPD_DASH_STREAM_MIN_INPUT = 2048,
    MPD_DASH_STREAM_INITIAL_INPUT = 16 * 1024,
    MPD_DASH_STREAM_MAX_INPUT = 128 * 1024
};

// Resize the input to capacity, preserving its old contents. On failure,
// return NULL and leave the old input owned by the caller.
typedef uint8_t *(*mpd_dash_grow_input_fn)(void *context, uint8_t *input, int32_t capacity);

typedef struct {
    mpd_dash_read_at_fn read_at;
    void *context;
    int32_t length;
} mpd_dash_source;

typedef struct {
    int32_t xml_offset, source_first, source_last, rows; // source_last is exclusive.
    bool has_range;
    uint8_t long_prefixes; // Raw prefixes of long media values, capped at 10.
    uint16_t longest_value_bytes; // UINT16_MAX means at least this many bytes.
} mpd_dash_stream_list_run;

static_assert(sizeof(mpd_dash_stream_list_run) == 20 &&
    offsetof(mpd_dash_stream_list_run, long_prefixes) == 17 &&
    offsetof(mpd_dash_stream_list_run, longest_value_bytes) == 18, "DASH stream run ABI");

typedef struct {
    uint8_t *input;
    int32_t input_capacity;
    uint8_t *xml;
    int32_t xml_capacity;
    mpd_dash_stream_list_run *runs;
    int32_t run_capacity;
} mpd_dash_stream_workspace;

typedef struct {
    mpd_dash_snapshot snapshot;
    mpd_dash_source source;
    const mpd_dash_stream_list_run *runs;
    int32_t run_count;
} mpd_dash_stream_snapshot;

// Reads XML through the caller's bounded input buffer. Eligible SegmentURL
// runs reference source offsets. Comment bodies are validated and discarded.
// Eligible consecutive timeline starts share projected markup. The timeline
// row reader reproduces their declared times and durations in source order.
// Other markup occupies the XML buffer. Snapshot offsets describe that buffer.
// Supply at least 2048 input bytes and disjoint workspace arrays. Long literal
// relative rows can be projected as offset notes for the fragment visitor
// below. Other visitors may need a larger input buffer to replay those rows.
// Keep the source, XML, run records and snapshot arrays alive through planning.
// The result is assigned only on success. A zero or negative callback result
// before the declared end fails the operation. XML or run space may be grown
// and retried on MPD_DASH_CAPACITY. MPD_DASH_COMPACT_UNSUPPORTED (declared
// in mpd-dash-compact.h) allows a retry through the ordinary reader.
int32_t mpd_dash_read_stream_snapshot_utf8(const mpd_dash_source *source, int32_t max_items,
    const mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace, mpd_dash_stream_snapshot *result);

// Start with MPD_DASH_STREAM_INITIAL_INPUT bytes in stream->input. Grow once
// to MPD_DASH_STREAM_MAX_INPUT when an eligible SegmentURL row needs more
// input, and continue reading at that row. The workspace holds the current
// input pointer and capacity even on failure. Reuse both for a workspace
// retry or replay and release the current buffer after planning.
// If growth fails or the row needs more than the maximum, retry with the
// ordinary reader on MPD_DASH_COMPACT_UNSUPPORTED.
int32_t mpd_dash_read_adaptive_stream_snapshot_utf8(const mpd_dash_source *source, int32_t max_items,
    mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, mpd_dash_stream_snapshot *result);

// Visits a SegmentTemplate timeline from a seekable manifest. A plain numeric
// timeline needs one stream run slot and one complete row in stream->input.
// The projected XML and parse arrays hold the surrounding manifest metadata.
// Source bytes must stay stable. Output, source workspace and plan workspace
// must be disjoint. Rows and URLs last one callback. The return value counts
// callbacks and result->segment_count describes the full selected window.
int32_t mpd_dash_visit_source_template_track_utf8(const mpd_dash_source *source, int32_t max_items,
    const mpd_dash_stream_workspace *stream, const mpd_dash_workspace *parse, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *output, int32_t capacity, mpd_dash_segment_visitor visitor, void *context, mpd_dash_track_plan *result);

typedef struct {
    mpd_dash_stream_workspace stream;
    bool buffered;
    bool projected_has_timeline;
    bool projected_has_repeated_timeline;
    uint8_t buffered_parse_flags; // Private cache for the active XML buffer.
    int32_t buffered_length;
    int32_t projected_length, projected_run_count;
} mpd_dash_source_workspace;

static_assert(sizeof(mpd_dash_source_workspace) == 64 &&
    offsetof(mpd_dash_source_workspace, buffered_parse_flags) == 51 &&
    offsetof(mpd_dash_source_workspace, buffered_length) == 52, "DASH source workspace ABI");

// Ordinary reader for a seekable source. Zero-initialize the workspace for a
// fresh source, and leave the input pointer null to allocate it on demand.
// Supply projected XML and run storage for sources larger than 128 KiB.
// Sources that fit one maximum-size block and unprojectable sources are
// read into input directly. A full projection workspace also selects fallback.
// The resize callback supports a NULL initial pointer and whole-source size on
// the buffered path. Input ownership always stays with the caller.
// Preserve the workspace, its projected XML and run records through capacity
// retries of the parse arrays. Set buffered to true to explicitly request a
// buffered result. Keep the buffered input pointer and populated bytes unchanged
// through those retries. A successful buffered result has a NULL
// source.read_at and borrows input or the ordinary XML cleaner's output.
int32_t mpd_dash_read_source_snapshot_utf8(const mpd_dash_source *source, int32_t max_items,
    mpd_dash_source_workspace *storage, const mpd_dash_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, mpd_dash_stream_snapshot *result);

// Produce an ordinary expanded track plan from either result of the source
// reader. Pass the current input and capacity for replay of streamed rows.
// For a projected result with snapshot->run_count zero, the replay input can
// be released and passed as NULL with zero capacity. Keep XML and parse arrays alive.
// Other compact or recipe planners can use the embedded snapshot for tracks
// without streamed rows, or the streamed list planners for list replay.
int32_t mpd_dash_plan_source_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_list_plan_workspace *list, uint8_t *input, int32_t input_capacity, mpd_dash_track_plan *result);

// Caller-owned scratch. The visitor initializes and uses both fields.
typedef struct {
    uint32_t hash;
    int32_t row;
} mpd_dash_stream_list_slot;

static_assert(sizeof(mpd_dash_stream_list_slot) == 8, "DASH stream list slot ABI");

// Visit resolved SegmentList rows in the ordinary plan's order and window,
// removing equal URL/range pairs. Slots store source offsets, independently of
// URL lengths. Supply a power-of-two slot count with room for unique rows up
// to the selected window. The function initializes the slots before use.
// A projected list of relative filenames with certified increasing numbers
// can skip the table and the uniqueness pass. With null slots and zero count,
// other lists need a separate check for increasing numbers before visiting.
// A failed check returns COMPACT_UNSUPPORTED.
// The URL workspace needs space for base and initialization URLs and up to two
// resolved media URLs. The input, scratch, URL workspace and slots must be
// disjoint. Keep the source, snapshot, and workspace unchanged in the callback.
// Each callback receives a complete URL valid during that callback.
// Positions are zero-based within the window. A callback returning false ends
// the visit. Success returns the callback count and retains the base and
// initialization URLs in the result. A negative result may follow callbacks.
// Insufficient workspace returns CAPACITY. Other addressing modes return
// COMPACT_UNSUPPORTED.
int32_t mpd_dash_visit_stream_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *input, int32_t input_capacity, mpd_dash_stream_list_slot *slots, int32_t slot_count,
    mpd_dash_segment_visitor visitor, void *context, mpd_dash_track_plan *result);

typedef bool (*mpd_dash_stream_list_fragment_fn)(void *context, int32_t position,
    const mpd_dash_plan_segment *segment, const uint8_t *bytes, int32_t offset, int32_t length);

// Visit projected literal relative SegmentURL values without assembling each
// complete URL. Fragments are in URL byte order and valid for one callback.
// The segment's resource.length is the total URL length. A false result stops
// the visit. A read or capacity error can follow callbacks from a partial row.
// Supply a power-of-two slot table, or omit it when the source
// projection certifies distinct values in a single run. The usual window,
// URL/range equality and initialization exclusion apply. Where the snapshot
// cannot certify literal paths, retry with the ordinary visitor.
int32_t mpd_dash_visit_stream_list_fragments_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *input, int32_t input_capacity, mpd_dash_stream_list_slot *slots, int32_t slot_count,
    mpd_dash_stream_list_fragment_fn visitor, void *context, mpd_dash_track_plan *result);

// Use the same input buffer for replay. The completed plan owns its URL and
// range data. This can also prove repeated URL groups with affine byte ranges
// and a repeating presence mask. Read both forms with the affine accessors.
int32_t mpd_dash_plan_stream_affine_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *input, int32_t input_capacity, mpd_dash_affine_list_plan *result);

// Accepts the same rows and hash workspace as the compact list planner.
int32_t mpd_dash_plan_stream_compact_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, bool share_suffix,
    uint8_t *input, int32_t input_capacity, mpd_dash_compact_list_plan *result);

// Replays through the caller's input buffer using the same compact range
// layouts as mpd_dash_plan_compact_ranges_snapshot_track_utf8.
int32_t mpd_dash_plan_stream_compact_ranges_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, int32_t range_stride,
    bool share_suffix, uint8_t *input, int32_t input_capacity, mpd_dash_compact_list_plan *result);

// Builds a compact list with byte ordinals for repeated packed URLs. A full
// dictionary returns CAPACITY if its capacity is below 256 or COMPACT_UNSUPPORTED
// at 256. The ordinary compact list planner can handle more distinct URLs.
// Range strides and hash workspace follow the ordinary list planner. The plan
// references caller-owned rows, dictionary, ranges, and URL arena. All workspace
// spans must be disjoint.
int32_t mpd_dash_plan_stream_dictionary_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_dictionary_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, int32_t range_stride,
    bool share_suffix, uint8_t *input, int32_t input_capacity, mpd_dash_dictionary_list_plan *result);

#endif
