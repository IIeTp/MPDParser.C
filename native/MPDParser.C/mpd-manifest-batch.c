#include "mpd-manifest-batch.h"
#include <stdatomic.h>
#include <stddef.h>

#if defined(_WIN32)
// The freestanding DLL imports only these thread operations from Kernel32.
typedef void *worker_handle;
typedef unsigned long (__stdcall *thread_entry)(void *);
__declspec(dllimport) void *__stdcall CreateThread(void *, size_t, thread_entry, void *, unsigned long, unsigned long *);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void *, unsigned long);
__declspec(dllimport) int __stdcall CloseHandle(void *);
#else
#include <pthread.h>
typedef pthread_t worker_handle;
#endif

typedef struct {
    mpd_manifest_request *requests;
    uint32_t count;
    _Atomic(uint32_t) next;
} manifest_batch;

typedef struct {
    manifest_batch *batch;
    uint32_t first;
    worker_handle handle;
} manifest_worker;

static int32_t read_manifest(const mpd_manifest_request *r)
{
    switch (r->kind) {
    case MPD_MANIFEST_DASH:
        return mpd_dash_read_snapshot_utf8(r->source, r->length, r->dash.max_items,
            r->dash.workspace, r->dash.previous, r->dash.result);
    case MPD_MANIFEST_DASH_SPARSE:
        return mpd_dash_read_sparse_snapshot_utf8(r->source, r->length, r->dash.max_items,
            r->dash.workspace, r->dash.previous, r->dash.result);
    case MPD_MANIFEST_HLS_MASTER:
        return mpd_hls_read_streamed_master_utf8(r->source, r->length, r->effective_url, r->url_length,
            r->master.tracks, r->master.track_capacity, r->master.urls, r->master.result);
    case MPD_MANIFEST_HLS_MEDIA:
        return mpd_hls_read_compact_media_utf8(r->source, r->length, r->effective_url, r->url_length,
            r->media.previous, r->media.workspace, r->media.result);
    case MPD_MANIFEST_HLS_PACKED:
        return mpd_hls_read_packed_media_utf8(r->source, r->length, r->effective_url, r->url_length,
            r->media.previous, r->media.workspace, r->media.storage, r->media.result);
    default:
        return MPD_MANIFEST_INVALID;
    }
}

static void drain_batch(manifest_batch *batch, uint32_t index)
{
    // Each worker owns its first slot. Take the rest as workers finish.
    // Thread creation and join publish the inputs and results. The atomic
    // only assigns indices, bounded by INT32_MAX plus the worker count.
    while (index < batch->count) {
        mpd_manifest_request *request = &batch->requests[index];
        request->status = read_manifest(request);
        index = atomic_fetch_add_explicit(&batch->next, 1, memory_order_relaxed);
    }
}

#if defined(_WIN32)
static unsigned long __stdcall run_worker(void *arg)
#else
static void *run_worker(void *arg)
#endif
{
    manifest_worker *worker = arg;
    drain_batch(worker->batch, worker->first);
    return 0;
}

static bool start_worker(manifest_worker *worker)
{
#if defined(_WIN32)
    worker->handle = CreateThread(NULL, 0, run_worker, worker, 0, NULL);
    return worker->handle != NULL;
#else
    return pthread_create(&worker->handle, NULL, run_worker, worker) == 0;
#endif
}

static void join_worker(worker_handle handle)
{
#if defined(_WIN32)
    WaitForSingleObject(handle, 0xffffffffUL);
    CloseHandle(handle);
#else
    pthread_join(handle, NULL);
#endif
}

int32_t mpd_read_manifest_batch_utf8(mpd_manifest_request *requests, int32_t count, int32_t max_workers)
{
    if (count < 0 || (count && !requests) || max_workers <= 0)
        return MPD_MANIFEST_INVALID;
    if (!count)
        return 0;
    int32_t limit = max_workers < count ? max_workers : count;
    if (limit == 1) {
        for (int32_t i = 0; i < count; ++i)
            requests[i].status = read_manifest(requests + i);
        return 1;
    }
    if (limit > MPD_MANIFEST_MAX_WORKERS)
        limit = MPD_MANIFEST_MAX_WORKERS;
    manifest_batch batch = {.requests = requests, .count = (uint32_t)count, .next = (uint32_t)limit};
    manifest_worker workers[MPD_MANIFEST_MAX_WORKERS - 1];
    int32_t started = 1;
    for (; started < limit; ++started) {
        manifest_worker *worker = &workers[started - 1];
        worker->batch = &batch;
        worker->first = (uint32_t)started;
        if (!start_worker(worker))
            break;
    }
    // The caller handles any reserved slots whose threads failed to start.
    for (int32_t i = started; i < limit; ++i)
        requests[i].status = read_manifest(requests + i);
    drain_batch(&batch, 0);
    for (int32_t i = 0; i < started - 1; ++i)
        join_worker(workers[i].handle);
    return started;
}
