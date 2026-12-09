#include "mpd-hls-remote.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char requested[] = "https://entry.example/master";
static const char master_url[] = "https://cdn.example/masters/index.m3u8";
static const char skip_url[] = "https://cdn.example/masters/skip.m3u8";
static const char bad_url[] = "https://cdn.example/masters/missing.m3u8";
static const char media_url[] = "https://cdn.example/masters/videos/play.m3u8";
static const char final_url[] = "https://assets.example/media/child.m3u8";
static const char master[] =
    "#EXTM3U\n#EXT-X-DEFINE:NAME=\"sub\",VALUE=\"videos\"\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000\nskip.m3u8\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=4000\nmissing.m3u8\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=8000\n{$sub}/play.m3u8\n";
static const char child[] =
    "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-DEFINE:IMPORT=\"sub\"\n"
    "#EXTINF:4,\n{$sub}/segment.ts\n#EXT-X-ENDLIST\n";
static const char direct[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n# comment {$literal}\n#EXTINF:4,\nsegment.ts\n";

typedef struct {
    int32_t opens, closes, selections, results;
    bool direct, fetch_all;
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

static int32_t open_playlist(void *context, mpd_hls_live_text url, mpd_hls_loaded_playlist *result)
{
    test_state *state = context;
    if (++state->opens == 1) {
        assert(same(url, requested));
        *result = state->direct ? (mpd_hls_loaded_playlist){text(direct), text(final_url)}
            : (mpd_hls_loaded_playlist){text(master), text(master_url)};
        return 0;
    }
    if (state->fetch_all && state->opens == 2) {
        assert(same(url, skip_url) && state->closes == 0);
        *result = (mpd_hls_loaded_playlist){text(child), text(final_url)};
        return 0;
    }
    const int32_t position = state->opens - state->fetch_all;
    switch (position) {
    case 2:
        assert(same(url, bad_url) && state->closes == state->fetch_all);
        return -99;
    case 3:
        assert(same(url, media_url) && state->closes == state->fetch_all);
        *result = (mpd_hls_loaded_playlist){text(child), text(final_url)};
        return 0;
    }
    assert(false);
    return -99;
}

static void close_playlist(void *context, const mpd_hls_loaded_playlist *playlist)
{
    test_state *state = context;
    const bool closing_master = !state->direct && (same(playlist->effective_url, master_url));
    assert(!closing_master || state->closes == state->opens - (state->opens > 1 ? 2 : 1));
    assert(closing_master || same(playlist->effective_url, final_url));
    ++state->closes;
}

static int32_t select_tracks(void *context, const mpd_hls_streamed_master *playlist,
    const mpd_hls_url_workspace *urls, uint8_t *selected)
{
    test_state *state = context;
    assert(playlist->document.playlist.track_count == 3 && playlist->document.url_count == 3 && urls->rows);
    assert(state->opens == 1 && !selected[0] && !selected[1] && !selected[2]);
    selected[1] = selected[2] = 1;
    ++state->selections;
    return 0;
}

static int32_t receive_media(void *context, int32_t track, mpd_hls_live_text url, int32_t status,
    const mpd_hls_compact_snapshot *snapshot)
{
    test_state *state = context;
    const int32_t expected_track = state->direct ? -1 : state->results + !state->fetch_all;
    assert(track == expected_track);
    ++state->results;
    if (track == 1) {
        assert(same(url, bad_url) && status == -99 && !snapshot);
        return 0;
    }

    assert(same(url, final_url));
    assert(status == 0 && snapshot && snapshot->media.segment_count == 1);
    uint8_t output[128];
    mpd_hls_live_segment row;
    const int32_t length = mpd_hls_write_compact_media_row_utf8(snapshot, false, 0, &row, output, sizeof output);
    const char *expected = state->direct ? "https://assets.example/media/segment.ts"
        : "https://assets.example/media/videos/segment.ts";
    assert(length > 0 && same((mpd_hls_live_text){output, length}, expected));
    return 0;
}

int main(void)
{
    mpd_hls_streamed_master_ref tracks[3];
    mpd_hls_resolved_url urls[3];
    uint8_t url_text[256], child_url[128], selected[3], expanded[512];
    mpd_hls_line lines[2];
    variable_token tokens[2];
    variable_edit_utf8 edits[1];
    mpd_hls_variable master_variable, child_variable;
    const mpd_hls_variable_workspace master_work = {.lines = lines, .line_capacity = 2,
        .tokens = tokens, .token_capacity = 2, .edits = edits, .edit_capacity = 1,
        .variables = &master_variable, .variable_capacity = 1, .expanded = expanded,
        .expanded_capacity = sizeof expanded};
    const mpd_hls_variable_workspace child_work = {.variables = &child_variable, .variable_capacity = 1};
    mpd_hls_line segment;
    mpd_hls_compact_run run;
    uint8_t media_bytes[256], line[128];
    const mpd_hls_remote_workspace workspace = {.tracks = tracks, .track_capacity = 3,
        .urls = {urls, 3, url_text, sizeof url_text}, .selected = selected, .selected_capacity = 3,
        .child_url = child_url, .child_url_capacity = sizeof child_url, .master_expansion = &master_work,
        .media = {.media = {.bytes = media_bytes, .byte_capacity = sizeof media_bytes},
            .segments = {.urls = &segment, .runs = &run, .capacity = 1, .url_capacity = 1, .run_capacity = 1},
            .expansion = &child_work, .line = line, .line_capacity = sizeof line}};
    test_state state = {0};
    const mpd_hls_playlist_loader loader = {&state, open_playlist, close_playlist};
    const mpd_hls_remote_visitor visitor = {&state, select_tracks, receive_media};
    assert(mpd_hls_parse_url_utf8((const uint8_t *)requested, sizeof requested - 1, true,
        &loader, &workspace, &visitor) == 0);
    assert(state.opens == 3 && state.closes == 2 && state.selections == 1 && state.results == 2);

    state = (test_state){0};
    assert(mpd_hls_parse_url_utf8((const uint8_t *)requested, sizeof requested - 1, false,
        &loader, &workspace, &visitor) == 0);
    assert(state.opens == 1 && state.closes == 1 && state.selections == 1 && state.results == 0);

    state = (test_state){.fetch_all = true};
    mpd_hls_remote_visitor all = visitor;
    all.select = NULL;
    assert(mpd_hls_parse_url_utf8((const uint8_t *)requested, sizeof requested - 1, true,
        &loader, &workspace, &all) == 0);
    assert(state.opens == 4 && state.closes == 3 && state.selections == 0 && state.results == 3);

    state = (test_state){.direct = true};
    mpd_hls_remote_workspace plain = workspace;
    plain.media.expansion = NULL;
    assert(mpd_hls_parse_url_utf8((const uint8_t *)requested, sizeof requested - 1, false,
        &loader, &plain, &visitor) == 0);
    assert(state.opens == 1 && state.closes == 1 && state.selections == 0 && state.results == 1);
    puts("Remote HLS follows selected playlists, effective URLs, imports and release lifetimes");
}
