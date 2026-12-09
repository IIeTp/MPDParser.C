#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"
#include "mpd-hls-resolved.h"
#include "mpd-url.h"

static_assert(sizeof(mpd_hls_streamed_master_ref) == 16);

static typeof(&mpd_hls_measure_master_storage_utf8) measure;
static typeof(&mpd_hls_read_streamed_master_utf8) read_streamed;
static typeof(&mpd_hls_streamed_master_track) streamed_track_at;
static typeof(&mpd_scan_hls_events_utf8) scan_events;
static typeof(&mpd_resolve_url_utf8) resolve_url;
static typeof(&mpd_hls_write_prefixed_url_utf8) write_url;

static void *cells(int32_t count, size_t size)
{
    void *result = malloc((size_t)(count ? count : 1) * size);
    assert(result);
    return result;
}

static void check_text(const uint8_t *input, int32_t length, mpd_hls_line slice, const char *expected)
{
    assert(slice.start >= 0 && slice.start <= length && slice.length >= 0 && slice.length <= length - slice.start);
    assert((size_t)slice.length == strlen(expected));
    assert(!memcmp(input + slice.start, expected, (size_t)slice.length));
}

static void check_fields(const uint8_t *input, const mpd_hls_event *event, const mpd_hls_master_track *track, int32_t ordinal)
{
    static const int32_t bandwidths[] = {200000, 300000, 80000};
    const hls_master_fields *fields = &track->attributes;
    if (ordinal < 3) {
        const int32_t kind = ordinal == 2 ? MPD_HLS_EVENT_I_FRAME_STREAM_INF : MPD_HLS_EVENT_STREAM_INF;
        assert(track->kind == kind && fields->bandwidth == bandwidths[ordinal]);
        assert(fields->flags == (ordinal == 0 ? MPD_HLS_MASTER_BANDWIDTH | MPD_HLS_MASTER_RESOLUTION |
            MPD_HLS_MASTER_FRAME_RATE : MPD_HLS_MASTER_BANDWIDTH));
        if (ordinal == 0)
            assert(fields->width == 640 && fields->height == 360 && fields->frame_rate == 60);
        return;
    }

    const uint8_t *attributes = input + event->value_start;
    const int32_t length = event->value_length;
    const mpd_hls_line *slices = fields->fields;
    assert(track->kind == MPD_HLS_EVENT_MEDIA && fields->rendition_type == MPD_HLS_RENDITION_AUDIO);
    check_text(attributes, length, slices[MPD_HLS_RENDITION_TYPE], "AUDIO");
    check_text(attributes, length, slices[MPD_HLS_RENDITION_GROUP_ID], "g");
    if (ordinal == 3) {
        assert(fields->flags == (MPD_HLS_MASTER_DEFAULT | MPD_HLS_MASTER_AUTOSELECT));
        check_text(attributes, length, slices[MPD_HLS_RENDITION_NAME], "Fran\xc3\xa7" "ais");
        check_text(attributes, length, slices[MPD_HLS_RENDITION_URI], "aud.m3u8");
        check_text(attributes, length, slices[MPD_HLS_RENDITION_LANGUAGE], "fr");
        check_text(attributes, length, slices[MPD_HLS_RENDITION_CHANNELS], "2");
    } else {
        assert(fields->flags == 0 && track->uri.length == 0);
        check_text(attributes, length, slices[MPD_HLS_RENDITION_NAME], "Absent");
    }
}

static void check_url(const mpd_hls_streamed_master *master, const mpd_hls_url_workspace *urls,
    int32_t ordinal, int32_t kind, int32_t source_index, const uint8_t *expected, int32_t length)
{
    uint8_t text[2048];
    assert(ordinal >= 0 && ordinal < master->document.url_count);
    const mpd_hls_resolved_url row = urls->rows[ordinal];
    assert(row.kind == kind && row.source_index == source_index && length > 0 && length <= (int32_t)sizeof text);
    const int32_t stored = row.url.length < 0 ? ~row.url.length : row.url.length;
    assert(row.url.start >= 0 && row.url.start <= master->document.url_bytes &&
        stored >= 0 && stored <= master->document.url_bytes - row.url.start);
    assert(write_url(master->url_prefix, (mpd_hls_live_text){urls->bytes + row.url.start, row.url.length},
        text, sizeof text) == length);
    assert(!memcmp(text, expected, (size_t)length));
}

