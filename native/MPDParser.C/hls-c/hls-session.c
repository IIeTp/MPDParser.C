#include "hls-session-internal.h"
#include "mpd_hls.h"
#include "../mpd-log-internal.h"

typedef enum { idle, loading_catalog, loading_media, trying_alternative } session_activity;

typedef struct {
    mpd_hls_live_text url;
    hls_session_media *media;
    int32_t source;
} session_job;

struct mpd_hls_session {
    mpd_hls_async_loader loader;
    mpd_hls_session_allocator allocator;
    mpd_hls_session_options options;
    hls_session_arena permanent, request;
    mpd_hls_live_text root;
    hls_session_catalog *catalog;
    hls_session_media **cache;
    session_activity activity;
    session_job *jobs;
    mpd_hls_session_result *results;
    int32_t *result_jobs;
    int32_t result_count, job_count, next_job;
    int32_t slots[MPD_HLS_REMOTE_PARALLEL];
    int32_t retry_next, retry_error;
    bool has_position, single_retry;
    mpd_hls_session_position position;
};

static uint64_t remaining(uint64_t loaded, uint64_t ttl, uint64_t now)
{
    const uint64_t elapsed = now > loaded ? now - loaded : 0;
    return ttl == UINT64_MAX ? ttl : elapsed < ttl ? ttl - elapsed : 0;
}

static void clear_request(mpd_hls_session *session)
{
    for (int32_t i = 0; i < session->job_count; ++i)
        hls_session_drop_media(session->jobs[i].media);
    hls_session_clear(&session->request);
    session->jobs = NULL;
    session->results = NULL;
    session->result_jobs = NULL;
    session->result_count = session->job_count = session->next_job = 0;
}

void mpd_hls_session_cancel(mpd_hls_session *session)
{
    if (!session)
        return;
    if (session->activity == loading_catalog)
        session->loader.close(session->loader.context, 0);
    for (int32_t i = 0; i < session->options.max_parallel_loads; ++i) {
        if (session->slots[i]) {
            session->loader.close(session->loader.context, i + 1);
            session->slots[i] = 0;
        }
    }
    session->activity = idle;
    clear_request(session);
}

static void clear_catalog(mpd_hls_session *session)
{
    for (int32_t i = 0; i < session->options.max_cached_playlists; ++i) {
        hls_session_drop_media(session->cache[i]);
        session->cache[i] = NULL;
    }
    if (session->catalog) {
        hls_session_arena arena = session->catalog->arena;
        hls_session_clear(&arena);
        session->catalog = NULL;
    }
}

void mpd_hls_session_destroy(mpd_hls_session *session)
{
    if (!session)
        return;
    mpd_hls_session_cancel(session);
    clear_catalog(session);
    hls_session_clear(&session->permanent);
    session->allocator.release(session->allocator.context, session);
}

int32_t mpd_hls_session_create(mpd_hls_live_text url, const mpd_hls_async_loader *loader,
    const mpd_hls_session_allocator *allocator, const mpd_hls_session_options *options, mpd_hls_session **result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = NULL;
    if (!loader || !loader->start || !loader->poll || !loader->close || !allocator || !allocator->allocate ||
        !allocator->release || !hls_session_absolute(url))
        return MPD_HLS_INVALID;
    const mpd_hls_session_options defaults = {300000, UINT64_MAX, MPD_HLS_REMOTE_PARALLEL, 8, 16 * 1024 * 1024};
    if (!options)
        options = &defaults;
    if (!options->catalog_ttl_ms || options->max_parallel_loads <= 0 ||
        options->max_parallel_loads > MPD_HLS_REMOTE_PARALLEL || options->max_cached_playlists < 0 ||
        options->max_manifest_bytes <= 0)
        return MPD_HLS_INVALID;
    mpd_hls_session *session = allocator->allocate(allocator->context, sizeof(*session));
    if (!session)
        return MPD_HLS_CAPACITY;
    *session = (mpd_hls_session){.loader = *loader, .allocator = *allocator, .options = *options};
    session->permanent.allocator = session->request.allocator = &session->allocator;
    session->root = hls_session_copy(&session->permanent, url);
    session->cache = hls_session_array(&session->permanent, options->max_cached_playlists, sizeof(*session->cache));
    if (session->permanent.failed) {
        hls_session_clear(&session->permanent);
        allocator->release(allocator->context, session);
        return MPD_HLS_CAPACITY;
    }
    if (session->cache)
        __builtin_memset(session->cache, 0, (size_t)options->max_cached_playlists * sizeof(*session->cache));
    *result = session;
    return 0;
}

