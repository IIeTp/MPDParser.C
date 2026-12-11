#include "mpd-hls-session.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEXT(s) (mpd_hls_live_text){(const uint8_t *)(s), sizeof(s) - 1}
#define MASTER_URL "https://strm.yandex.ru/asset/master.m3u8"
#define VIDEO_URL "https://strm.yandex.ru/asset/video.m3u8?sid=x"
#define BACKUP_URL VIDEO_URL "&redundant=1"
#define AUDIO_URL "https://strm.yandex.ru/asset/audio.m3u8"

static const char master[] =
    "#EXTM3U\n#EXT-X-DEFINE:NAME=\"clip\",VALUE=\"test\"\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"embedded\",NAME=\"Main\"\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"other\",NAME=\"Extra\",URI=\"audio.m3u8\"\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,AUDIO=\"embedded\",RESOLUTION=1920x1080\nvideo.m3u8?sid=x\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,AUDIO=\"embedded\",RESOLUTION=1920x1080\nvideo.m3u8?sid=x&redundant=1\n";
static const char video[] =
    "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-DEFINE:IMPORT=\"clip\"\n"
    "#EXT-X-BITRATE:1200\n#EXTINF:4,\n{$clip}.m4s\n#EXT-X-ENDLIST\n";
static const char audio[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\nsound.aac\n";

typedef struct {
    mpd_hls_loaded_playlist response[5];
    bool pending[5], fail_root, fail_audio, fail_allocate;
    int32_t opens, closed, active, peak, allocations;
} fixture;

static bool same(mpd_hls_live_text a, mpd_hls_live_text b)
{
    return a.length == b.length && memcmp(a.bytes, b.bytes, (size_t)a.length) == 0;
}

static int32_t open_playlist(void *data, int32_t slot, mpd_hls_live_text url)
{
    fixture *f = data;
    assert(slot >= 0 && slot < 5 && !f->response[slot].body.bytes);
    if (same(url, TEXT(MASTER_URL))) {
        if (f->fail_root)
            return MPD_HLS_REMOTE_LOAD_FAILED;
        f->response[slot] = (mpd_hls_loaded_playlist){TEXT(master), TEXT(MASTER_URL)};
    } else if (same(url, TEXT(VIDEO_URL))) {
        f->response[slot] = (mpd_hls_loaded_playlist){TEXT(video), TEXT(VIDEO_URL)};
    } else if (same(url, TEXT(BACKUP_URL))) {
        f->response[slot] = (mpd_hls_loaded_playlist){TEXT(video), TEXT("https://backup.test/asset/video.m3u8")};
    } else if (same(url, TEXT(AUDIO_URL))) {
        if (f->fail_audio)
            return MPD_HLS_REMOTE_LOAD_FAILED;
        f->response[slot] = (mpd_hls_loaded_playlist){TEXT(audio), TEXT(AUDIO_URL)};
    } else {
        assert(false);
    }
    f->pending[slot] = true;
    ++f->opens;
    if (++f->active > f->peak)
        f->peak = f->active;
    return 0;
}

static int32_t poll_playlist(void *data, int32_t slot, mpd_hls_loaded_playlist *result)
{
    fixture *f = data;
    assert(f->response[slot].body.bytes);
    if (f->pending[slot]) {
        f->pending[slot] = false;
        return MPD_HLS_REMOTE_PENDING;
    }
    *result = f->response[slot];
    return 0;
}

static void close_playlist(void *data, int32_t slot)
{
    fixture *f = data;
    assert(f->response[slot].body.bytes && f->active > 0);
    f->response[slot] = (mpd_hls_loaded_playlist){0};
    --f->active;
    ++f->closed;
}

static void *allocate(void *data, size_t bytes)
{
    fixture *f = data;
    if (f->fail_allocate)
        return NULL;
    void *result = malloc(bytes);
    if (result)
        ++f->allocations;
    return result;
}

static void release(void *data, void *memory)
{
    fixture *f = data;
    assert(f->allocations > 0 && memory);
    --f->allocations;
    free(memory);
}

static int32_t finish(mpd_hls_session *session, int32_t status, uint64_t now)
{
    for (int i = 0; i < 10 && status == MPD_HLS_REMOTE_PENDING; ++i)
        status = mpd_hls_session_advance(session, now);
    assert(status != MPD_HLS_REMOTE_PENDING);
    return status;
}

int main(void)
{
    fixture f = {0};
    const mpd_hls_async_loader loader = {&f, open_playlist, poll_playlist, close_playlist};
    const mpd_hls_session_allocator allocator = {&f, allocate, release};
    const mpd_hls_session_options options = {10, 2, 2, 2, 4096};
    mpd_hls_session *session;
    assert(mpd_hls_session_create(TEXT(MASTER_URL), &loader, &allocator, &options, &session) == 0);
    assert(finish(session, mpd_hls_session_begin_catalog(session, 0, false), 0) == 0 && f.opens == 1);
    const mpd_hls_session_catalog *catalog = mpd_hls_session_get_catalog(session);
    assert(catalog && catalog->track_count == 3 && catalog->source_count == 4);
    const uint64_t generation = catalog->generation;
    assert(mpd_hls_session_time_remaining(session, 1) == 9);
    assert(mpd_hls_session_tracks_related(session, 2, 0) == 1);
    const int32_t selection[] = {2, 0, 1};
    assert(finish(session, mpd_hls_session_begin_load(session, generation, selection, 3, 0, false), 0) == 0);
    assert(f.opens == 3 && f.peak == 2);
    int32_t count;
    const mpd_hls_session_result *results = mpd_hls_session_results(session, &count);
    assert(results && count == 3 && results[0].media == results[1].media);
    const int32_t failed_source = results[0].source;
    mpd_hls_live_segment row;
    uint8_t url[80];
    assert(mpd_hls_write_compact_media_row_utf8(results[0].media, false, 0, &row, url, sizeof url) > 0);
    assert(mpd_hls_segment_bitrate_kbps(&row) == 1200);
    assert(finish(session, mpd_hls_session_begin_load(session, generation, selection, 3, 1, false), 1) == 0);
    assert(f.opens == 3);

    const mpd_hls_session_position position = {.seconds = 0, .utc_ticks = -1};
    assert(finish(session, mpd_hls_session_begin_retry(session, generation, 2, failed_source, &position, 1), 1) == 0);
    results = mpd_hls_session_results(session, &count);
    assert(count == 1 && results[0].segment == 0 && results[0].source != failed_source);
    assert(same(results[0].effective_url, TEXT("https://backup.test/asset/video.m3u8")));
    assert(finish(session, mpd_hls_session_begin_load(session, generation, selection, 1, 2, false), 2) == 0 && f.opens == 4);
    assert(finish(session, mpd_hls_session_begin_load(session, generation, selection, 1, 3, false), 3) == 0 && f.opens == 5);
    f.fail_audio = true;
    assert(mpd_hls_session_begin_load(session, generation, selection, 3, 4, true) == MPD_HLS_REMOTE_LOAD_FAILED);
    assert(f.active == 0 && f.opens == f.closed);
    f.fail_allocate = true;
    assert(mpd_hls_session_begin_load(session, generation, selection, 1, 4, false) == MPD_HLS_CAPACITY);
    f.fail_allocate = false;
    f.fail_root = true;
    assert(mpd_hls_session_begin_catalog(session, 4, true) == MPD_HLS_REMOTE_LOAD_FAILED);
    assert(mpd_hls_session_get_catalog(session)->generation == generation);
    assert(mpd_hls_session_begin_load(session, generation, selection, 1, 10, false) == MPD_HLS_SESSION_EXPIRED);
    f.fail_root = false;
    assert(mpd_hls_session_begin_catalog(session, 10, false) == MPD_HLS_REMOTE_PENDING);
    mpd_hls_session_cancel(session);
    assert(f.active == 0);
    mpd_hls_session_destroy(session);
    assert(f.opens == f.closed && f.allocations == 0);
    puts("Native HLS session selection, TTL, parallel loads, failover and cancellation passed.");
    return 0;
}
