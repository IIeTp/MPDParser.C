#include "../mpd-hls-remote.h"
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

static int32_t visit_media(const mpd_hls_loaded_playlist *playlist, int32_t track,
    const mpd_hls_variable_options *variables, const mpd_hls_remote_workspace *work,
    const mpd_hls_remote_visitor *visitor)
{
    mpd_hls_compact_workspace media = work->media;
    if (variables)
        media.variables = variables;
    const mpd_hls_live_text body = playlist->body, url = playlist->effective_url;
    mpd_hls_compact_snapshot snapshot;
    const int32_t status = !media.expansion && has_variables(body) ? MPD_HLS_MEDIA_UNSUPPORTED :
        mpd_hls_read_compact_media_utf8(body.bytes, body.length, url.bytes, url.length, NULL, &media, &snapshot);
    const int32_t reported = visitor->media(visitor->context, track, url, status, status == 0 ? &snapshot : NULL);
    if (reported != 0)
        return reported;
    return track < 0 ? status : 0;
}

static int32_t visit_child(const mpd_hls_playlist_loader *loader, mpd_hls_live_text url, int32_t track,
    const mpd_hls_variable_options *variables, const mpd_hls_remote_workspace *work,
    const mpd_hls_remote_visitor *visitor)
{
    if (!absolute_url(url))
        return visitor->media(visitor->context, track, url, MPD_HLS_INVALID, NULL);
    mpd_hls_loaded_playlist child = {0};
    int32_t status = loader->open(loader->context, url, &child);
    if (status != 0)
        return visitor->media(visitor->context, track, url, status, NULL);
    if (valid_playlist(&child))
        status = visit_media(&child, track, variables, work, visitor);
    else
        status = visitor->media(visitor->context, track, url, MPD_HLS_INVALID, NULL);
    if (loader->close)
        loader->close(loader->context, &child);
    return status;
}

static int32_t visit_master(const mpd_hls_loaded_playlist *root, const mpd_hls_playlist_loader *loader,
    const mpd_hls_remote_workspace *work, const mpd_hls_remote_visitor *visitor, bool resolve_media_playlists)
{
    mpd_hls_live_text body = root->body;
    const mpd_hls_live_text base = root->effective_url;
    mpd_hls_variable_options variables = {
        .max_expanded_bytes = work->media.variables ? work->media.variables->max_expanded_bytes : 0
    };
    if (has_variables(body)) {
        if (!work->master_expansion)
            return MPD_HLS_MEDIA_UNSUPPORTED;
        const mpd_hls_variable_options options = {.effective_url = base.bytes, .effective_url_length = base.length,
            .max_expanded_bytes = variables.max_expanded_bytes};
        mpd_hls_expansion expanded;
        const int32_t status = mpd_hls_expand_with_context_utf8(body.bytes, body.length, &options,
            work->master_expansion, &expanded);
        if (status != 0)
            return status;
        body = (mpd_hls_live_text){expanded.source, expanded.source_length};
        variables.master_variables = work->master_expansion->variables;
        variables.master_variable_count = expanded.variable_count;
    }

    mpd_hls_streamed_master master;
    int32_t status = mpd_hls_read_streamed_master_utf8(body.bytes, body.length, base.bytes, base.length,
        work->tracks, work->track_capacity, &work->urls, &master);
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
        mpd_hls_live_text url = {work->urls.bytes + row->url.start, row->url.length};
        if (url.length < 0) {
            if (!work->child_url || work->child_url_capacity <= 0)
                return MPD_HLS_CAPACITY;
            const int32_t written = mpd_hls_write_prefixed_url_utf8(master.url_prefix, url,
                work->child_url, work->child_url_capacity);
            if (written < 0)
                return written;
            url = (mpd_hls_live_text){work->child_url, written};
        }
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
    if (status != 0)
        return status;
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
    return status;
}
