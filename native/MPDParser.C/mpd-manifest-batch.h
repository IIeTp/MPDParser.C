#ifndef MPD_MANIFEST_BATCH_H
#define MPD_MANIFEST_BATCH_H

#include "mpd-dash-live.h"
#include "mpd-hls-compact.h"

enum {
    MPD_MANIFEST_DASH,
    MPD_MANIFEST_DASH_SPARSE,
    MPD_MANIFEST_HLS_MASTER,
    MPD_MANIFEST_HLS_MEDIA,
    MPD_MANIFEST_HLS_PACKED
};

enum { MPD_MANIFEST_INVALID = -1, MPD_MANIFEST_MAX_WORKERS = 32 };

typedef struct {
    const uint8_t *source;
    int32_t length, kind;
    const uint8_t *effective_url; // HLS only.
    int32_t url_length;
    int32_t status; // Written once with the selected reader's return value.
    union {
        struct {
            int32_t max_items;
            const mpd_dash_workspace *workspace;
            const mpd_dash_snapshot *previous;
            mpd_dash_snapshot *result;
        } dash;
        struct {
            mpd_hls_streamed_master_ref *tracks;
            int32_t track_capacity;
            const mpd_hls_url_workspace *urls;
            mpd_hls_streamed_master *result;
        } master;
        struct {
            const mpd_hls_compact_snapshot *previous;
            const mpd_hls_compact_workspace *workspace;
            const mpd_hls_packed_media_storage *storage; // Required for MPD_MANIFEST_HLS_PACKED.
            mpd_hls_compact_snapshot *result;
        } media;
    };
} mpd_manifest_request;

// Read independent manifests and wait for every result. Requests retain their
// order. Use the same input, sizing, lifetime and output rules as for single
// reads. Give each request disjoint writable storage, including scratch and
// results. Shared inputs and previous snapshots must remain immutable. Submit
// dependent updates in a later batch. Log callbacks can run concurrently.
//
// Returns the number of workers used, including the calling thread, or zero
// for an empty batch. The limit is capped at MPD_MANIFEST_MAX_WORKERS. If
// thread creation fails, the available workers finish the batch. A negative
// count, missing nonempty array or nonpositive limit returns MPD_MANIFEST_INVALID
// without processing requests. Inspect each status for parse errors and reuse.
int32_t mpd_read_manifest_batch_utf8(mpd_manifest_request *requests, int32_t count, int32_t max_workers);

#endif
