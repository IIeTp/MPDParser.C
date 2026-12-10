#ifndef MPD_HLS_RESOLVED_H
#define MPD_HLS_RESOLVED_H

#include "mpd-hls-document.h"
#include "mpd-hls-live.h"

enum {
    MPD_HLS_URL_TRACK, MPD_HLS_URL_MEDIA, MPD_HLS_URL_KEY, MPD_HLS_URL_PART,
    MPD_HLS_URL_PRELOAD, MPD_HLS_URL_RENDITION_REPORT, MPD_HLS_URL_SESSION_DATA
};

typedef struct {
    int32_t kind;
    int32_t source_index; // Track, media row or event index according to kind.
    mpd_hls_line url;     // Span in the workspace's URL bytes.
} mpd_hls_resolved_url;

typedef struct {
    mpd_hls_resolved_url *rows;
    int32_t row_capacity;
    uint8_t *bytes;
    int32_t byte_capacity;
} mpd_hls_url_workspace;

typedef struct {
    mpd_hls_document playlist;
    int32_t url_count;
    int32_t url_bytes;
} mpd_hls_resolved_document;

// Writes a full URL, or measures it with output NULL and capacity zero.
// The destination must be disjoint from both input spans. No NUL is appended.
int32_t mpd_hls_write_prefixed_url_utf8(mpd_hls_live_text prefix, mpd_hls_live_text url,
    uint8_t *output, int32_t capacity);


typedef struct {
    int32_t events, tracks, urls, text_bytes;
} mpd_hls_master_storage;

typedef struct {
    int32_t event_index;
    mpd_hls_line uri;
} mpd_hls_master_track_ref;

// Exact caller-owned capacities for an already expanded UTF-8 master and the
// given effective URL. Applies the same normalized prefixed URL storage as the reader.
int32_t mpd_hls_measure_master_storage_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_master_storage *result);

typedef struct {
    mpd_hls_master_track_ref track;
    int32_t attributes_line_start;
} mpd_hls_streamed_master_ref;

typedef struct {
    mpd_hls_resolved_document document;
    const mpd_hls_streamed_master_ref *tracks;
    mpd_hls_live_text url_prefix;
} mpd_hls_streamed_master;

// Reads an expanded master without retaining its raw event array. Use the
// tracks, urls and text_bytes values from mpd_hls_measure_master_storage_utf8.
// The document still reports event_count, and source indices retain their
// original meaning. Keep the source, track table and URL workspace alive.
// With urls NULL, retain only the track table and raw URI slices. With tracks
// and urls both NULL and track_capacity zero, return just the counts.
int32_t mpd_hls_read_streamed_master_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_streamed_master_ref *tracks, int32_t track_capacity,
    const mpd_hls_url_workspace *urls, mpd_hls_streamed_master *result);

// Optional attributes receives the declaring event. Its value_start is the
// origin for the attribute slices in result.
int32_t mpd_hls_streamed_master_track(const mpd_hls_streamed_master *master, int32_t ordinal,
    mpd_hls_event *attributes, mpd_hls_master_track *result);
#endif
