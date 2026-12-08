#include "mpd_hls_utf8.h"
#include "../mpd-date-time.h"

int32_t mpd_hls_program_date_time_utf8(const uint8_t *source, int32_t length, int64_t *utc_ticks)
{
    if (!source || length < 19 || !utc_ticks)
        return 0;
    const uint8_t *end = source + length;
    mpd_trim_utf8(&source, &end);
    return mpd_parse_iso_timestamp(source, end, false, utc_ticks);
}
