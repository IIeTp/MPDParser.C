#ifndef MPD_HLS_SESSION_H
#define MPD_HLS_SESSION_H

#include "mpd-hls-alternatives.h"
#include "mpd-hls-remote.h"

#include <stddef.h>

enum {
    MPD_HLS_SESSION_NO_ALTERNATIVE = 2,
    MPD_HLS_SESSION_EXPIRED = -7,
    MPD_HLS_SESSION_BUSY = -8
};

typedef struct mpd_hls_session mpd_hls_session;

typedef struct {
    void *context;
    void *(*allocate)(void *context, size_t bytes);
    void (*release)(void *context, void *memory);
} mpd_hls_session_allocator;

typedef struct {
    uint64_t catalog_ttl_ms; // UINT64_MAX never expires, zero is invalid.
    uint64_t media_ttl_ms;   // UINT64_MAX selects the playlist-based TTL, zero disables caching.
    int32_t max_parallel_loads, max_cached_playlists, max_manifest_bytes;
} mpd_hls_session_options;

typedef struct {
    uint64_t generation, loaded_ms;
    mpd_hls_live_text effective_url;
    const mpd_hls_streamed_master *master; // NULL for a standalone media playlist.
    const mpd_hls_source_group *groups;
    const mpd_hls_source_ref *sources;
    int32_t track_count, source_count;
} mpd_hls_session_catalog;

typedef struct {
    double seconds;
    int32_t discontinuity;
    int64_t utc_ticks; // Negative selects the VOD timeline instead.
} mpd_hls_session_position;

typedef struct {
    int32_t track, source, segment; // segment is -1 without a matching retry position.
    const mpd_hls_compact_snapshot *media;
    mpd_hls_live_text effective_url;
} mpd_hls_session_result;

// Each session is driven by one thread. Use a monotone clock in milliseconds.
// Loader and allocator context must outlive the session and must not reenter it.
// The allocator supplies suitably aligned memory and releases it on destroy.
// A NULL options pointer uses a 5-minute catalog TTL, automatic media TTL,
// four parallel requests, eight cached playlists and a 16 MiB response limit.
int32_t mpd_hls_session_create(mpd_hls_live_text url, const mpd_hls_async_loader *loader,
    const mpd_hls_session_allocator *allocator, const mpd_hls_session_options *options, mpd_hls_session **result);
void mpd_hls_session_destroy(mpd_hls_session *session);
void mpd_hls_session_cancel(mpd_hls_session *session);

// Catalog views remain valid until a successful catalog refresh or destroy.
const mpd_hls_session_catalog *mpd_hls_session_get_catalog(const mpd_hls_session *session);
uint64_t mpd_hls_session_time_remaining(const mpd_hls_session *session, uint64_t now_ms);
// Logical track indices are the indices of catalog.groups. Returns 1 or 0
// for a matching rendition group, or a negative status for invalid indices.
int32_t mpd_hls_session_tracks_related(const mpd_hls_session *session, int32_t variant, int32_t rendition);

// A begin/advance call returns zero on completion, PENDING while transport
// must be polled, or a negative status on error. Retry can also return
// NO_ALTERNATIVE. Refresh bypasses the relevant TTL. Load preserves selection
// order, requests only selected sources and shares embedded playlist results.
int32_t mpd_hls_session_begin_catalog(mpd_hls_session *session, uint64_t now_ms, bool refresh);
int32_t mpd_hls_session_begin_load(mpd_hls_session *session, uint64_t generation,
    const int32_t *tracks, int32_t count, uint64_t now_ms, bool refresh);
int32_t mpd_hls_session_begin_retry(mpd_hls_session *session, uint64_t generation, int32_t track,
    int32_t failed_source, const mpd_hls_session_position *position, uint64_t now_ms);
int32_t mpd_hls_session_advance(mpd_hls_session *session, uint64_t now_ms);

// Borrowed results are available after successful load/retry and remain
// valid until the next accepted begin, cancel or destroy.
const mpd_hls_session_result *mpd_hls_session_results(const mpd_hls_session *session, int32_t *count);

#endif
