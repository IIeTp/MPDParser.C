#ifndef MPD_DASH_UTF8_H
#define MPD_DASH_UTF8_H

#include "dash-c/mpd_dash.h"

// DASH source spans and capacities use bytes. Token indices refer to the caller's token array.
// Only an opening element defines kind and after_token in a resolved name.

typedef struct {
    int32_t period, adaptation, representation, period_ordinal;
} mpd_dash_track;

typedef struct {
    int64_t bandwidth;
    int32_t period_id, adaptation_id, representation_id, mime_type, content_type, codecs, language, label,
        width, height, role, flags, role_count, scratch_required;
} mpd_dash_metadata;

typedef struct {
    int32_t kind;
    int32_t element;
    int32_t related;
    int32_t last_segment_number;
    int32_t last_segment_element;
} mpd_dash_addressing;

typedef struct {
    int64_t time, duration, count;
} mpd_dash_timeline_run;

typedef struct {
    int32_t start, length, kind, width;
} mpd_dash_template_part;

typedef struct {
    int64_t number, time;
} mpd_dash_segment_values;

typedef struct {
    const uint8_t *source;
    const uint8_t *representation;
    const mpd_dash_template_part *parts;
    int64_t number, time, bandwidth;
    int32_t source_length, representation_length, part_count;
} mpd_dash_render_request;

typedef struct {
    int64_t minimum_length;
    int32_t representation_count, flags;
} mpd_dash_template_info;

typedef struct {
    int32_t offset, length;
    int64_t start, end;
} mpd_dash_list_row;

typedef struct {
    int64_t start;
    int64_t end;
    int32_t offset;
    int32_t length;
    uint32_t flags;
    uint32_t reserved;
} mpd_dash_reference_row;

typedef struct {
    uint64_t hash;
    int32_t index_plus_one;
    int32_t padding;
} mpd_dash_reference_slot;

typedef struct {
    int32_t offset;
    int32_t length;
    int32_t period;
} mpd_dash_group_input;

typedef union {
    struct {
        uint64_t hash;
        int32_t first;
        int32_t id;
    } key;
    struct {
        int32_t key;
        int32_t period;
        int32_t count;
    } rank;
} mpd_dash_group_slot;

typedef struct {
    const uint8_t *value;
    int32_t length;
} mpd_identity_text;

int32_t mpd_validate_utf8(const uint8_t *source, int32_t length);
int32_t mpd_decode_dash_xml_value_utf8(const uint8_t *source, int32_t length,
    uint8_t *output, int32_t capacity, int32_t mode);
int32_t mpd_validate_dash_xml_value_utf8(const uint8_t *source, int32_t length, int32_t mode);
int32_t mpd_find_dash_xml_control_utf8(const uint8_t *source, int32_t length);
int32_t mpd_remove_dash_xml_controls_utf8(const uint8_t *source, int32_t length,
    uint8_t *output, int32_t capacity);
int32_t mpd_resolve_dash_xml_names_utf8(const uint8_t *source, int32_t length, const mpd_xml_token *tokens,
    int32_t count, mpd_xml_resolved *output, mpd_xml_binding *scope, int32_t scope_capacity);
// Enumerates direct Representation children of DASH AdaptationSets, excluding XLink resolve-to-zero.
// Read AdaptationSet metadata directly from the token arrays using mpd_dash_track_metadata_utf8.
int32_t mpd_dash_catalog_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
                         const mpd_xml_resolved *names, int32_t token_count, int32_t root,
                         int32_t limit, mpd_dash_track *output, int32_t capacity);
int32_t mpd_dash_select_base_urls_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
                                  const mpd_xml_resolved *names, int32_t token_count, const int32_t *scopes,
                                  int32_t scope_count, int64_t alternative, int32_t *output);
int32_t mpd_dash_select_segment_base_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
                                      const mpd_xml_resolved *names, int32_t token_count, const int32_t *scopes,
                                      int32_t scope_count, int32_t *representation_index);
int32_t mpd_dash_track_metadata_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t period, int32_t adaptation, int32_t representation,
    mpd_dash_metadata *result, int32_t *roles, int32_t role_capacity, uint8_t *scratch, int32_t scratch_capacity);
int32_t mpd_dash_select_addressing_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t period, int32_t adaptation,
    int32_t representation, mpd_dash_addressing *result);
int32_t mpd_dash_parse_duration_utf8(const uint8_t *value, int32_t length, int64_t *ticks);
int32_t mpd_dash_resolve_period_duration_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t root, int32_t selected,
    uint8_t *scratch, int32_t scratch_capacity, int32_t *scratch_required, int64_t *ticks);
