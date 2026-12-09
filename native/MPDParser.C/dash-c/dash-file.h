#ifndef MPD_DASH_FILE_H
#define MPD_DASH_FILE_H

#include "../mpd-dash-stream.h"
#include "../mpd-dash-utf8.h"
#include "../mpd-utf8.h"
#include "dash-xml-nesting.h"

enum { dash_stream_snapshot_tag = 2u, dash_stream_ordered_run_tag = 128u };

int32_t dash_read_projected_xml_snapshot(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const dash_xml_projection *projection, bool *characters_valid,
    mpd_dash_snapshot *result);
int32_t dash_read_buffered_source_snapshot(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, bool sparse, bool *characters_valid, mpd_dash_snapshot *result);

typedef struct {
    int32_t position, buffer_offset, buffered;
} dash_stream_cursor;

// Only the internal template visitor uses this span kind.
enum { dash_source_timeline_span = UINT8_MAX };

typedef struct {
    const mpd_dash_source *source;
    uint8_t *input;
    int32_t capacity, end, rows;
    dash_stream_cursor cursor;
} dash_source_timing_reader;

int32_t dash_stream_timing_row(dash_source_timing_reader *reader, mpd_dash_timeline_run *row);

int32_t dash_read_template_source_snapshot(const mpd_dash_source *source, int32_t max_items,
    const mpd_dash_stream_workspace *stream, const mpd_dash_workspace *workspace, mpd_dash_stream_snapshot *result);

bool mpd_dash_validate_xml_chars(const uint8_t *source, int32_t length);

enum { dash_projected_row_invalid = -1, dash_projected_row_incomplete = -2 };

// Offsets are relative to the row and can be reused only when refill keeps
// the same bytes. Media and range are row-relative resume offsets.
// Previous media is the absolute offset of the prior validated value.
typedef struct {
    int32_t media, range;
    int32_t previous_media;
    bool common_media_prefix;
    int32_t literal;
} dash_projected_row_prefix;

enum { dash_replay_literal_pending = -2 };
enum { dash_replay_record_fields = 7, dash_replay_field_bytes = 8,
    dash_replay_record_bytes = dash_replay_record_fields * dash_replay_field_bytes };
enum { dash_replay_distinct_tails = 1u, dash_replay_common_media_prefix = 2u, dash_replay_equal_media = 4u,
    dash_replay_relative_paths = 8u };
enum { dash_replay_common_prefix_bytes = 63 * 1024 };
#define DASH_REPLAY_ATTRIBUTE "mpdReplay"

static inline int32_t dash_replay_record_int32(const uint8_t *digits)
{
    uint32_t value = 0;
    for (int32_t i = 0; i < dash_replay_field_bytes; ++i) {
        const int32_t digit = mpd_ascii_hex_value(digits[i]);
        if (digit < 0)
            return -1;
        value = (value << 4) | (uint32_t)digit;
    }
    return value <= INT32_MAX ? (int32_t)value : -1;
}

// Small, optional notes emitted only in a synthetic run placeholder.
// On success, returns the full source row length.
int32_t dash_stream_noted_list_row(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t input_capacity, int32_t run_end, const uint8_t *record, bool media_owned,
    mpd_xml_token *media, mpd_xml_token *range, int32_t *literal_prefix);

int32_t dash_scan_buffered_list_row(const uint8_t *source, int32_t end, int32_t position,
    const uint8_t *expected_prefix, int32_t prefix_bytes, mpd_xml_token *media, mpd_xml_token *range);
int32_t dash_buffered_list_prefix(const uint8_t *source, int32_t end, int32_t position);

// The stream reader checked '<', the namespace prefix and 'S', with at least
// 11 + prefix bytes available. Refill retains the checked bytes.
int32_t dash_scan_stream_list_row(const uint8_t *source, int32_t end, int32_t position,
    mpd_xml_token *media, mpd_xml_token *range, dash_projected_row_prefix *scanned);
int32_t dash_scan_projected_list_row(const uint8_t *source, int32_t end, int32_t position,
    mpd_xml_token *media, mpd_xml_token *range, dash_projected_row_prefix *prefix);

const uint8_t *dash_scan_ascii_attribute_prefix(const uint8_t *read, const uint8_t *end, uint8_t quote);

int32_t dash_scan_prefixed_stream_list_row(const uint8_t *source, int32_t end, int32_t position,
    int32_t name_prefix, mpd_xml_token *media, mpd_xml_token *range,
    dash_projected_row_prefix *scanned, bool validate);

int32_t dash_project_stream(const mpd_dash_source *source, mpd_dash_stream_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, int32_t *run_count, bool *has_timeline,
    bool *has_repeated_timeline, bool *ordered_run, dash_stream_cursor *retained, bool source_timelines);

bool dash_stream_list_number(const uint8_t *text, int32_t length, uint64_t *number);

typedef struct {
    int32_t xml_offset, rows; // Negative rows preserve explicit starts or a duration cycle.
} dash_projected_timeline_run;

enum { dash_cycle_row_bytes = 13, dash_cycle_max_period = 4,
       dash_cycle_record_base = INT32_MIN, dash_cycle_digit_bits = 14 };

// Attribute offsets are relative to the input buffer and valid until the
// cursor refills it. Position and run_end are absolute source offsets.
// A positive result is the length of the row after leading whitespace.
int32_t dash_stream_list_row(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t input_capacity, int32_t run_end, const uint8_t *name_prefix, int32_t prefix_bytes,
    mpd_xml_token *media, mpd_xml_token *range, int32_t *literal);

int32_t dash_read_stream_list_row_at(const mpd_dash_source *source, int32_t offset,
    uint8_t *input, int32_t input_capacity, mpd_xml_token *media, mpd_xml_token *range);

#endif
