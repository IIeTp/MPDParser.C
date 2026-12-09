#ifndef MPD_DASH_TEMPLATE_INTERNAL_H
#define MPD_DASH_TEMPLATE_INTERNAL_H

#include "../mpd-dash-utf8.h"
#include "../mpd-dash-plan.h"

enum {
    DASH_TEMPLATE_NO_TIMING = -1,
    DASH_TEMPLATE_MULTIPLE_TIMING = -2,
    DASH_TEMPLATE_USES_TIME = 4,
    DASH_TEMPLATE_NUMBER = 4,
    DASH_TEMPLATE_TIME = 5,
    DASH_TEMPLATE_HEX_LOWER = 6,
    DASH_TEMPLATE_HEX_UPPER = 7,
    DASH_TEMPLATE_MAX_WIDTH = 99
};

int32_t dash_compile_template(const uint8_t *source, int32_t length, int32_t substitute_timing,
    mpd_dash_template_part *parts, int32_t capacity, mpd_dash_template_info *info,
    int32_t *timing);

int32_t dash_compile_sequence_template(const uint8_t *source, int32_t length,
    mpd_dash_template_part *parts, int32_t capacity);
int32_t dash_render_sequence_template(const mpd_dash_render_request *request, int64_t number, int64_t time,
    uint32_t subnumber, uint8_t *destination, int32_t capacity);

typedef struct {
    const uint8_t *fixed;
    int32_t prefix_length, suffix_length;
    int32_t kind, width;
} dash_bound_template;

// The fixed fragments borrow scratch until the eager plan finishes.
bool dash_bind_single_template(const mpd_dash_render_request *request, uint8_t *scratch, int32_t capacity,
    dash_bound_template *bound);
bool dash_bind_compiled_template(const mpd_dash_render_request *request, int32_t timing, uint8_t *scratch,
    int32_t capacity, dash_bound_template *bound);
int32_t dash_render_bound_template(const dash_bound_template *bound, int64_t number, int64_t time,
    uint8_t *destination, int32_t capacity);
// For a bound Time span whose output and workspaces are disjoint.
int32_t dash_render_compact_time_span(const dash_bound_template *bound, int64_t time, int64_t duration,
    int32_t count, uint8_t *destination, int32_t offset, int32_t available, int32_t *ends);
int32_t dash_render_expanded_time_span(const dash_bound_template *bound, int64_t number, int64_t time, int64_t duration,
    int32_t count, uint8_t *destination, int32_t offset, int32_t available, mpd_dash_plan_segment *segments);
// As above, with nonnegative time and positive duration both divisible by 100.
int32_t dash_render_compact_scaled_time_span(const dash_bound_template *bound, int64_t time, int64_t duration,
    int32_t count, uint8_t *destination, int32_t offset, int32_t available, int32_t *ends);
int32_t dash_render_expanded_scaled_time_span(const dash_bound_template *bound, int64_t number, int64_t time,
    int64_t duration, int32_t count, uint8_t *destination, int32_t offset, int32_t available,
    mpd_dash_plan_segment *segments);
// For a bound decimal Number with positive width and at least two rows.
// Returns bytes written, or zero without writes if the whole span cannot use fixed slots.
int32_t dash_render_fixed_number_span(const dash_bound_template *bound, int64_t first_number, int32_t count,
    uint8_t *destination, int32_t offset, int32_t available, int32_t *url_ends);
// For a bound decimal Number with positive width and at least two rows.
// Returns the proved URL stride and prepares the first number, or returns zero.
int32_t dash_prepare_expanded_number_span(const dash_bound_template *bound, int64_t first_number, int32_t count,
    int32_t available, uint8_t digits[DASH_TEMPLATE_MAX_WIDTH]);
void dash_write_expanded_number_url(const dash_bound_template *bound, const uint8_t *digits, uint8_t *destination);
// previous_length describes the last URL written to the same unchanged output.
int32_t dash_render_bound_template_reusing_output(const dash_bound_template *bound, int64_t number, int64_t time,
    uint8_t *destination, int32_t capacity, int32_t previous_length);
int32_t dash_render_template(const mpd_dash_render_request *request, int64_t number, int64_t time,
    uint8_t *destination, int32_t capacity);

typedef struct {
    int32_t fixed_length, kind, width;
} dash_measured_template;

int32_t dash_measure_template(const mpd_dash_render_request *request, int64_t number, int64_t time);
bool dash_bind_template_length(const mpd_dash_render_request *request, dash_measured_template *measured);
int32_t dash_measure_bound_template(const dash_measured_template *bound, int64_t number, int64_t time);
#endif
