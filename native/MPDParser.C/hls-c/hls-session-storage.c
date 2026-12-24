#include "hls-session-internal.h"
#include "mpd_hls.h"
#include "../mpd-bytes.h"
#include "../mpd-url-internal.h"

#include <stdckdint.h>

void *hls_session_array(hls_session_arena *arena, int32_t count, size_t width)
{
    if (count == 0 || arena->failed)
        return NULL;
    size_t bytes;
    if (count < 0 || ckd_mul(&bytes, count, width) || ckd_add(&bytes, bytes, sizeof(hls_session_block))) {
        arena->failed = true;
        return NULL;
    }
    hls_session_block *block = arena->allocator->allocate(arena->allocator->context, bytes);
    if (!block) {
        arena->failed = true;
        return NULL;
    }
    block->next = arena->blocks;
    arena->blocks = block;
    return block + 1;
}

void hls_session_clear(hls_session_arena *arena)
{
    const mpd_hls_session_allocator *allocator = arena->allocator;
    for (hls_session_block *block = arena->blocks; block;) {
        hls_session_block *next = block->next;
        allocator->release(allocator->context, block);
        block = next;
    }
    arena->blocks = NULL;
    arena->failed = false;
}

mpd_hls_live_text hls_session_copy(hls_session_arena *arena, mpd_hls_live_text text)
{
    uint8_t *copy = hls_session_array(arena, text.length, 1);
    if (copy)
        __builtin_memcpy(copy, text.bytes, (size_t)text.length);
    return (mpd_hls_live_text){copy, text.length};
}

bool hls_session_absolute(mpd_hls_live_text url)
{
    return url.bytes && url.length > 0 && mpd_url_has_scheme((mpd_url_span){url.bytes, (size_t)url.length});
}

bool hls_session_same(mpd_hls_live_text a, mpd_hls_live_text b)
{
    return a.length == b.length && (a.length == 0 || mpd_bytes_equal(a.bytes, b.bytes, (size_t)a.length));
}

static bool valid_response(mpd_hls_loaded_playlist response, int32_t max_bytes)
{
    return response.body.bytes && response.body.length > 0 && response.body.length <= max_bytes &&
        hls_session_absolute(response.effective_url);
}

static int32_t expand_playlist(hls_session_arena *scratch, hls_session_arena *output, mpd_hls_loaded_playlist response,
    const hls_session_catalog *catalog, int32_t max_bytes, mpd_hls_expansion *result, const mpd_hls_variable **variables)
{
    mpd_hls_variable local[16];
    mpd_hls_variable_options options = {
        .effective_url = response.effective_url.bytes, .effective_url_length = response.effective_url.length,
        .master_variables = catalog ? catalog->variables : NULL,
        .master_variable_count = catalog ? catalog->variable_count : 0, .max_expanded_bytes = max_bytes
    };
    mpd_hls_expansion_requirements size;
    int32_t status = mpd_hls_measure_expansion_utf8(response.body.bytes, response.body.length, &options,
        local, sizeof local / sizeof *local, &size);
    if (status == MPD_HLS_CAPACITY) {
        const int32_t capacity = size.variables;
        mpd_hls_variable *larger = hls_session_array(scratch, capacity, sizeof(*larger));
        if (!larger)
            return MPD_HLS_CAPACITY;
        status = mpd_hls_measure_expansion_utf8(response.body.bytes, response.body.length, &options, larger, capacity, &size);
    }
    if (status != 0)
        return status;
    if (size.edits == 0 && (!variables || size.variables == 0)) {
        *result = (mpd_hls_expansion){response.body.bytes, response.body.length, 0};
        return 0;
    }
    mpd_hls_variable_workspace work = {
        .lines = hls_session_array(scratch, size.lines, sizeof(mpd_hls_line)), .line_capacity = size.lines,
        .tokens = hls_session_array(scratch, size.tokens, sizeof(variable_token)), .token_capacity = size.tokens,
        .edits = hls_session_array(scratch, size.edits, sizeof(variable_edit_utf8)), .edit_capacity = size.edits,
        .variables = hls_session_array(output, size.variables, sizeof(mpd_hls_variable)), .variable_capacity = size.variables,
        .query_values = hls_session_array(output, size.query_bytes, 1), .query_capacity = size.query_bytes,
        .expanded = hls_session_array(output, size.expanded_bytes, 1), .expanded_capacity = size.expanded_bytes
    };
    if (scratch->failed || output->failed)
        return MPD_HLS_CAPACITY;
    if (variables)
        *variables = work.variables;
    return mpd_hls_expand_with_context_utf8(response.body.bytes, response.body.length, &options, &work, result);
}

