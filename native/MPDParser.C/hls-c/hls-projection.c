#include "mpd_hls.h"

#define HLS_TICKS_PER_SECOND 10000000.0
#define HLS_MAX_TICKS_EXCLUSIVE 0x1p63
#define HLS_NOT_SELECTED INT64_C(-1)
#define HLS_SELECTED_MAP INT64_MIN

static_assert(sizeof(hls_projection_row) == 16, "HLS projection ABI");

int32_t mpd_hls_validate_typed_declarations_utf8(const uint8_t *source, int32_t length,
                                             int32_t declaration_limit, int32_t media_limit)
{
    if (length < 0 || (length != 0 && source == NULL) || declaration_limit <= 0 || media_limit <= 0)
        return MPD_HLS_INVALID;
    if (length == 0)
        return 0;

    const uint8_t *cursor = source;
    const uint8_t *end = source + length;
    int32_t declarations = 0;
    int32_t media = 0;
    mpd_hls_line line;
    while (mpd_hls_next_line_utf8(source, end, &cursor, &line)) {
        const uint8_t *text = source + line.start;
        if (mpd_match_ascii_prefix(text, line.length, "#extinf:", 8, true)) {
            ++media;
        } else if (!mpd_match_ascii_prefix(text, line.length, "#ext-x-map:", 11, true)) {
            continue;
        }
        if (++declarations > declaration_limit)
            return 1;
    }
    return media > media_limit ? 2 : 0;
}

static bool convert_duration(double seconds, int64_t *result)
{
    const double scaled = seconds * HLS_TICKS_PER_SECOND;
    if (!(scaled >= 0.0 && scaled < HLS_MAX_TICKS_EXCLUSIVE))
        return false;

    // Math.Round(double) rounds midpoint ties to even. Above 2^53 a double
    // has no fractional part, so subtracting the converted integer is exact.
    int64_t ticks = (int64_t)scaled;
    const double fraction = scaled - (double)ticks;
    if (fraction > 0.5 || (fraction == 0.5 && (ticks & 1) != 0))
        ++ticks;
    *result = ticks;
    return true;
}

int32_t mpd_hls_project_timeline(hls_projection_row *rows, int32_t count, int32_t first,
                                 int32_t last, int32_t initialize, int32_t max_references)
{
    if (count < 0 || (count != 0 && rows == NULL) || first < 0 || last < first || max_references < 0)
        return MPD_HLS_INVALID;

    // Validate all declarations before applying the reference budget, matching
    // the order used by the typed projection even for a small selected window.
    for (int32_t index = 0; index < count; ++index) {
        hls_projection_row *row = rows + index;
        const double seconds = row->time.seconds;
        int64_t duration = -1;
        if (seconds != -1.0 && !convert_duration(seconds, &duration))
            return -3;
        row->time.duration = duration;
        row->position = HLS_NOT_SELECTED;
    }
    if (first == 0)
        return 0;

    int32_t pending_map = -1;
    int32_t media = 0;
    int32_t emitted = 0;
    int64_t elapsed = 0;
    for (int32_t index = 0; index < count; ++index) {
        hls_projection_row *row = rows + index;
        const int64_t duration = row->time.duration;
        if (duration < 0) {
            pending_map = index;
            continue;
        }
        ++media;
        if (media >= first && media <= last) {
            if (initialize != 0 && pending_map >= 0) {
                if (emitted == max_references)
                    return MPD_HLS_CAPACITY;
                rows[pending_map].position = HLS_SELECTED_MAP;
                pending_map = -1;
                ++emitted;
            }
            if (emitted == max_references)
                return MPD_HLS_CAPACITY;
            row->position = elapsed;
            ++emitted;
        }
        if (duration > INT64_MAX - elapsed)
            return -3;
        elapsed += duration;
    }
    return emitted;
}
