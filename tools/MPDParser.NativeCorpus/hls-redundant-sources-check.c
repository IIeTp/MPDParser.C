#include "mpd-hls-alternatives.h"
#include "mpd-hls-remote.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char provider[] = "https://strm.yandex.ru/movie/master.m3u8";
static const char generic[] = "https://other.example/movie/master.m3u8";
static const char primary_url[] = "https://strm.yandex.ru/movie/video.m3u8?session=s";
static const char alternate_url[] = "https://strm.yandex.ru/movie/video.m3u8?redundant=1&session=s";

static const char master[] =
    "#EXTM3U\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a1\",RESOLUTION=1920x1080\n"
    "video.m3u8?redundant=1&session=s\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a1\",NAME=\"Stereo\",LANGUAGE=\"ru\",CHANNELS=\"2\",URI=\"a0.m3u8?session=s&redundant=1\"\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a1\",NAME=\"Surround\",LANGUAGE=\"ru\",CHANNELS=\"6\",URI=\"a1.m3u8?session=s&redundant=1\"\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a0\",NAME=\"Stereo\",LANGUAGE=\"ru\",CHANNELS=\"2\",URI=\"a0.m3u8?session=s\"\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a0\",NAME=\"Surround\",LANGUAGE=\"ru\",CHANNELS=\"6\",URI=\"a1.m3u8?session=s\"\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a2\",NAME=\"Stereo\",LANGUAGE=\"ru\",CHANNELS=\"2\",URI=\"a0.m3u8?session=s&redundant=2\"\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a0\",RESOLUTION=1920x1080\n"
    "video.m3u8?session=s\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a2\",RESOLUTION=1920x1080\n"
    "video.m3u8?session=s&redundant=2\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a0\",RESOLUTION=1920x1080\n"
    "video.m3u8?session=s&redundant=3\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a0\",RESOLUTION=1920x1080\n"
    "video.m3u8?session=other&redundant=4\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a0\",RESOLUTION=1920x1080\n"
    "video.m3u8?session=s&redundant=5&redundant=6\n"
    "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"s\",NAME=\"English\",LANGUAGE=\"en\",URI=\"sub.m3u8\"\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a0\",RESOLUTION=1920x1080,SUBTITLES=\"s\"\n"
    "video.m3u8?session=s&redundant=7\n"
    "#EXT-X-MEDIA:TYPE=CLOSED-CAPTIONS,GROUP-ID=\"cc\",NAME=\"CC\",INSTREAM-ID=\"CC1\"\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a0\",RESOLUTION=1920x1080\n"
    "https://other.example/movie/video.m3u8?session=s&redundant=1\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=2000000,CODECS=\"avc1.640028,mp4a.40.2\",AUDIO=\"a0\",RESOLUTION=1920x1080\n"
    "https://other.example/movie/video.m3u8?session=s&redundant=2\n";

enum { count = 16 };

static mpd_hls_live_text view(const char *text)
{
    return (mpd_hls_live_text){(const uint8_t *)text, (int32_t)strlen(text)};
}

static void check_sources(const mpd_hls_streamed_master *result, const mpd_hls_url_workspace *urls,
    const mpd_hls_source_ref *sources)
{
    const char *expected[] = {
        alternate_url, primary_url,
        "https://strm.yandex.ru/movie/video.m3u8?session=s&redundant=3"
    };
    const int32_t track[] = {0, 6, 8};
    for (int32_t i = 0; i < 3; ++i) {
        const mpd_hls_resolved_url *row = urls->rows + sources[track[i]].url_index;
        assert(row->source_index == track[i]);
        const mpd_hls_live_text stored = {urls->bytes + row->url.start, row->url.length};
        uint8_t url[128];
        const int32_t length = mpd_hls_write_prefixed_url_utf8(result->url_prefix, stored, url, sizeof(url));
        assert(length == (int32_t)strlen(expected[i]) && memcmp(url, expected[i], (size_t)length) == 0);
    }
}