static int32_t read_master(hls_session_catalog *catalog, hls_session_arena *scratch,
    mpd_hls_loaded_playlist response, int32_t max_bytes)
{
    response.body = hls_session_copy(&catalog->arena, response.body);
    response.effective_url = catalog->view.effective_url;
    if (catalog->arena.failed)
        return MPD_HLS_CAPACITY;
    mpd_hls_expansion input;
    int32_t status = expand_playlist(scratch, &catalog->arena, response, NULL, max_bytes, &input, &catalog->variables);
    if (status != 0)
        return status;
    catalog->variable_count = input.variable_count;
    const mpd_hls_live_text base = response.effective_url;
    mpd_hls_master_storage measured;
    status = mpd_hls_measure_master_storage_utf8(input.source, input.source_length, base.bytes, base.length, &measured);
    if (status != 0)
        return status;
    const int32_t count = measured.tracks;
    mpd_hls_streamed_master_ref *tracks = hls_session_array(&catalog->arena, count, sizeof(*tracks));
    mpd_hls_source_group *groups = hls_session_array(&catalog->arena, count, sizeof(*groups));
    mpd_hls_source_ref *sources = hls_session_array(&catalog->arena, count, sizeof(*sources));
    mpd_hls_source_scratch *group_scratch = hls_session_array(scratch, count, sizeof(*group_scratch));
    if (catalog->arena.failed || scratch->failed)
        return MPD_HLS_CAPACITY;
    status = mpd_hls_read_streamed_master_utf8(input.source, input.source_length, base.bytes, base.length,
        tracks, count, NULL, &catalog->master);
    if (status != 0)
        return status;
    status = mpd_hls_group_yandex_sources_utf8(&catalog->master, NULL, base, groups, sources, group_scratch, count);
    if (status < 0)
        return status;
    catalog->view.master = &catalog->master;
    catalog->view.groups = groups;
    catalog->view.sources = sources;
    catalog->view.source_count = count;
    catalog->view.track_count = status;
    catalog->active_sources = hls_session_array(&catalog->arena, status, sizeof(int32_t));
    catalog->templates = hls_session_array(&catalog->arena, status, sizeof(*catalog->templates));
    if (catalog->arena.failed)
        return MPD_HLS_CAPACITY;
    for (int32_t i = 0; i < status; ++i)
        catalog->active_sources[i] = groups[i].first_source;
    const int32_t bytes = mpd_hls_prepare_source_urls_utf8(&catalog->master, base, groups, status, NULL, NULL, 0);
    if (bytes < 0)
        return bytes;
    uint8_t *shared = hls_session_array(&catalog->arena, bytes, 1);
    if (catalog->arena.failed)
        return MPD_HLS_CAPACITY;
    status = mpd_hls_prepare_source_urls_utf8(&catalog->master, base, groups, status, catalog->templates, shared, bytes);
    if (status < 0)
        return status;
    catalog->url_templates = (mpd_hls_live_text){shared, status};
    return 0;
}