int32_t mpd_dash_read_timeline_rows_utf8(const uint8_t *text, int32_t length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t timeline,
    mpd_dash_timeline_run *output, int32_t capacity, int32_t *required);
int32_t mpd_plan_dash_timeline(const mpd_dash_timeline_run *source, int32_t run_count,
    int64_t period_last_start, int32_t budget, mpd_dash_timeline_run *plan);
// Pass NULL for durations when only the times are needed.
int32_t mpd_fill_dash_timeline(const mpd_dash_timeline_run *plan, int32_t run_count,
    int64_t *times, int64_t *durations, int32_t capacity);
int64_t mpd_count_dash_duration_segments(int64_t period_ticks, int64_t timescale, int64_t duration);
int32_t mpd_dash_project_typed_times(const int64_t *source, int64_t *period, int64_t *presentation, int32_t count,
    int64_t timescale, int64_t presentation_time_offset, const int64_t *period_start_ticks);
int32_t mpd_parse_dash_range_utf8(const uint8_t *input, int32_t length, int64_t *first, int64_t *last);
int32_t mpd_compile_dash_template_utf8(const uint8_t *source, int32_t length, int32_t substitute_timing,
                                  mpd_dash_template_part *parts, int32_t capacity, mpd_dash_template_info *info);
int32_t mpd_render_dash_template_utf8(const mpd_dash_render_request *request, uint8_t *destination, int32_t capacity);
int32_t mpd_render_dash_template_batch_utf8(const mpd_dash_render_request *request, const mpd_dash_segment_values *input, int32_t count,
    uint8_t *destination, int32_t capacity, int32_t *lengths);
int32_t mpd_format_dash_template_numbers_utf8(const mpd_dash_segment_values *input, int32_t count, uint8_t *destination,
    uint8_t *lengths, int32_t kind, int32_t width, int32_t stride);
int32_t mpd_select_dash_references_utf8(const uint8_t *text, int32_t text_length, const mpd_dash_reference_row *rows,
    int32_t row_count, const int32_t *source_offsets, int32_t occurrence_count, int32_t first, int32_t last,
    uint64_t seed, mpd_dash_reference_slot *table, int32_t table_capacity, int32_t *selected, int32_t selected_capacity,
    int32_t *output_offsets, int32_t offset_capacity);
int32_t mpd_group_dash_tracks_utf8(const uint8_t *keys, int32_t key_length,
    const mpd_dash_group_input *input, int32_t count, uint64_t seed, mpd_dash_group_slot *table,
    int32_t table_capacity, int32_t *scratch, int32_t scratch_length, int32_t *offsets, int32_t offset_capacity,
    int32_t *members, int32_t member_capacity);
int32_t mpd_manifest_track_id_v2_utf8(int32_t kind, int64_t bitrate, int32_t width, int32_t height,
    int32_t dimension_flags, const mpd_identity_text *fields, uint8_t *digest);

enum {
    MPD_DASH_INVALID = -1,
    MPD_DASH_CAPACITY = -2,
    MPD_DASH_UNSUPPORTED_DECLARATION = -3,
    MPD_DASH_DEPTH = -4,
    MPD_DASH_DUPLICATE_ATTRIBUTE = -5,
    MPD_DASH_ITEM_LIMIT = -6
};

typedef struct {
    mpd_xml_token *tokens;
    mpd_xml_resolved *names;
    int32_t token_capacity;
    mpd_xml_name *nesting;
    int32_t max_depth;
    mpd_xml_binding *scope;
    int32_t scope_capacity;
    mpd_dash_track *tracks;
    int32_t track_capacity;
    uint8_t *clean;
    int32_t clean_capacity;
} mpd_dash_workspace;

typedef struct {
    const uint8_t *source;
    int32_t source_length;
    int32_t token_count;
    int32_t root;
    int32_t track_count;
} mpd_dash_document;

// The document borrows source or workspace->clean. Token and name slots have the same capacity.
// Supply a nonempty scope array sized independently for active element scopes
// and namespace declarations. Insufficient scope space returns MPD_DASH_CAPACITY.
// On MPD_DASH_CAPACITY, token_count is set if lexing completed. A short track
// array also sets track_count to the required capacity. Other result fields
// are zero on failure.
int32_t mpd_dash_read_utf8(const uint8_t *source, int32_t length, int32_t max_items,
                         const mpd_dash_workspace *workspace, mpd_dash_document *result);

#endif