typedef struct {
    int32_t starts, parses, closes;
    bool pending;
} request_state;

static int32_t start_media(void *context, int32_t slot, mpd_hls_live_text url)
{
    request_state *state = context;
    assert(slot == 0 && state->starts == state->closes && state->starts < 2);
    const mpd_hls_live_text expected = view(state->starts++ == 0 ? primary_url : alternate_url);
    assert(url.length == expected.length && memcmp(url.bytes, expected.bytes, (size_t)url.length) == 0);
    state->pending = true;
    return 0;
}

static int32_t poll_media(void *context, int32_t slot, mpd_hls_loaded_playlist *result)
{
    request_state *state = context;
    assert(slot == 0);
    if (state->pending) {
        state->pending = false;
        return MPD_HLS_REMOTE_PENDING;
    }
    const char *url = state->starts == 1 ? "https://primary.example/level/video.m3u8" :
        "https://backup.example/level/video.m3u8";
    *result = (mpd_hls_loaded_playlist){view("#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\npart.ts\n"), view(url)};
    return 0;
}

static void close_media(void *context, int32_t slot)
{
    request_state *state = context;
    assert(slot == 0);
    ++state->closes;
}

static int32_t observe_media(void *context, int32_t track, mpd_hls_live_text url, int32_t status,
    const mpd_hls_compact_snapshot *media)
{
    request_state *state = context;
    (void)url;
    assert(track == -1 && status == 0 && media && media->media.segment_count == 1);
    const char *expected = state->parses++ == 0 ? "https://primary.example/level/part.ts" :
        "https://backup.example/level/part.ts";
    uint8_t bytes[128];
    mpd_hls_live_segment segment;
    const int32_t length = mpd_hls_write_compact_media_row_utf8(media, false, 0, &segment, bytes, sizeof(bytes));
    assert(length == (int32_t)strlen(expected) && memcmp(expected, bytes, (size_t)length) == 0);
    return 0;
}

static void load_source(const mpd_hls_streamed_master *master, const mpd_hls_url_workspace *urls,
    mpd_hls_source_ref source, request_state *requests)
{
    const mpd_hls_resolved_url *row = urls->rows + source.url_index;
    const mpd_hls_live_text stored = {urls->bytes + row->url.start, row->url.length};
    uint8_t url[128], media_bytes[256];
    const int32_t length = mpd_hls_write_prefixed_url_utf8(master->url_prefix, stored, url, sizeof(url));
    assert(length > 0);
    mpd_hls_line segment;
    mpd_hls_compact_run run;
    const mpd_hls_remote_workspace workspace = {
        .media = {.media = {.bytes = media_bytes, .byte_capacity = sizeof(media_bytes)},
            .segments = {.urls = &segment, .runs = &run, .capacity = 1, .url_capacity = 1, .run_capacity = 1}}};
    const mpd_hls_async_loader loader = {requests, start_media, poll_media, close_media};
    const mpd_hls_remote_observer observer = {.context = requests, .media = observe_media};
    mpd_hls_remote_operation operation = {0};
    assert(mpd_hls_remote_start_utf8(url, length, &loader, &workspace, &observer, &operation) == MPD_HLS_REMOTE_PENDING);
    assert(mpd_hls_remote_advance(&operation) == MPD_HLS_REMOTE_PENDING);
    assert(mpd_hls_remote_advance(&operation) == 0);
}

