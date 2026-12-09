#ifndef MPD_HLS_REMOTE_H
#define MPD_HLS_REMOTE_H

#include "mpd-hls-compact.h"
#include "mpd-hls-resolved.h"

enum { MPD_HLS_REMOTE_LOAD_FAILED = -6 };

typedef struct {
    mpd_hls_live_text body;
    mpd_hls_live_text effective_url;
} mpd_hls_loaded_playlist;

typedef struct {
    void *context;
    int32_t (*open)(void *context, mpd_hls_live_text url, mpd_hls_loaded_playlist *result);
    void (*close)(void *context, const mpd_hls_loaded_playlist *playlist);
} mpd_hls_playlist_loader;

typedef struct {
    mpd_hls_streamed_master_ref *tracks;
    int32_t track_capacity;
    mpd_hls_url_workspace urls;
    uint8_t *selected, *child_url;
    int32_t selected_capacity, child_url_capacity;
    const mpd_hls_variable_workspace *master_expansion;
    mpd_hls_compact_workspace media;
} mpd_hls_remote_workspace;

typedef struct {
    void *context;
    int32_t (*select)(void *context, const mpd_hls_streamed_master *master,
        const mpd_hls_url_workspace *urls, uint8_t *selected);
    int32_t (*media)(void *context, int32_t track, mpd_hls_live_text url,
        int32_t status, const mpd_hls_compact_snapshot *snapshot);
} mpd_hls_remote_visitor;

// Load the absolute URL and parse it as an HLS master or media playlist.
// The loader returns zero and stable bytes plus the absolute effective URL,
// or an error. On success the parser calls close if supplied. Root and child
// responses can be open at the same time and must use separate storage.
// With resolve_media_playlists, visit all referenced media playlists. An
// optional selector can limit that set by marking one byte per chosen track
// in the zeroed array of document.playlist.track_count entries. With the
// flag disabled the selector can still inspect the master. Tracks without
// a playlist URL do not cause a request.
// The media callback receives -1 for a root media playlist. A failed
// selected request or parse has a null snapshot and its status in the
// callback. Return zero to continue or a nonzero value to stop and return it.
// A root error is returned directly. All callback views last one callback.
// Keep workspace spans disjoint. Master expansion storage, when needed,
// lives through all children. The media workspace is reused per call.
int32_t mpd_hls_parse_url_utf8(const uint8_t *url, int32_t url_length, bool resolve_media_playlists,
    const mpd_hls_playlist_loader *loader, const mpd_hls_remote_workspace *workspace,
    const mpd_hls_remote_visitor *visitor);

enum { MPD_HLS_REMOTE_PENDING = 1, MPD_HLS_REMOTE_PARALLEL = 4 };

typedef struct {
    void *context;
    int32_t (*start)(void *context, int32_t slot, mpd_hls_live_text url);
    int32_t (*poll)(void *context, int32_t slot, mpd_hls_loaded_playlist *result);
    void (*close)(void *context, int32_t slot);
} mpd_hls_async_loader;

typedef struct {
    void *context;
    int32_t (*master)(void *context, const mpd_hls_streamed_master *master, const mpd_hls_url_workspace *urls);
    int32_t (*media)(void *context, int32_t track, mpd_hls_live_text url,
        int32_t status, const mpd_hls_compact_snapshot *snapshot);
} mpd_hls_remote_observer;

typedef struct {
    const mpd_hls_async_loader *loader;
    const mpd_hls_remote_workspace *workspace;
    const mpd_hls_remote_observer *observer;
    mpd_hls_streamed_master master;
    mpd_hls_variable_options variables;
    int32_t row[MPD_HLS_REMOTE_PARALLEL], load_status[MPD_HLS_REMOTE_PARALLEL];
    int32_t cursor, first, count;
    bool root_pending;
} mpd_hls_remote_operation;

// Start an asynchronous master or media load. A master loads every track URL.
// Loader start returns zero or a negative error and consumes the URL during
// the call. Poll returns PENDING, a negative error, or zero with a stable
// response. Close releases or cancels every successfully started slot once.
// Slot zero is the root. Slots 1..MPD_HLS_REMOTE_PARALLEL are reused for children.
// Zero-initialize the operation before first use. Keep the operation,
// callbacks and disjoint workspace alive until completion
// or cancel. Only one thread may advance an operation, and its callbacks must
// not reenter it. Workspace selection fields are unused.
// Start/advance return PENDING, zero on completion, or a negative error.
// Results are reported in master order, with -1 for a root media playlist.
// Observer views last one callback. A child failure supplies a null snapshot.
// Return zero to continue or a negative error to stop. Cancel has no callbacks.
int32_t mpd_hls_remote_start_utf8(const uint8_t *url, int32_t url_length, const mpd_hls_async_loader *loader,
    const mpd_hls_remote_workspace *workspace, const mpd_hls_remote_observer *observer,
    mpd_hls_remote_operation *operation);
int32_t mpd_hls_remote_advance(mpd_hls_remote_operation *operation);
void mpd_hls_remote_cancel(mpd_hls_remote_operation *operation);

#endif
