#include "../mpd-hls-remote.h"
#include "../mpd-log-internal.h"
#include "../mpd-url-internal.h"
#include "mpd_hls.h"

static_assert(sizeof(mpd_hls_loaded_playlist) == 32 && sizeof(mpd_hls_playlist_loader) == 24 &&
    sizeof(mpd_hls_remote_visitor) == 24, "HLS remote callback ABI");

static bool absolute_url(mpd_hls_live_text url)
{
    return url.bytes && url.length > 0 &&
        mpd_url_has_scheme((mpd_url_span){url.bytes, (size_t)url.length});
}

static bool valid_playlist(const mpd_hls_loaded_playlist *playlist)
{
    return playlist->body.bytes && playlist->body.length > 0 && absolute_url(playlist->effective_url);
}

static int32_t found_variable(void *context, variable_token token)
{
    (void)context;
    (void)token;
    return 1;
}

static bool has_variables(mpd_hls_live_text text)
{
    const uint8_t *cursor = text.bytes, *end = text.bytes + text.length;
    mpd_hls_line line;
    int32_t first;
    while (mpd_hls_next_variable_line_utf8(text.bytes, end, &cursor, &line, &first))
        if (mpd_hls_visit_variable_line_utf8(text.bytes, line, first, found_variable, NULL) > 0)
            return true;
    return false;
}

static int32_t read_media(const mpd_hls_loaded_playlist *playlist,
    const mpd_hls_variable_options *variables, const mpd_hls_remote_workspace *work,
    mpd_hls_compact_snapshot *snapshot)
{
    mpd_hls_compact_workspace media = work->media;
    if (variables)
        media.variables = variables;
    const mpd_hls_live_text body = playlist->body, url = playlist->effective_url;
    if (!media.expansion && has_variables(body))
        return MPD_HLS_MEDIA_UNSUPPORTED;
    return mpd_hls_read_compact_media_utf8(body.bytes, body.length, url.bytes, url.length, NULL, &media, snapshot);
}

static int32_t visit_media(const mpd_hls_loaded_playlist *playlist, int32_t track,
    const mpd_hls_variable_options *variables, const mpd_hls_remote_workspace *work,
    const mpd_hls_remote_visitor *visitor)
{
    mpd_hls_compact_snapshot snapshot;
    const int32_t status = read_media(playlist, variables, work, &snapshot);
    if (status != 0 && track >= 0)
        mpd_log_fields(MPD_LOG_WARNING, "hls.remote", "Could not parse child HLS playlist", status,
            "track", track, NULL, 0);
    const int32_t reported = visitor->media(visitor->context, track, playlist->effective_url, status,
        status == 0 ? &snapshot : NULL);
    if (reported != 0)
        return reported;
    return track < 0 ? status : 0;
}

static int32_t visit_child(const mpd_hls_playlist_loader *loader, mpd_hls_live_text url, int32_t track,
    const mpd_hls_variable_options *variables, const mpd_hls_remote_workspace *work,
    const mpd_hls_remote_visitor *visitor)
{
    if (!absolute_url(url)) {
        mpd_log_fields(MPD_LOG_WARNING, "hls.remote", "Child HLS playlist address is not absolute", MPD_HLS_INVALID,
            "track", track, NULL, 0);
        return visitor->media(visitor->context, track, url, MPD_HLS_INVALID, NULL);
    }
    mpd_hls_loaded_playlist child = {0};
    int32_t status = loader->open(loader->context, url, &child);
    if (status != 0) {
        mpd_log_fields(MPD_LOG_WARNING, "hls.remote", "Could not open child HLS playlist", status, "track", track, NULL, 0);
        return visitor->media(visitor->context, track, url, status, NULL);
    }
    if (valid_playlist(&child))
        status = visit_media(&child, track, variables, work, visitor);
    else {
        mpd_log_fields(MPD_LOG_WARNING, "hls.remote", "Invalid response for child HLS playlist", MPD_HLS_INVALID,
            "track", track, NULL, 0);
        status = visitor->media(visitor->context, track, url, MPD_HLS_INVALID, NULL);
    }
    if (loader->close)
        loader->close(loader->context, &child);
    return status;
}