static void check_master(const uint8_t *input, int32_t length, int32_t tracks, int32_t urls, bool auxiliary)
{
    static const uint8_t base[] = "https://cdn.test/live/master.m3u8?x=5";
    const int32_t base_length = (int32_t)sizeof base - 1;
    mpd_hls_master_storage need;
    assert(measure(input, length, base, base_length, &need) == 0);
    assert(need.tracks == tracks && need.urls == urls);
    mpd_hls_event *events = cells(need.events, sizeof *events);
    mpd_hls_streamed_master_ref *streamed_tracks = cells(need.tracks, sizeof *streamed_tracks);
    mpd_hls_resolved_url *streamed_urls = cells(need.urls, sizeof *streamed_urls);
    uint8_t *streamed_bytes = cells(need.text_bytes, 1);

    const uint64_t event_count = scan_events(input, length, 0, events, need.events, MPD_HLS_SCAN_MASTER, NULL);
    assert((int32_t)(uint32_t)event_count == need.events);
    mpd_hls_url_workspace streamed_url = {
        .rows = streamed_urls, .row_capacity = need.urls, .bytes = streamed_bytes, .byte_capacity = need.text_bytes
    };
    mpd_hls_streamed_master streamed;
    assert(read_streamed(input, length, base, base_length, streamed_tracks, need.tracks, &streamed_url, &streamed) == 0);
    assert(streamed.document.playlist.source == input && streamed.document.playlist.source_length == length &&
        streamed.document.playlist.event_count == need.events && streamed.document.playlist.track_count == need.tracks &&
        streamed.document.url_count == need.urls && streamed.document.url_bytes == need.text_bytes);
    if (tracks == 2850)
        assert((size_t)need.tracks * sizeof *streamed_tracks + (size_t)need.urls * sizeof *streamed_urls +
            (size_t)need.text_bytes < 100000);
    int32_t url_ordinal = 0, previous_event = -1;
    for (int32_t i = 0; i < need.tracks; ++i) {
        mpd_hls_master_track projected;
        mpd_hls_event attributes;
        assert(streamed_track_at(&streamed, i, &attributes, &projected) == 0);
        assert(projected.event_index > previous_event && projected.event_index < need.events);
        previous_event = projected.event_index;
        assert(projected.kind == attributes.kind && !memcmp(&attributes, events + projected.event_index, sizeof attributes));
        const mpd_hls_line uri = projected.uri;
        assert(uri.start >= 0 && uri.start <= length && uri.length >= 0 && uri.length <= length - uri.start);
        const uint8_t *reference = uri.length ? input + uri.start : NULL;
        if (auxiliary)
            check_fields(input, &attributes, &projected, i);
        else
            assert(projected.kind == MPD_HLS_EVENT_STREAM_INF && projected.attributes.bandwidth == i + 1 &&
                projected.attributes.flags == MPD_HLS_MASTER_BANDWIDTH);
        if (reference) {
            uint8_t resolved[2048];
            const int32_t used = resolve_url(base, base_length, reference, uri.length, MPD_URL_HLS, resolved, sizeof resolved);
            check_url(&streamed, &streamed_url, url_ordinal++, MPD_HLS_URL_TRACK, i, resolved, used);
        }
    }
    if (auxiliary) {
        static const uint8_t data[] = "https://cdn.test/live/a.m3u8";
        static const uint8_t key[] = "https://cdn.test/live/k.bin";
        assert(url_ordinal + 2 == need.urls);
        const int32_t data_event = streamed_urls[url_ordinal].source_index;
        const int32_t key_event = streamed_urls[url_ordinal + 1].source_index;
        assert(data_event >= 0 && key_event > data_event && key_event < need.events);
        assert(events[data_event].kind == MPD_HLS_EVENT_OTHER && events[key_event].kind == MPD_HLS_EVENT_SESSION_KEY);
        check_url(&streamed, &streamed_url, url_ordinal++, MPD_HLS_URL_SESSION_DATA, data_event, data, sizeof data - 1);
        check_url(&streamed, &streamed_url, url_ordinal++, MPD_HLS_URL_KEY, key_event, key, sizeof key - 1);
    }
    assert(url_ordinal == need.urls);
    mpd_hls_master_track row;
    assert(streamed_track_at(&streamed, -1, NULL, &row) == MPD_HLS_INVALID);
    assert(streamed_track_at(&streamed, need.tracks, NULL, &row) == MPD_HLS_INVALID);
    if (need.tracks != 0) {
        assert(read_streamed(input, length, base, base_length, streamed_tracks, need.tracks - 1,
            &streamed_url, &streamed) == MPD_HLS_CAPACITY);
        assert(streamed.document.playlist.track_count == 0);
    }

    if (need.text_bytes != 0) {
        --streamed_url.byte_capacity;
        assert(read_streamed(input, length, base, base_length, streamed_tracks, need.tracks, &streamed_url,
            &streamed) == MPD_HLS_CAPACITY);
        assert(streamed.document.url_count == 0);
    }
    free(events);
    free(streamed_tracks);
    free(streamed_urls);
    free(streamed_bytes);
}

