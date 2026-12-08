#ifndef MPD_HLS_DOCUMENT_H
#define MPD_HLS_DOCUMENT_H

#include "hls-c/mpd_hls_utf8.h"

typedef struct {
    int32_t kind;
    int32_t event_index;
    mpd_hls_line uri;
    hls_master_fields attributes;
} mpd_hls_master_track;

typedef struct {
    const uint8_t *source;
    int32_t source_length;
    int32_t event_count;
    int32_t track_count;
} mpd_hls_document;

typedef struct {
    const uint8_t *name;
    int32_t name_length;
    const uint8_t *value;
    int32_t value_length;
} mpd_hls_variable;

typedef struct {
    const uint8_t *effective_url;
    int32_t effective_url_length;
    const mpd_hls_variable *master_variables;
    int32_t master_variable_count;
    int64_t max_expanded_bytes;
} mpd_hls_variable_options;

typedef struct {
    mpd_hls_line *lines;
    int32_t line_capacity;
    variable_token *tokens;
    int32_t token_capacity;
    variable_edit_utf8 *edits;
    int32_t edit_capacity;
    mpd_hls_variable *variables;
    int32_t variable_capacity;
    uint8_t *query_values;
    int32_t query_capacity;
    uint8_t *expanded;
    int32_t expanded_capacity;
} mpd_hls_variable_workspace;

typedef struct {
    const uint8_t *source;
    int32_t source_length;
    int32_t variable_count;
} mpd_hls_expansion;

enum { MPD_HLS_EXPANDED_LIMIT = -3 };

// Expands definitions in source order. The result and variable values borrow input,
// master variables, the effective URL or workspace buffers. Expanded must not
// overlap these buffers. If the playlist has no edits the original input is returned.
int32_t mpd_hls_expand_with_context_utf8(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, const mpd_hls_variable_workspace *workspace, mpd_hls_expansion *result);


typedef struct {
    int32_t lines;
    int32_t tokens;
    int32_t edits;
    int32_t variables;
    int32_t query_bytes;
    int32_t expanded_bytes;
} mpd_hls_expansion_requirements;

// Measure the exact workspace capacities needed by mpd_hls_expand_with_context_utf8.
// Scratch holds one temporary record per accepted definition, with unspecified
// contents on return. It must not overlap input, options, or their borrowed data.
// On MPD_HLS_CAPACITY, only variables is set, to the required scratch capacity.
// A zero expanded_bytes means the writer returns the original input.
int32_t mpd_hls_measure_expansion_utf8(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, mpd_hls_variable *scratch, int32_t scratch_capacity,
    mpd_hls_expansion_requirements *result);

#endif