static int32_t read_master(const mpd_hls_loaded_playlist *root, const mpd_hls_remote_workspace *work,
    mpd_hls_streamed_master *master, mpd_hls_variable_options *variables)
{
    mpd_hls_live_text body = root->body;
    const mpd_hls_live_text base = root->effective_url;
    *variables = (mpd_hls_variable_options){
        .max_expanded_bytes = work->media.variables ? work->media.variables->max_expanded_bytes : 0
    };
    if (has_variables(body)) {
        if (!work->master_expansion)
            return MPD_HLS_MEDIA_UNSUPPORTED;
        const mpd_hls_variable_options options = {.effective_url = base.bytes, .effective_url_length = base.length,
            .max_expanded_bytes = variables->max_expanded_bytes};
        mpd_hls_expansion expanded;
        const int32_t status = mpd_hls_expand_with_context_utf8(body.bytes, body.length, &options,
            work->master_expansion, &expanded);
        if (status != 0)
            return status;
        body = (mpd_hls_live_text){expanded.source, expanded.source_length};
        variables->master_variables = work->master_expansion->variables;
        variables->master_variable_count = expanded.variable_count;
    }

    return mpd_hls_read_streamed_master_utf8(body.bytes, body.length, base.bytes, base.length,
        work->tracks, work->track_capacity, &work->urls, master);
}

static int32_t child_url(const mpd_hls_remote_workspace *work, const mpd_hls_streamed_master *master,
    const mpd_hls_resolved_url *row, mpd_hls_live_text *result)
{
    *result = (mpd_hls_live_text){work->urls.bytes + row->url.start, row->url.length};
    if (result->length >= 0)
        return 0;
    if (!work->child_url || work->child_url_capacity <= 0)
        return MPD_HLS_CAPACITY;
    const int32_t written = mpd_hls_write_prefixed_url_utf8(master->url_prefix, *result,
        work->child_url, work->child_url_capacity);
    if (written < 0)
        return written;
    *result = (mpd_hls_live_text){work->child_url, written};
    return 0;
}

static int32_t visit_master(const mpd_hls_loaded_playlist *root, const mpd_hls_playlist_loader *loader,
    const mpd_hls_remote_workspace *work, const mpd_hls_remote_visitor *visitor, bool resolve_media_playlists)
{
    mpd_hls_streamed_master master;
    mpd_hls_variable_options variables;
    int32_t status = read_master(root, work, &master, &variables);
    if (status != 0)
        return status;

    if (visitor->select) {
        const int32_t count = master.document.playlist.track_count;
        if (count > work->selected_capacity || (count > 0 && !work->selected))
            return MPD_HLS_CAPACITY;
        if (count > 0)
            __builtin_memset(work->selected, 0, (size_t)count);
        status = visitor->select(visitor->context, &master, &work->urls, work->selected);
        if (status != 0)
            return status;
    }
    if (!resolve_media_playlists)
        return 0;

    for (int32_t i = 0; i < master.document.url_count; ++i) {
        const mpd_hls_resolved_url *row = work->urls.rows + i;
        if (row->kind != MPD_HLS_URL_TRACK || (visitor->select && !work->selected[row->source_index]))
            continue;
        if (!visitor->media)
            return MPD_HLS_INVALID;
        mpd_hls_live_text url;
        status = child_url(work, &master, row, &url);
        if (status != 0)
            return status;
        status = visit_child(loader, url, row->source_index, &variables, work, visitor);
        if (status != 0)
            return status;
    }
    return 0;
}