static void check_large_master(int32_t tracks, bool signed_urls)
{
    char *source = cells(tracks, signed_urls ? 1280 : 64);
    int32_t used = sprintf(source, "#EXTM3U\n");
    for (int32_t i = 0; i < tracks; ++i) {
        used += sprintf(source + used, "#EXT-X-STREAM-INF:BANDWIDTH=%d\n", i + 1);
        if (signed_urls) {
            const char *path = i % 17 == 0 ? "https://other.example.test/hi.m3u8" : "hi.m3u8";
            used += sprintf(source + used, "%s?sig=", path);
            memset(source + used, 'a', 1024);
            used += 1024;
            used += sprintf(source + used, "%d%%2F#x\n", i);
        } else {
            used += sprintf(source + used, "v.m3u8\n");
        }
    }
    check_master((const uint8_t *)source, used, tracks, tracks, false);
    free(source);
}

static void check_auxiliary_order(void)
{
    static const char *const tags[] = {
        "#EXT-X-SESSION-DATA:DATA-ID=\"id\",URI=\"ignored\",URI=\"session\"\n",
        "#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"key\"\n"
    };
    static const uint8_t base[] = "https://cdn.test/live/master.m3u8";
    static const uint8_t key[] = "https://cdn.test/live/key";
    static const uint8_t session[] = "https://cdn.test/live/session";
    static const uint8_t late[] = "https://cdn.test/live/late";
    enum { pairs = 20, rows = pairs + 2 };
    char source[8192];
    int32_t length = sprintf(source, "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\nkey\n");
    int32_t event_indices[pairs];
    int32_t event = 3;
    for (int32_t i = 0; i < pairs; ++i) {
        length += sprintf(source + length, "# comment\n\n  \t%s", tags[i % 2]);
        event_indices[i] = ++event;
        ++event;
    }
    const int32_t late_event = event;
    length += sprintf(source + length, "#EXT-X-STREAM-INF:BANDWIDTH=2\nlate\n");
    event += 2;
    const uint8_t *input = (const uint8_t *)source;
    mpd_hls_master_storage need;
    assert(measure(input, length, base, sizeof base - 1, &need) == 0);
    assert(need.tracks == 2 && need.events == event && need.urls == rows);
    uint8_t *bytes = cells(need.text_bytes, 1);
    mpd_hls_streamed_master_ref tracks[2];
    mpd_hls_resolved_url urls[rows];
    const mpd_hls_url_workspace workspace = {urls, rows, bytes, need.text_bytes};
    mpd_hls_streamed_master master;
    assert(read_streamed(input, length, base, sizeof base - 1, tracks, 2, &workspace, &master) == 0);
    assert(master.document.url_bytes == need.text_bytes);
    check_url(&master, &workspace, 0, MPD_HLS_URL_TRACK, 0, key, sizeof key - 1);
    assert(tracks[1].track.event_index == late_event);
    check_url(&master, &workspace, 1, MPD_HLS_URL_TRACK, 1, late, sizeof late - 1);
    for (int32_t i = 0; i < pairs; ++i) {
        if (i % 2)
            check_url(&master, &workspace, i + 2, MPD_HLS_URL_KEY, event_indices[i], key, sizeof key - 1);
        else
            check_url(&master, &workspace, i + 2, MPD_HLS_URL_SESSION_DATA, event_indices[i], session,
                sizeof session - 1);
    }
    free(bytes);
}