const mpd_hls_session_catalog *mpd_hls_session_get_catalog(const mpd_hls_session *session)
{
    return session && session->catalog ? &session->catalog->view : NULL;
}

uint64_t mpd_hls_session_time_remaining(const mpd_hls_session *session, uint64_t now_ms)
{
    return session && session->catalog ? remaining(session->catalog->view.loaded_ms, session->options.catalog_ttl_ms, now_ms) : 0;
}

static mpd_hls_live_text track_attribute(const hls_session_catalog *catalog, int32_t source, mpd_hls_live_text key)
{
    mpd_hls_master_track track;
    mpd_hls_event event;
    if (mpd_hls_streamed_master_track(&catalog->master, source, &event, &track) != 0)
        return (mpd_hls_live_text){0};
    const uint8_t *text = catalog->master.document.playlist.source + event.value_start;
    const uint8_t *cursor = text;
    mpd_hls_attribute attr;
    while (mpd_hls_next_attribute(text, text + event.value_length, &cursor, &attr)) {
        if (hls_session_same(key, (mpd_hls_live_text){text + attr.key_start, attr.key_length}))
            return (mpd_hls_live_text){text + attr.value_start, attr.value_length};
    }
    return (mpd_hls_live_text){0};
}

int32_t mpd_hls_session_tracks_related(const mpd_hls_session *session, int32_t variant, int32_t rendition)
{
    const mpd_hls_session_catalog *view = mpd_hls_session_get_catalog(session);
    if (!view || (uint32_t)variant >= (uint32_t)view->track_count || (uint32_t)rendition >= (uint32_t)view->track_count)
        return MPD_HLS_INVALID;
    if (!view->master || variant == rendition)
        return 0;
    const hls_session_catalog *catalog = session->catalog;
    for (int32_t r = view->groups[rendition].first_source; r >= 0; r = view->sources[r].next_source) {
        const mpd_hls_live_text type = track_attribute(catalog, r, (mpd_hls_live_text){(const uint8_t *)"TYPE", 4});
        const mpd_hls_live_text group = track_attribute(catalog, r, (mpd_hls_live_text){(const uint8_t *)"GROUP-ID", 8});
        if (!group.length || !type.length)
            continue;
        for (int32_t v = view->groups[variant].first_source; v >= 0; v = view->sources[v].next_source) {
            if (hls_session_same(group, track_attribute(catalog, v, type)))
                return 1;
        }
    }
    return 0;
}

static hls_session_media *cached_media(mpd_hls_session *session, mpd_hls_live_text url, uint64_t now)
{
    for (int32_t i = 0; i < session->options.max_cached_playlists; ++i) {
        hls_session_media *entry = session->cache[i];
        if (!entry || !hls_session_same(url, entry->request_url))
            continue;
        if (!remaining(entry->loaded_ms, entry->ttl_ms, now)) {
            session->cache[i] = NULL;
            hls_session_drop_media(entry);
            return NULL;
        }
        ++entry->refs;
        mpd_log_emit(MPD_LOG_TRACE, "hls.session", "Reusing cached HLS media playlist", 0);
        return entry;
    }
    return NULL;
}

static void store_media(mpd_hls_session *session, hls_session_media *entry)
{
    const int32_t capacity = session->options.max_cached_playlists;
    if (!capacity || !entry->ttl_ms)
        return;
    int32_t empty = -1, oldest = 0;
    for (int32_t i = 0; i < capacity; ++i) {
        const hls_session_media *cached = session->cache[i];
        if (cached == entry)
            return;
        if (cached && hls_session_same(cached->request_url, entry->request_url)) {
            empty = i;
            break;
        }
        if (!cached) {
            empty = i;
        } else if (session->cache[oldest] && cached->loaded_ms < session->cache[oldest]->loaded_ms) {
            oldest = i;
        }
    }
    const int32_t slot = empty >= 0 ? empty : oldest;
    hls_session_drop_media(session->cache[slot]);
    ++entry->refs;
    session->cache[slot] = entry;
}

