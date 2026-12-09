#include "mpd-hls-remote.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char requested[] = "https://entry.example/master";
static const char master_url[] = "https://cdn.example/master/index.m3u8";
static const char media_url[] = "https://assets.example/media/index.m3u8";
static const char master[] =
    "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=2000\np0.m3u8\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=3000\np1.m3u8\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"audio\",NAME=\"main\",URI=\"p2.m3u8\"\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=4000\np3.m3u8\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=5000\np4.m3u8\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=6000\np5.m3u8\n";
static const char media[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\nsegment.ts\n";

typedef struct {
    bool active[MPD_HLS_REMOTE_PARALLEL + 1], root_ready;
    int32_t track[MPD_HLS_REMOTE_PARALLEL + 1];
    int32_t starts, closes, masters, children;
    unsigned ready;
} test_state;

static mpd_hls_live_text text(const char *string)
{
    return (mpd_hls_live_text){(const uint8_t *)string, (int32_t)strlen(string)};
}

static bool same(mpd_hls_live_text value, const char *expected)
{
    return (size_t)value.length == strlen(expected) &&
        memcmp(value.bytes, expected, (size_t)value.length) == 0;
}

static int32_t start(void *context, int32_t slot, mpd_hls_live_text url)
{
    test_state *state = context;
    assert(slot >= 0 && slot <= MPD_HLS_REMOTE_PARALLEL && !state->active[slot]);
    if (slot == 0) {
        assert(state->starts == 0 && same(url, requested));
    } else {
        char expected[64];
        snprintf(expected, sizeof expected, "https://cdn.example/master/p%d.m3u8", (int)state->starts - 1);
        assert(state->active[0] && state->masters == 1 && same(url, expected));
    }
    state->track[slot] = state->starts++ - 1;
    state->active[slot] = true;
    return 0;
}

static int32_t poll(void *context, int32_t slot, mpd_hls_loaded_playlist *result)
{
    test_state *state = context;
    assert(state->active[slot]);
    if (slot == 0) {
        if (!state->root_ready)
            return MPD_HLS_REMOTE_PENDING;
        *result = (mpd_hls_loaded_playlist){text(master), text(master_url)};
        return 0;
    }
    const int32_t track = state->track[slot];
    if (!(state->ready & (1u << track)))
        return MPD_HLS_REMOTE_PENDING;
    if (track == 2)
        return -99;
    *result = (mpd_hls_loaded_playlist){text(media), text(media_url)};
    return 0;
}

static void close(void *context, int32_t slot)
{
    test_state *state = context;
    assert(state->active[slot]);
    if (slot == 0)
        assert(state->closes + 1 == state->starts);
    state->active[slot] = false;
    ++state->closes;
}

static int32_t see_master(void *context, const mpd_hls_streamed_master *snapshot, const mpd_hls_url_workspace *urls)
{
    test_state *state = context;
    assert(state->starts == 1 && snapshot->document.playlist.track_count == 6 &&
        snapshot->document.url_count == 6 && urls->rows);
    ++state->masters;
    return 0;
}

static int32_t see_media(void *context, int32_t track, mpd_hls_live_text url, int32_t status,
    const mpd_hls_compact_snapshot *snapshot)
{
    test_state *state = context;
    assert(track == state->children++);
    if (track == 2) {
        assert(status == -99 && !snapshot && same(url, "https://cdn.example/master/p2.m3u8"));
        return 0;
    }
    assert(status == 0 && snapshot && snapshot->media.segment_count == 1 && same(url, media_url));
    uint8_t output[128];
    mpd_hls_live_segment row;
    const int32_t length = mpd_hls_write_compact_media_row_utf8(snapshot, false, 0, &row, output, sizeof output);
    assert(length > 0 && same((mpd_hls_live_text){output, length}, "https://assets.example/media/segment.ts"));
    return 0;
}

int main(void)
{
    mpd_hls_streamed_master_ref tracks[6];
    mpd_hls_resolved_url urls[6];
    mpd_hls_line segment;
    mpd_hls_compact_run run;
    uint8_t url_text[256], child_url[128], media_bytes[256];
    const mpd_hls_remote_workspace workspace = {.tracks = tracks, .track_capacity = 6,
        .urls = {urls, 6, url_text, sizeof url_text}, .child_url = child_url, .child_url_capacity = sizeof child_url,
        .media = {.media = {.bytes = media_bytes, .byte_capacity = sizeof media_bytes},
            .segments = {.urls = &segment, .runs = &run, .capacity = 1, .url_capacity = 1, .run_capacity = 1}}};
    test_state state = {0};
    const mpd_hls_async_loader loader = {&state, start, poll, close};
    const mpd_hls_remote_observer observer = {&state, see_master, see_media};
    mpd_hls_remote_operation operation = {0};
    assert(mpd_hls_remote_start_utf8((const uint8_t *)requested, sizeof requested - 1,
        &loader, &workspace, &observer, &operation) == MPD_HLS_REMOTE_PENDING);
    assert(mpd_hls_remote_advance(&operation) == MPD_HLS_REMOTE_PENDING && state.starts == 1);
    state.root_ready = true;
    state.ready = 0x0e; // Three later children finish before track zero.
    assert(mpd_hls_remote_advance(&operation) == MPD_HLS_REMOTE_PENDING);
    assert(state.starts == 5 && state.children == 0 && state.closes == 0);
    state.ready |= 1;
    assert(mpd_hls_remote_advance(&operation) == MPD_HLS_REMOTE_PENDING);
    assert(state.starts == 7 && state.children == 4 && state.closes == 4);
    state.ready = 0x3f;
    assert(mpd_hls_remote_advance(&operation) == 0);
    assert(state.children == 6 && state.closes == state.starts);

    state = (test_state){.root_ready = true};
    assert(mpd_hls_remote_start_utf8((const uint8_t *)requested, sizeof requested - 1,
        &loader, &workspace, &observer, &operation) == MPD_HLS_REMOTE_PENDING);
    assert(mpd_hls_remote_advance(&operation) == MPD_HLS_REMOTE_PENDING && state.starts == 5);
    mpd_hls_remote_cancel(&operation);
    mpd_hls_remote_cancel(&operation);
    assert(state.children == 0 && state.closes == state.starts);
    puts("Asynchronous HLS visits all tracks in order, bounds requests and closes on cancellation");
}