static void check_first_url_prefix(void)
{
    static const uint8_t base[] = "https://cdn.test/live/master.m3u8";
    static const char directory[] = "https://cdn.test/live/";
    static const uint8_t next_url[] = "https://cdn.test/live/b.m3u8";
    const struct {
        const char *reference, *expected;
        bool second, reuse;
    } cases[] = {
        {"a.m3u8", "https://cdn.test/live/a.m3u8", false, false},
        {"sub/a.m3u8", "https://cdn.test/live/sub/a.m3u8", true, true},
        {"sub/%61.m3u8?x=%61", "https://cdn.test/live/sub/a.m3u8?x=%61", true, true},
        {"https://foreign.test/a.m3u8", "https://foreign.test/a.m3u8", true, false},
        {"https://cdn.test/live/a.m3u8", "https://cdn.test/live/a.m3u8", true, true},
        {"../a.m3u8", "https://cdn.test/a.m3u8", true, false}
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        uint8_t input[256];
        const int32_t length = sprintf((char *)input, "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\n%s\n%s",
            cases[i].reference, cases[i].second ? "#EXT-X-STREAM-INF:BANDWIDTH=2\nb.m3u8\n" : "");
        const int32_t first_size = (int32_t)strlen(cases[i].expected);
        const int32_t tail_size = cases[i].second ? (int32_t)(sizeof next_url - sizeof directory) : 0;
        const int32_t own_prefix = cases[i].second && !cases[i].reuse ? (int32_t)sizeof directory - 1 : 0;
        mpd_hls_master_storage plan;
        assert(measure(input, length, base, sizeof base - 1, &plan) == 0);
        assert(plan.text_bytes == first_size + tail_size + own_prefix);
        assert(plan.tracks == 1 + cases[i].second && plan.urls == plan.tracks);
        mpd_hls_streamed_master_ref tracks[2];
        mpd_hls_resolved_url rows[2];
        uint8_t owned[128];
        mpd_hls_url_workspace work = {.rows = rows, .row_capacity = plan.urls,
            .bytes = owned, .byte_capacity = plan.text_bytes};
        mpd_hls_streamed_master view;
        --work.byte_capacity;
        assert(read_streamed(input, length, base, sizeof base - 1, tracks, plan.tracks, &work, &view) == MPD_HLS_CAPACITY);
        ++work.byte_capacity;
        assert(read_streamed(input, length, base, sizeof base - 1, tracks, plan.tracks, &work, &view) == 0);
        assert(view.document.url_bytes == plan.text_bytes);
        check_url(&view, &work, 0, MPD_HLS_URL_TRACK, 0, (const uint8_t *)cases[i].expected, first_size);
        if (cases[i].second) {
            assert(view.url_prefix.length == (int32_t)sizeof directory - 1 &&
                view.url_prefix.bytes == owned + (cases[i].reuse ? 0 : first_size + tail_size));
            check_url(&view, &work, 1, MPD_HLS_URL_TRACK, 1, next_url, sizeof next_url - 1);
        } else {
            assert(view.url_prefix.bytes == NULL && view.url_prefix.length == 0);
        }
    }
}

int test_main(int argc, test_path_char **argv)
{
    if (argc != 2)
        return 2;
    test_library library = test_library_open(argv[1]);
    if (!library)
        return 2;
    measure = (typeof(measure))test_library_symbol(library, "mpd_hls_measure_master_storage_utf8");
    read_streamed = (typeof(read_streamed))test_library_symbol(library, "mpd_hls_read_streamed_master_utf8");
    streamed_track_at = (typeof(streamed_track_at))test_library_symbol(library, "mpd_hls_streamed_master_track");
    scan_events = (typeof(scan_events))test_library_symbol(library, "mpd_scan_hls_events_utf8");
    resolve_url = (typeof(resolve_url))test_library_symbol(library, "mpd_resolve_url_utf8");
    write_url = (typeof(write_url))test_library_symbol(library, "mpd_hls_write_prefixed_url_utf8");
    if (!measure || !read_streamed || !streamed_track_at || !scan_events || !resolve_url || !write_url) {
        fputs("Streamed master API unavailable.\n", stderr);
        return 1;
    }
    check_first_url_prefix();

    static const char header[] = "\xef\xbb\xbf#EXTM3U\r\n"
        "#EXT-X-SESSION-DATA:DATA-ID=\"x\",URI=\"a.m3u8\"\r\n";
    static const char body[] = "#EXT-X-STREAM-INF:BANDWIDTH=200000,RESOLUTION=640x360,FRAME-RATE=60\r\n"
        "\r\n#comment\r\n../v%20a.m3u8?sig=a%2Fb\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=300000\r\n../v%20a.m3u8?sig=a%2Fb\r\n"
        "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=80000,URI=\"ifr.m3u8\"\r\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"g\",NAME=\"Fran\xc3\xa7" "ais\",URI=\"aud.m3u8\","
        "LANGUAGE=\"fr\",CHANNELS=\"2\",DEFAULT=YES,AUTOSELECT=YES\r\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"g\",NAME=\"Absent\"\r\n"
        "#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"k.bin\"\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1\r\n";
    uint8_t input[1024];
    memcpy(input, header, sizeof header - 1);
    size_t length = sizeof header - 1;
    for (int i = 0; i < 61; ++i) {
        memcpy(input + length, "#c\n", 3);
        length += 3;
    }
    memcpy(input + length, body, sizeof body - 1);
    length += sizeof body - 1;
    check_master(input, (int32_t)length, 5, 6, true);

    static const uint8_t no_urls[] = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\n";
    check_master(no_urls, sizeof no_urls - 1, 0, 0, false);

    static const uint8_t bad[] = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\n\xf0.m3u8\n";
    mpd_hls_master_storage invalid;
    assert(measure(bad, sizeof bad - 1, NULL, 0, &invalid) == MPD_HLS_INVALID);
    assert(invalid.events == 0 && invalid.text_bytes == 0);
    check_large_master(2850, false);
    check_large_master(1025, true);
    check_auxiliary_order();
    puts("HLS streamed master storage and projection passed");
    return 0;
}