static int32_t accept_request(const mpd_hls_session *session)
{
    if (!session)
        return MPD_HLS_INVALID;
    return session->activity == idle ? 0 : MPD_HLS_SESSION_BUSY;
}

static int32_t check_generation(const mpd_hls_session *session, uint64_t generation, uint64_t now)
{
    const int32_t status = accept_request(session);
    if (status != 0)
        return status;
    return mpd_hls_session_time_remaining(session, now) && session->catalog->view.generation == generation
        ? 0 : MPD_HLS_SESSION_EXPIRED;
}

static int32_t start(mpd_hls_session *session, int32_t slot, mpd_hls_live_text url)
{
    if (!hls_session_absolute(url))
        return MPD_HLS_INVALID;
    const int32_t status = session->loader.start(session->loader.context, slot, url);
    return status > 0 ? MPD_HLS_INVALID : status;
}

int32_t mpd_hls_session_begin_catalog(mpd_hls_session *session, uint64_t now_ms, bool refresh)
{
    const int32_t ready = accept_request(session);
    if (ready != 0)
        return ready;
    clear_request(session);
    if (!refresh && mpd_hls_session_time_remaining(session, now_ms))
        return 0;
    const int32_t status = start(session, 0, session->root);
    if (status != 0) {
        mpd_log_emit(MPD_LOG_ERROR, "hls.session", "Could not open HLS root playlist", status);
        return status;
    }
    session->activity = loading_catalog;
    return MPD_HLS_REMOTE_PENDING;
}

static int32_t advance_catalog(mpd_hls_session *session, uint64_t now)
{
    mpd_hls_loaded_playlist response = {0};
    int32_t status = session->loader.poll(session->loader.context, 0, &response);
    if (status == MPD_HLS_REMOTE_PENDING)
        return status;
    hls_session_catalog *catalog = NULL;
    if (status == 0)
        status = hls_session_read_catalog(&session->allocator, response, session->options.max_manifest_bytes, &catalog);
    hls_session_media *initial = NULL;
    if (status == 0 && !catalog->view.master)
        status = hls_session_read_media(&session->allocator, catalog, session->root, response, &session->options, now, &initial);
    session->loader.close(session->loader.context, 0);
    session->activity = idle;
    if (status != 0) {
        if (catalog) {
            hls_session_arena arena = catalog->arena;
            hls_session_clear(&arena);
        }
        mpd_log_emit(MPD_LOG_ERROR, "hls.session", "Could not load or parse HLS catalog", status);
        return status < 0 ? status : MPD_HLS_INVALID;
    }
    const uint64_t generation = session->catalog ? session->catalog->view.generation + 1 : 1;
    clear_catalog(session);
    catalog->view.loaded_ms = now;
    catalog->view.generation = generation;
    session->catalog = catalog;
    if (initial) {
        store_media(session, initial);
        hls_session_drop_media(initial);
    }
    mpd_log_values(MPD_LOG_INFO, "hls.session", "Updated HLS catalog",
        "tracks", catalog->view.track_count, "sources", catalog->view.source_count);
    return 0;
}

static int32_t abort_request(mpd_hls_session *session, int32_t status)
{
    mpd_hls_session_cancel(session);
    return status;
}

static bool allocate_request(mpd_hls_session *session, int32_t count)
{
    session->jobs = hls_session_array(&session->request, count, sizeof(*session->jobs));
    session->results = hls_session_array(&session->request, count, sizeof(*session->results));
    session->result_jobs = hls_session_array(&session->request, count, sizeof(*session->result_jobs));
    if (session->request.failed)
        return false;
    session->result_count = count;
    return true;
}

static int32_t active_source(const hls_session_catalog *catalog, int32_t track)
{
    return catalog->active_sources ? catalog->active_sources[track] : 0;
}

static int32_t selected_source(const mpd_hls_session *session, const int32_t *tracks, int32_t count, int32_t track)
{
    const int32_t source = active_source(session->catalog, track);
    if (!hls_session_embedded(session->catalog, source))
        return source;
    int32_t owner = -1;
    for (int32_t i = 0; i < count; ++i) {
        if (mpd_hls_session_tracks_related(session, tracks[i], track) == 1) {
            if (owner >= 0 && owner != tracks[i])
                return MPD_HLS_INVALID;
            owner = tracks[i];
        }
    }
    return owner < 0 ? MPD_HLS_INVALID : active_source(session->catalog, owner);
}