int32_t mpd_hls_parse_url_utf8(const uint8_t *url, int32_t url_length, bool resolve_media_playlists,
    const mpd_hls_playlist_loader *loader, const mpd_hls_remote_workspace *workspace,
    const mpd_hls_remote_visitor *visitor)
{
    const mpd_hls_live_text request = {url, url_length};
    if (!loader || !loader->open || !workspace || !visitor || !absolute_url(request))
        return MPD_HLS_INVALID;

    mpd_hls_loaded_playlist root = {0};
    int32_t status = loader->open(loader->context, request, &root);
    if (status != 0) {
        mpd_log_emit(MPD_LOG_ERROR, "hls.remote", "Load HLS root playlist", status);
        return status;
    }
    status = MPD_HLS_INVALID;
    if (valid_playlist(&root)) {
        const int32_t kind = mpd_classify_hls_playlist_utf8(root.body.bytes, root.body.length,
            MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER);
        if (kind & MPD_HLS_CLASSIFY_HEADER) {
            if (kind & MPD_HLS_CLASSIFY_MASTER)
                status = visit_master(&root, loader, workspace, visitor, resolve_media_playlists);
            else if (visitor->media)
                status = visit_media(&root, -1, NULL, workspace, visitor);
        }
    }
    if (loader->close)
        loader->close(loader->context, &root);
    mpd_log_emit(status == 0 ? MPD_LOG_DEBUG : MPD_LOG_ERROR, "hls.remote", "Read remote HLS playlists", status);
    return status;
}

static int32_t checked_status(int32_t status)
{
    return status > 0 ? MPD_HLS_INVALID : status;
}

int32_t mpd_hls_remote_start_utf8(const uint8_t *url, int32_t url_length, const mpd_hls_async_loader *loader,
    const mpd_hls_remote_workspace *workspace, const mpd_hls_remote_observer *observer,
    mpd_hls_remote_operation *operation)
{
    const mpd_hls_live_text request = {url, url_length};
    if (!operation || operation->loader || !loader || !loader->start || !loader->poll || !loader->close ||
        !workspace || !observer || !observer->media || !absolute_url(request))
        return MPD_HLS_INVALID;
    const int32_t status = loader->start(loader->context, 0, request);
    if (status != 0) {
        mpd_log_emit(MPD_LOG_ERROR, "hls.remote", "Start HLS root request", status);
        return checked_status(status);
    }
    *operation = (mpd_hls_remote_operation){.loader = loader, .workspace = workspace,
        .observer = observer, .root_pending = true};
    mpd_log_emit(MPD_LOG_DEBUG, "hls.remote", "Started HLS root request", 0);
    return MPD_HLS_REMOTE_PENDING;
}

void mpd_hls_remote_cancel(mpd_hls_remote_operation *operation)
{
    if (!operation || !operation->loader)
        return;
    const mpd_hls_async_loader *loader = operation->loader;
    operation->loader = NULL;
    for (int32_t i = 0; i < operation->count; ++i) {
        const int32_t index = (operation->first + i) % MPD_HLS_REMOTE_PARALLEL;
        if (operation->load_status[index] == 0)
            loader->close(loader->context, index + 1);
    }
    loader->close(loader->context, 0);
}

static int32_t end_operation(mpd_hls_remote_operation *operation, int32_t status)
{
    mpd_hls_remote_cancel(operation);
    return mpd_log_result(MPD_LOG_HLS, status, MPD_LOG_DEBUG, "hls.remote", "Remote HLS operation");
}

static int32_t advance_root(mpd_hls_remote_operation *operation)
{
    const mpd_hls_async_loader *loader = operation->loader;
    const mpd_hls_remote_observer *observer = operation->observer;
    mpd_hls_loaded_playlist root = {0};
    int32_t status = loader->poll(loader->context, 0, &root);
    if (status != 0)
        return status == MPD_HLS_REMOTE_PENDING ? status : checked_status(status);
    if (!valid_playlist(&root))
        return MPD_HLS_INVALID;
    const int32_t kind = mpd_classify_hls_playlist_utf8(root.body.bytes, root.body.length,
        MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER);
    if (!(kind & MPD_HLS_CLASSIFY_HEADER))
        return MPD_HLS_INVALID;
    if (!(kind & MPD_HLS_CLASSIFY_MASTER)) {
        mpd_hls_compact_snapshot snapshot;
        status = read_media(&root, NULL, operation->workspace, &snapshot);
        const int32_t reported = observer->media(observer->context, -1, root.effective_url, status,
            status == 0 ? &snapshot : NULL);
        return reported != 0 ? checked_status(reported) : status;
    }
    status = read_master(&root, operation->workspace, &operation->master, &operation->variables);
    if (status != 0)
        return status;
    if (observer->master) {
        status = observer->master(observer->context, &operation->master, &operation->workspace->urls);
        if (status != 0)
            return checked_status(status);
    }
    operation->root_pending = false;
    return MPD_HLS_REMOTE_PENDING;
}