int32_t hls_session_read_catalog(const mpd_hls_session_allocator *allocator,
    mpd_hls_loaded_playlist response, int32_t max_bytes, hls_session_catalog **result)
{
    *result = NULL;
    if (!valid_response(response, max_bytes))
        return MPD_HLS_INVALID;
    const int32_t type = mpd_classify_hls_playlist_utf8(response.body.bytes, response.body.length,
        MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER);
    if (!(type & MPD_HLS_CLASSIFY_HEADER))
        return MPD_HLS_INVALID;
    hls_session_arena retain = {.allocator = allocator}, scratch = {.allocator = allocator};
    hls_session_catalog *catalog = hls_session_array(&retain, 1, sizeof(*catalog));
    if (!catalog)
        return MPD_HLS_CAPACITY;
    *catalog = (hls_session_catalog){.arena = retain};
    catalog->view.effective_url = hls_session_copy(&catalog->arena, response.effective_url);
    int32_t status = 0;
    if (catalog->arena.failed) {
        status = MPD_HLS_CAPACITY;
    } else if (type & MPD_HLS_CLASSIFY_MASTER) {
        status = read_master(catalog, &scratch, response, max_bytes);
    } else {
        static const mpd_hls_source_group group = {0, 1};
        static const mpd_hls_source_ref source = {0, -1, -1};
        catalog->view.track_count = catalog->view.source_count = 1;
        catalog->view.groups = &group;
        catalog->view.sources = &source;
    }
    hls_session_clear(&scratch);
    if (status == 0) {
        *result = catalog;
    } else {
        retain = catalog->arena;
        hls_session_clear(&retain);
    }
    return status;
}

static mpd_hls_compact_rows_buffer allocate_rows(hls_session_arena *arena, int32_t count,
    int32_t urls, int32_t runs)
{
    return (mpd_hls_compact_rows_buffer){
        .urls = hls_session_array(arena, urls, sizeof(mpd_hls_line)), .url_capacity = urls,
        .runs = hls_session_array(arena, runs, sizeof(mpd_hls_compact_run)), .run_capacity = runs,
        .capacity = count
    };
}

static int32_t read_media(hls_session_media *media, hls_session_arena *scratch,
    const hls_session_catalog *catalog, mpd_hls_loaded_playlist response, int32_t max_bytes)
{
    mpd_hls_expansion input;
    int32_t status = expand_playlist(scratch, scratch, response, catalog, max_bytes, &input, NULL);
    if (status != 0)
        return status;
    const mpd_hls_live_text url = media->effective_url;
    mpd_hls_packed_media_storage plan;
    status = mpd_hls_measure_packed_media_with_ranges_utf8(input.source, input.source_length,
        url.bytes, url.length, NULL, NULL, &plan);
    if (status != 0)
        return status;
    const mpd_hls_media_storage *size = &plan.media;
    hls_session_arena *arena = &media->arena;
    const mpd_hls_compact_workspace workspace = {
        .media = {
            .maps = hls_session_array(arena, size->rows.maps, sizeof(mpd_hls_live_map)), .map_capacity = size->rows.maps,
            .keys = hls_session_array(arena, size->rows.keys, sizeof(mpd_hls_live_key)), .key_capacity = size->rows.keys,
            .declarations = hls_session_array(arena, size->rows.declarations, sizeof(mpd_hls_live_declaration)),
            .declaration_capacity = size->rows.declarations,
            .bytes = hls_session_array(arena, size->text_bytes, 1), .byte_capacity = size->text_bytes
        },
        .segments = allocate_rows(arena, size->rows.segments, size->segment_urls, size->segment_runs),
        .parts = allocate_rows(arena, size->rows.parts, size->part_urls, size->part_runs)
    };
    if (arena->failed)
        return MPD_HLS_CAPACITY;
    return mpd_hls_read_packed_media_utf8(input.source, input.source_length, url.bytes, url.length,
        NULL, &workspace, &plan, &media->snapshot);
}

static uint64_t media_ttl(const mpd_hls_session_options *options, const mpd_hls_live_snapshot *media)
{
    if (options->media_ttl_ms != UINT64_MAX)
        return options->media_ttl_ms;
    if (media->flags & MPD_HLS_LIVE_ENDLIST)
        return options->catalog_ttl_ms;
    const int32_t target = media->target_duration > 0 ? media->target_duration : 1;
    if (media->part_target > 0 && media->part_target <= target) {
        const uint64_t milliseconds = (uint64_t)(1000.0 * media->part_target);
        return milliseconds ? milliseconds : 1;
    }
    return (uint64_t)(uint32_t)target * 500;
}