static int32_t add_job(mpd_hls_session *session, int32_t source, uint64_t now, bool refresh)
{
    for (int32_t i = 0; i < session->job_count; ++i)
        if (session->jobs[i].source == source)
            return i;
    mpd_hls_live_text url;
    const int32_t status = hls_session_url(session->catalog, &session->request, source, session->root, &url);
    if (status != 0)
        return status;
    for (int32_t i = 0; i < session->job_count; ++i)
        if (hls_session_same(session->jobs[i].url, url))
            return i;
    const int32_t index = session->job_count++;
    session->jobs[index] = (session_job){url, refresh ? NULL : cached_media(session, url, now), source};
    return index;
}

static int32_t schedule_loads(mpd_hls_session *session)
{
    bool pending = false;
    for (int32_t slot = 0; slot < session->options.max_parallel_loads; ++slot) {
        if (session->slots[slot]) {
            pending = true;
            continue;
        }
        while (session->next_job < session->job_count) {
            const int32_t index = session->next_job++;
            const session_job *job = session->jobs + index;
            if (job->media)
                continue;
            const int32_t status = start(session, slot + 1, job->url);
            if (status != 0) {
                mpd_log_fields(MPD_LOG_ERROR, "hls.session", "Could not open selected HLS playlist", status,
                    "source", job->source, NULL, 0);
                return abort_request(session, status);
            }
            session->slots[slot] = index + 1;
            pending = true;
            break;
        }
    }
    if (pending)
        return MPD_HLS_REMOTE_PENDING;
    for (int32_t i = 0; i < session->job_count; ++i)
        store_media(session, session->jobs[i].media);
    for (int32_t i = 0; i < session->result_count; ++i) {
        const hls_session_media *media = session->jobs[session->result_jobs[i]].media;
        session->results[i].media = &media->snapshot;
        session->results[i].effective_url = media->effective_url;
    }
    session->activity = idle;
    return 0;
}

int32_t mpd_hls_session_begin_load(mpd_hls_session *session, uint64_t generation,
    const int32_t *tracks, int32_t count, uint64_t now_ms, bool refresh)
{
    const int32_t ready = check_generation(session, generation, now_ms);
    if (ready != 0)
        return ready;
    if (count < 0 || (count && !tracks))
        return MPD_HLS_INVALID;
    for (int32_t i = 0; i < count; ++i)
        if ((uint32_t)tracks[i] >= (uint32_t)session->catalog->view.track_count)
            return MPD_HLS_INVALID;
    clear_request(session);
    if (!allocate_request(session, count))
        return abort_request(session, MPD_HLS_CAPACITY);
    for (int32_t i = 0; i < count; ++i) {
        const int32_t source = selected_source(session, tracks, count, tracks[i]);
        if (source < 0)
            return abort_request(session, source);
        const int32_t job = add_job(session, source, now_ms, refresh);
        if (job < 0)
            return abort_request(session, job);
        session->result_jobs[i] = job;
        session->results[i] = (mpd_hls_session_result){.track = tracks[i], .source = source, .segment = -1};
    }
    session->activity = loading_media;
    return schedule_loads(session);
}

static int32_t poll_job(mpd_hls_session *session, int32_t slot, uint64_t now)
{
    mpd_hls_loaded_playlist response = {0};
    int32_t status = session->loader.poll(session->loader.context, slot + 1, &response);
    if (status == MPD_HLS_REMOTE_PENDING)
        return status;
    session_job *job = session->jobs + session->slots[slot] - 1;
    if (status == 0)
        status = hls_session_read_media(&session->allocator, session->catalog, job->url, response,
            &session->options, now, &job->media);
    session->loader.close(session->loader.context, slot + 1);
    session->slots[slot] = 0;
    return status > 0 ? MPD_HLS_INVALID : status;
}

static int32_t finish_retry(mpd_hls_session *session)
{
    hls_session_media *media = session->jobs[0].media;
    mpd_hls_session_result *result = session->results;
    result->media = &media->snapshot;
    result->effective_url = media->effective_url;
    result->segment = hls_session_find_segment(media, session->has_position ? &session->position : NULL);
    store_media(session, media);
    if (!session->has_position || result->segment >= 0) {
        session->catalog->active_sources[result->track] = result->source;
        mpd_log_values(MPD_LOG_INFO, "hls.session", "Switched HLS source",
            "track", result->track, "source", result->source);
    } else {
        mpd_log_values(MPD_LOG_WARNING, "hls.session", "No matching segment on alternate HLS source",
            "track", result->track, "source", result->source);
    }
    session->activity = idle;
    return 0;
}

