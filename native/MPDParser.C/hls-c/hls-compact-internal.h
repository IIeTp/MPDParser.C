#ifndef MPD_HLS_COMPACT_INTERNAL_H
#define MPD_HLS_COMPACT_INTERNAL_H

#include "../mpd-hls-compact.h"

// The caller checks the row capacity before resolving URLs or writing a row.
int32_t hls_compact_append(mpd_hls_compact_rows *rows, const mpd_hls_compact_rows_buffer *buffer,
    const mpd_hls_live_segment *row, mpd_hls_live_text prefix);
int32_t hls_compact_run_index(const mpd_hls_compact_rows *rows, int32_t ordinal);
bool hls_compact_at(const mpd_hls_compact_rows *rows, int32_t ordinal, const mpd_hls_compact_span *span,
    mpd_hls_live_segment *row);
// The caller passes a nonempty lane created by the current read.
bool hls_compact_last(const mpd_hls_compact_rows *rows, mpd_hls_live_segment *row);

const mpd_hls_compact_rows *hls_compact_find_rows(const mpd_hls_compact_snapshot *snapshot, bool part,
    int32_t *ordinal, const mpd_hls_compact_span **span);
int32_t hls_compact_write_row_url(const mpd_hls_compact_rows *rows, int32_t ordinal, uint8_t *output, int32_t capacity);

#endif
