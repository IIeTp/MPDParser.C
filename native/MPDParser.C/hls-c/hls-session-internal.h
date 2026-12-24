#ifndef HLS_SESSION_INTERNAL_H
#define HLS_SESSION_INTERNAL_H

#include "../mpd-hls-session.h"

typedef union hls_session_block hls_session_block;
union hls_session_block {
    hls_session_block *next;
    max_align_t alignment;
};

typedef struct {
    const mpd_hls_session_allocator *allocator;
    hls_session_block *blocks;
    bool failed;
} hls_session_arena;

typedef struct {
    hls_session_arena arena;
    mpd_hls_session_catalog view;
    mpd_hls_streamed_master master;
    mpd_hls_live_text url_templates;
    mpd_hls_source_url_template *templates;
    const mpd_hls_variable *variables;
    int32_t variable_count;
    int32_t *active_sources;
} hls_session_catalog;

typedef struct {
    hls_session_arena arena;
    mpd_hls_compact_snapshot snapshot;
    mpd_hls_live_text request_url, effective_url;
    uint64_t loaded_ms, ttl_ms;
    uint32_t refs;
} hls_session_media;

void *hls_session_array(hls_session_arena *arena, int32_t count, size_t width);
mpd_hls_live_text hls_session_copy(hls_session_arena *arena, mpd_hls_live_text text);
void hls_session_clear(hls_session_arena *arena);
bool hls_session_absolute(mpd_hls_live_text url);
bool hls_session_same(mpd_hls_live_text a, mpd_hls_live_text b);

int32_t hls_session_read_catalog(const mpd_hls_session_allocator *allocator,
    mpd_hls_loaded_playlist response, int32_t max_bytes, hls_session_catalog **result);
int32_t hls_session_read_media(const mpd_hls_session_allocator *allocator, const hls_session_catalog *catalog,
    mpd_hls_live_text request, mpd_hls_loaded_playlist response, const mpd_hls_session_options *options,
    uint64_t now, hls_session_media **result);
void hls_session_drop_media(hls_session_media *media);
int32_t hls_session_url(const hls_session_catalog *catalog, hls_session_arena *arena, int32_t source,
    mpd_hls_live_text root, mpd_hls_live_text *result);
bool hls_session_embedded(const hls_session_catalog *catalog, int32_t source);
int32_t hls_session_find_segment(const hls_session_media *media, const mpd_hls_session_position *position);

#endif