static int32_t start_alternative(mpd_hls_session *session, uint64_t now)
{
    while (session->retry_next >= 0) {
        mpd_hls_session_result *result = session->results;
        result->source = session->retry_next;
        session->retry_next = session->single_retry ? -1 : session->catalog->view.sources[result->source].next_source;
        mpd_hls_live_text url;
        int32_t status = hls_session_url(session->catalog, &session->request, result->source, session->root, &url);
        if (status == 0) {
            session->jobs[0] = (session_job){url, cached_media(session, url, now), result->source};
            if (session->jobs[0].media)
                return finish_retry(session);
            mpd_log_values(MPD_LOG_WARNING, "hls.session", "Trying alternate HLS source",
                "track", result->track, "source", result->source);
            status = start(session, 1, url);
            if (status == 0) {
                session->slots[0] = 1;
                return MPD_HLS_REMOTE_PENDING;
            }
        }
        session->retry_error = status;
    }
    if (session->retry_error)
        mpd_log_emit(MPD_LOG_ERROR, "hls.session", "All alternate HLS sources failed", session->retry_error);
    return abort_request(session, session->retry_error ? session->retry_error : MPD_HLS_SESSION_NO_ALTERNATIVE);
}

int32_t mpd_hls_session_begin_retry(mpd_hls_session *session, uint64_t generation, int32_t track,
    int32_t failed_source, const mpd_hls_session_position *position, uint64_t now_ms)
{
    const int32_t ready = check_generation(session, generation, now_ms);
    if (ready != 0)
        return ready;
    const mpd_hls_session_catalog *view = &session->catalog->view;
    if ((uint32_t)track >= (uint32_t)view->track_count || (uint32_t)failed_source >= (uint32_t)view->source_count ||
        view->sources[failed_source].group != track || hls_session_embedded(session->catalog, failed_source))
        return MPD_HLS_INVALID;
    clear_request(session);
    if (!allocate_request(session, 1))
        return abort_request(session, MPD_HLS_CAPACITY);
    session->jobs[0] = (session_job){0};
    session->job_count = 1;
    session->results[0] = (mpd_hls_session_result){.track = track, .segment = -1};
    const int32_t active = active_source(session->catalog, track);
    session->single_retry = active != failed_source;
    session->retry_next = session->single_retry ? active : view->sources[failed_source].next_source;
    session->retry_error = 0;
    session->has_position = position != NULL;
    if (position)
        session->position = *position;
    session->activity = trying_alternative;
    return start_alternative(session, now_ms);
}

int32_t mpd_hls_session_advance(mpd_hls_session *session, uint64_t now_ms)
{
    if (!session || session->activity == idle)
        return MPD_HLS_INVALID;
    if (session->activity == loading_catalog)
        return advance_catalog(session, now_ms);
    if (session->activity == trying_alternative) {
        const int32_t status = poll_job(session, 0, now_ms);
        if (status == 0)
            return finish_retry(session);
        if (status == MPD_HLS_REMOTE_PENDING)
            return status;
        session->retry_error = status;
        mpd_log_fields(MPD_LOG_WARNING, "hls.session", "Alternate HLS source failed", status,
            "source", session->results[0].source, NULL, 0);
        return start_alternative(session, now_ms);
    }
    for (int32_t slot = 0; slot < session->options.max_parallel_loads; ++slot) {
        if (!session->slots[slot])
            continue;
        const int32_t source = session->jobs[session->slots[slot] - 1].source;
        const int32_t status = poll_job(session, slot, now_ms);
        if (status < 0) {
            mpd_log_fields(MPD_LOG_ERROR, "hls.session", "Could not load or parse selected HLS playlist", status,
                "source", source, NULL, 0);
            return abort_request(session, status);
        }
    }
    return schedule_loads(session);
}

const mpd_hls_session_result *mpd_hls_session_results(const mpd_hls_session *session, int32_t *count)
{
    const bool ready = session && session->activity == idle;
    if (count)
        *count = ready ? session->result_count : 0;
    return ready ? session->results : NULL;
}