int32_t hls_session_read_media(const mpd_hls_session_allocator *allocator, const hls_session_catalog *catalog,
    mpd_hls_live_text request, mpd_hls_loaded_playlist response, const mpd_hls_session_options *options,
    uint64_t now, hls_session_media **result)
{
    *result = NULL;
    if (!valid_response(response, options->max_manifest_bytes))
        return MPD_HLS_INVALID;
    hls_session_arena retain = {.allocator = allocator}, scratch = {.allocator = allocator};
    hls_session_media *media = hls_session_array(&retain, 1, sizeof(*media));
    if (!media)
        return MPD_HLS_CAPACITY;
    *media = (hls_session_media){.arena = retain, .loaded_ms = now, .refs = 1};
    media->request_url = hls_session_copy(&media->arena, request);
    media->effective_url = hls_session_same(request, response.effective_url)
        ? media->request_url : hls_session_copy(&media->arena, response.effective_url);
    const int32_t status = media->arena.failed ? MPD_HLS_CAPACITY
        : read_media(media, &scratch, catalog, response, options->max_manifest_bytes);
    hls_session_clear(&scratch);
    if (status == 0) {
        media->ttl_ms = media_ttl(options, &media->snapshot.media);
        *result = media;
    } else {
        hls_session_drop_media(media);
    }
    return status;
}

void hls_session_drop_media(hls_session_media *media)
{
    if (media && --media->refs == 0) {
        hls_session_arena arena = media->arena;
        hls_session_clear(&arena);
    }
}

int32_t hls_session_url(const hls_session_catalog *catalog, hls_session_arena *arena, int32_t source,
    mpd_hls_live_text root, mpd_hls_live_text *result)
{
    if (!catalog->view.master) {
        *result = root;
        return 0;
    }
    const mpd_hls_source_url_template *entry = catalog->templates + catalog->view.sources[source].group;
    const int32_t bytes = mpd_hls_write_source_url_utf8(&catalog->master, catalog->view.effective_url,
        source, entry, catalog->url_templates, NULL, 0);
    if (bytes <= 0)
        return bytes < 0 ? bytes : MPD_HLS_INVALID;
    uint8_t *output = hls_session_array(arena, bytes, 1);
    if (!output)
        return MPD_HLS_CAPACITY;
    const int32_t status = mpd_hls_write_source_url_utf8(&catalog->master, catalog->view.effective_url,
        source, entry, catalog->url_templates, output, bytes);
    if (status != bytes)
        return status < 0 ? status : MPD_HLS_INVALID;
    *result = (mpd_hls_live_text){output, bytes};
    return 0;
}

bool hls_session_embedded(const hls_session_catalog *catalog, int32_t source)
{
    if (!catalog->view.master || catalog->master.tracks[source].track.uri.length != 0)
        return false;
    mpd_hls_master_track track;
    return mpd_hls_streamed_master_track(&catalog->master, source, NULL, &track) == 0 && track.kind == MPD_HLS_EVENT_MEDIA;
}

typedef struct {
    const mpd_hls_session_position *position;
    double start;
    int32_t found;
} segment_search;

static bool find_segment(void *context, int32_t ordinal, const mpd_hls_live_segment *row,
    const uint8_t *url, int32_t url_bytes)
{
    (void)url;
    (void)url_bytes;
    segment_search *search = context;
    const mpd_hls_session_position *position = search->position;
    const double end = search->start + row->duration;
    if (!(row->flags & MPD_HLS_LIVE_GAP) && position->discontinuity == row->discontinuity) {
        const bool matched = position->utc_ticks >= 0
            ? row->program_date_time >= 0 && position->utc_ticks >= row->program_date_time &&
                (double)(position->utc_ticks - row->program_date_time) < row->duration * 10000000.0
            : position->seconds >= search->start && position->seconds < end;
        if (matched) {
            search->found = ordinal;
            return false;
        }
    }
    search->start = end;
    return true;
}

int32_t hls_session_find_segment(const hls_session_media *media, const mpd_hls_session_position *position)
{
    const mpd_hls_live_text vod = {(const uint8_t *)"VOD", 3};
    if (!position || (position->utc_ticks < 0 && !hls_session_same(media->snapshot.media.playlist_type, vod)))
        return -1;
    segment_search search = {.position = position, .found = -1};
    mpd_hls_visit_compact_media_rows_utf8(&media->snapshot, false, 0, media->snapshot.media.segment_count,
        NULL, 0, true, find_segment, &search);
    return search.found;
}