static void check_catalog(const char *url, bool apply_yandex_rules)
{
    mpd_hls_streamed_master_ref records[count];
    mpd_hls_resolved_url rows[count];
    uint8_t bytes[2048];
    const mpd_hls_url_workspace urls = {rows, count, bytes, sizeof(bytes)};
    const mpd_hls_live_text effective = view(url);
    const mpd_hls_live_text input = view(master);
    mpd_hls_streamed_master result;
    assert(mpd_hls_read_streamed_master_utf8(input.bytes, input.length, effective.bytes, effective.length,
        records, count, &urls, &result) == 0);
    assert(result.document.playlist.track_count == count);

    mpd_hls_source_group groups[count];
    mpd_hls_source_ref sources[count];
    mpd_hls_source_scratch scratch[count];
    assert(mpd_hls_group_yandex_sources_utf8(&result, &urls, effective, groups, sources, scratch, count - 1) ==
        MPD_HLS_CAPACITY);
    const int32_t groups_written = mpd_hls_group_yandex_sources_utf8(&result, &urls, effective,
        groups, sources, scratch, count);
    assert(sources[13].url_index == -1);
    if (!apply_yandex_rules) {
        assert(groups_written == count);
        for (int32_t i = 0; i < count; ++i)
            assert(groups[i].first_source == i && groups[i].source_count == 1 && sources[i].next_source == -1);
        return;
    }
    assert(groups_written == 11);
    assert(groups[0].first_source == 6 && groups[0].source_count == 3);
    assert(sources[6].next_source == 0 && sources[0].next_source == 8 && sources[8].next_source == -1);
    assert(sources[0].group == sources[6].group && sources[6].group == sources[8].group);
    assert(sources[7].group != sources[0].group); // a2 is missing the surround rendition.
    assert(sources[9].group != sources[0].group); // Session query changed.
    assert(sources[10].group != sources[0].group); // Ambiguous redundant parameter.
    assert(sources[12].group != sources[0].group); // This variant adds subtitles.
    assert(sources[14].group != sources[15].group); // Foreign CDN query syntax is opaque.
    assert(sources[3].group == sources[1].group && sources[5].group == sources[1].group);
    assert(sources[4].group == sources[2].group && sources[4].group != sources[3].group);
    check_sources(&result, &urls, sources);

    request_state requests = {0};
    const int32_t first = groups[0].first_source;
    load_source(&result, &urls, sources[first], &requests);
    assert(requests.starts == 1 && requests.parses == 1 && requests.closes == 1);
    // The consumer reports a failed segment and requests the next original source.
    load_source(&result, &urls, sources[sources[first].next_source], &requests);
    assert(requests.starts == 2 && requests.parses == 2 && requests.closes == 2);
}

static void check_in_band_groups(void)
{
    static const char text[] = "#EXTM3U\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"Stereo\",CHANNELS=\"2\"\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"b\",NAME=\"Stereo\",CHANNELS=\"2\"\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"c\",NAME=\"Surround\",CHANNELS=\"6\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2000000,AUDIO=\"a\"\nv.m3u8\n"
        "#EXT-X-STREAM-INF:AUDIO=\"b\",BANDWIDTH=2000000\nv.m3u8?redundant=1\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2000000,AUDIO=\"c\"\nv.m3u8?redundant=2\n";
    enum { tracks = 6 };
    mpd_hls_streamed_master_ref records[tracks];
    mpd_hls_resolved_url rows[tracks];
    uint8_t bytes[256];
    const mpd_hls_url_workspace urls = {rows, tracks, bytes, sizeof(bytes)};
    const mpd_hls_live_text input = view(text), effective = view(provider);
    mpd_hls_streamed_master result;
    assert(mpd_hls_read_streamed_master_utf8(input.bytes, input.length, effective.bytes, effective.length,
        records, tracks, &urls, &result) == 0);
    mpd_hls_source_group groups[tracks];
    mpd_hls_source_ref sources[tracks];
    mpd_hls_source_scratch scratch[tracks];
    assert(mpd_hls_group_yandex_sources_utf8(&result, &urls, effective, groups, sources, scratch, tracks) == 5);
    assert(sources[3].group == sources[4].group && sources[3].group != sources[5].group);
    assert(sources[0].url_index == -1 && sources[1].url_index == -1 && sources[2].url_index == -1);
}

int main(void)
{
    check_catalog(provider, true);
    check_catalog(generic, false);
    check_catalog("https://strm.yandex.ru.evil.example/movie/master.m3u8", false);
    check_in_band_groups();
    puts("Equivalent HLS source alternatives group without changing requests or dropping rendition choices");
}
