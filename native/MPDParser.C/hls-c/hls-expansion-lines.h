#ifndef MPD_HLS_EXPANSION_LINES_H
#define MPD_HLS_EXPANSION_LINES_H

#include <stdbool.h>

#include "../mpd-hls-document.h"
#include "../mpd-hls-compact.h"

typedef struct {
    const uint8_t *source, *scan_cursor;
    const mpd_hls_variable *variables;
    mpd_hls_line next_variable;
    int32_t length, offset, variable_count, edit_count, first_reference;
} mpd_hls_expansion_lines;

typedef struct {
    const uint8_t *bytes;
    int32_t length;
    bool scratch_backed;
} mpd_hls_expansion_line;

// Validate the definitions and references in source order. The only workspace
// used is the variable table and decoded query values.
int32_t mpd_hls_prepare_expansion_replay_utf8(const uint8_t *source, int32_t length,
    const mpd_hls_variable_options *options, const mpd_hls_variable_workspace *work,
    mpd_hls_expansion_lines *result);

// Copies of a prepared iterator can be replayed independently while the source
// and variable records and values are alive.
int32_t mpd_hls_measure_expansion_line_scratch_utf8(mpd_hls_expansion_lines lines);

// Return a raw line excluding LF (1), end of input (0), or MPD_HLS_CAPACITY.
// On capacity, length is the needed buffer size and the cursor does not advance.
// Scratch must not overlap the source, variable table, or values. A
// scratch-backed slice remains valid until scratch is reused.
int32_t mpd_hls_next_expansion_line_utf8(mpd_hls_expansion_lines *lines,
    uint8_t *scratch, int32_t scratch_capacity, mpd_hls_expansion_line *line);

typedef struct {
    const mpd_hls_source_variable_workspace *workspace;
    mpd_hls_variable_options options;
    int64_t expanded_length;
    int32_t variable_count, query_used, definition_bytes;
} hls_source_expansion;

int32_t hls_expand_source_block(hls_source_expansion *state, bool restart, bool raw_validated,
    const uint8_t *raw, int32_t raw_length, const uint8_t **expanded, int32_t *expanded_length);

#endif