static int32_t start_children(mpd_hls_remote_operation *operation)
{
    const mpd_hls_async_loader *loader = operation->loader;
    const mpd_hls_remote_workspace *work = operation->workspace;
    const int32_t end = operation->master.document.url_count;
    while (operation->count < MPD_HLS_REMOTE_PARALLEL && operation->cursor < end) {
        const int32_t position = operation->cursor++;
        const mpd_hls_resolved_url *row = work->urls.rows + position;
        if (row->kind != MPD_HLS_URL_TRACK)
            continue;
        mpd_hls_live_text url;
        const int32_t status = child_url(work, &operation->master, row, &url);
        if (status != 0)
            return status;
        const int32_t index = (operation->first + operation->count) % MPD_HLS_REMOTE_PARALLEL;
        operation->row[index] = position;
        operation->load_status[index] = absolute_url(url) ?
            checked_status(loader->start(loader->context, index + 1, url)) : MPD_HLS_INVALID;
        if (operation->load_status[index] == 0)
            mpd_log_values(MPD_LOG_DEBUG, "hls.remote", "Opened HLS child request",
                "track", row->source_index, "slot", index + 1);
        ++operation->count;
    }
    return 0;
}

static int32_t advance_child(mpd_hls_remote_operation *operation)
{
    const mpd_hls_async_loader *loader = operation->loader;
    const mpd_hls_remote_workspace *work = operation->workspace;
    const mpd_hls_remote_observer *observer = operation->observer;
    const int32_t index = operation->first;
    const mpd_hls_resolved_url *row = work->urls.rows + operation->row[index];
    mpd_hls_loaded_playlist child = {0};
    int32_t status = operation->load_status[index];
    if (status == 0) {
        status = loader->poll(loader->context, index + 1, &child);
        if (status == MPD_HLS_REMOTE_PENDING)
            return status;
        status = checked_status(status);
    }

    mpd_hls_live_text url;
    mpd_hls_compact_snapshot snapshot;
    if (status == 0 && valid_playlist(&child)) {
        url = child.effective_url;
        status = read_media(&child, &operation->variables, work, &snapshot);
    } else {
        const int32_t rebuilt = child_url(work, &operation->master, row, &url);
        if (rebuilt != 0)
            return rebuilt;
        if (status == 0)
            status = MPD_HLS_INVALID;
    }
    if (status != 0)
        mpd_log_fields(MPD_LOG_WARNING, "hls.remote", "Could not load or parse child HLS playlist", status,
            "track", row->source_index, "slot", index + 1);
    return checked_status(observer->media(observer->context, row->source_index, url, status,
        status == 0 ? &snapshot : NULL));
}

int32_t mpd_hls_remote_advance(mpd_hls_remote_operation *operation)
{
    if (!operation || !operation->loader)
        return MPD_HLS_INVALID;
    const mpd_hls_async_loader *loader = operation->loader;
    if (operation->root_pending) {
        const int32_t status = advance_root(operation);
        if (status != MPD_HLS_REMOTE_PENDING)
            return end_operation(operation, status);
        if (operation->root_pending)
            return status;
    }
    for (;;) {
        int32_t status = start_children(operation);
        if (status != 0 || !operation->count)
            return end_operation(operation, status);
        status = advance_child(operation);
        if (status == MPD_HLS_REMOTE_PENDING)
            return status;
        if (status != 0)
            return end_operation(operation, status);
        if (operation->load_status[operation->first] == 0)
            loader->close(loader->context, operation->first + 1);
        operation->first = (operation->first + 1) % MPD_HLS_REMOTE_PARALLEL;
        --operation->count;
    }
}
