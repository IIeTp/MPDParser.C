#include <assert.h>
#include "native-test-platform.h"
#include "mpd-hls-compact.h"

typedef struct {
    const uint8_t *bytes;
    int32_t length;
    int32_t reads;
} fixture_source;

typedef struct {
    typeof(&mpd_hls_prepare_media_source_utf8) prepare;
    typeof(&mpd_hls_read_prepared_compact_media_source_utf8) read;
    typeof(&mpd_hls_write_compact_media_row_utf8) write_row;
    typeof(&mpd_hls_write_prefixed_url_utf8) write_url;
} source_api;

static int32_t read_one(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    fixture_source *fixture = context;
    assert(offset >= 0 && capacity > 0);
    if (offset >= fixture->length)
        return 0;
    *output = fixture->bytes[offset];
    ++fixture->reads;
    return 1;
}

static int32_t read_span(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    const fixture_source *fixture = context;
    assert(offset >= 0 && offset < fixture->length && capacity > 0);
    const int32_t available = fixture->length - offset;
    const int32_t read = capacity < available ? capacity : available;
    memcpy(output, fixture->bytes + offset, (size_t)read);
    return read;
}

static void check_url(const source_api *api, mpd_hls_live_text prefix, mpd_hls_live_text url, const char *expected)
{
    uint8_t bytes[64];
    const int32_t length = api->write_url(prefix, url, bytes, sizeof bytes);
    assert(length == (int32_t)strlen(expected));
    assert(memcmp(bytes, expected, (size_t)length) == 0);
}

static void check_rows(const source_api *api, const mpd_hls_compact_snapshot *view)
{
    enum {
        duration = MPD_HLS_LIVE_DURATION_VALID,
        valid = MPD_HLS_LIVE_RANGE_VALID,
        ranged = MPD_HLS_LIVE_HAS_RANGE
    };
    static const struct {
        int64_t start, end;
        int32_t map, key;
        uint32_t flags;
    } expected[] = {
        {40, 48, 0, 0, duration | valid | ranged},
        {48, 56, 0, 0, duration | valid | ranged},
        {0, 0, 1, 1, duration},
        {0, 0, 1, 1, duration | valid},
        {60, 62, 2, -1, duration | valid | ranged}
    };
    static const char expected_url[] = "https://example.test/a/b/clip.mp4";
    assert(view->media.segment_count == 5 && view->media.part_count == 0 && view->media.duration == 20.0);
    for (int32_t i = 0; i < (int32_t)(sizeof expected / sizeof *expected); ++i) {
        uint8_t url[64];
        mpd_hls_live_segment row;
        assert(api->write_row(view, false, i, &row, url, sizeof url) == sizeof expected_url - 1);
        assert(memcmp(expected_url, url, sizeof expected_url - 1) == 0);
        assert(row.sequence == 9 + i && row.duration == 4.0 && row.part_index == -1);
        assert(row.range.start == expected[i].start && row.range.end == expected[i].end);
        assert(row.map == expected[i].map && row.key == expected[i].key && row.flags == expected[i].flags);
    }

    assert(view->media.map_count == 3 && view->media.key_count == 2);
    const mpd_hls_live_text prefix = view->segments.prefix;
    static const int32_t map_keys[] = {0, 1, -1};
    for (int32_t i = 0; i < 3; ++i) {
        const mpd_hls_live_map *map = view->media.maps + i;
        check_url(api, prefix, map->url, "https://example.test/a/b/init.mp4");
        assert(map->key == map_keys[i] && map->range.start == 32 && map->range.end == 48);
    }
    static const char *const key_urls[] = {
        "https://example.test/a/b/clip.mp4", "https://example.test/a/keys/key2.bin"
    };
    for (int32_t i = 0; i < 2; ++i) {
        const mpd_hls_live_key *key = view->media.keys + i;
        const uint8_t iv[16] = {[15] = (uint8_t)(i + 1)};
        check_url(api, prefix, key->fields[MPD_HLS_LIVE_KEY_URI], key_urls[i]);
        assert(key->has_iv == 1 && memcmp(key->iv, iv, sizeof iv) == 0);
    }
}

#define REFILL "# this comment places the next tag or URI in a new small input window...........\n"
#define KEY1 "#EXT-X-KEY:METHOD=AES-128,URI=\"clip.mp4\",IV=0x1\n" REFILL
#define KEY2 "#EXT-X-KEY:METHOD=AES-128,URI=\"../keys/key2.bin\",IV=0x2\n" REFILL
#define MAP "#EXT-X-MAP:URI=\"./init.mp4\",BYTERANGE=\"16@32\"\n" REFILL "#EXTINF:4,\n"
#define URI REFILL "clip.mp4\n"

static void check_refill(const source_api *api)
{
    static const uint8_t text[] = "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-MEDIA-SEQUENCE:9\n#EXT-X-TARGETDURATION:4\n"
        KEY1 MAP "#EXT-X-BYTERANGE:8@40\n" URI
        KEY1 MAP "#EXT-X-BYTERANGE:8\n" URI
        KEY2 MAP "#EXT-X-BYTERANGE:\n" URI
        KEY2 MAP URI
        "#EXT-X-KEY:METHOD=NONE\n" REFILL MAP "#EXT-X-BYTERANGE:2@60\n" URI "#EXT-X-ENDLIST\n";
    static const uint8_t effective_url[] = "https://example.test/a/b/manifest.m3u8?token=t%2Fx#position";
    fixture_source reader = {text, sizeof text - 1, 0};
    uint8_t window[87], retained[256], pending[32];
    mpd_hls_seekable_source input = {
        .read_at = read_one, .context = &reader, .length = sizeof text - 1,
        .window = window, .retained = retained, .pending = pending,
        .window_capacity = sizeof window, .retained_capacity = sizeof retained, .pending_capacity = sizeof pending
    };
    mpd_hls_prepared_media_source prepared;
    assert(api->prepare(&input, effective_url, sizeof effective_url - 1, &prepared) == 0);
    const mpd_hls_media_storage *plan = &prepared.storage;
    mpd_hls_live_map maps[5];
    mpd_hls_live_key keys[5];
    mpd_hls_compact_run runs[5];
    mpd_hls_line urls[5];
    uint8_t text_storage[1024];
    assert(plan->rows.segments == 5 && !plan->rows.parts && !plan->rows.declarations);
    assert((uint32_t)plan->rows.maps <= 5 && (uint32_t)plan->rows.keys <= 5 && (uint32_t)plan->segment_urls <= 5);
    assert((uint32_t)plan->segment_runs <= 5 && (uint32_t)plan->text_bytes <= sizeof text_storage);
    const mpd_hls_compact_workspace workspace = {
        .media = {.maps = maps, .map_capacity = plan->rows.maps, .keys = keys, .key_capacity = plan->rows.keys,
            .bytes = text_storage, .byte_capacity = plan->text_bytes},
        .segments = {.runs = runs, .run_capacity = plan->segment_runs, .urls = urls,
            .url_capacity = plan->segment_urls, .capacity = plan->rows.segments}
    };
    mpd_hls_compact_snapshot view;
    assert(api->read(&prepared, &workspace, &view) == 0 && reader.reads > reader.length);
    test_clear_bytes(window, sizeof window);
    test_clear_bytes(retained, sizeof retained);
    test_clear_bytes(pending, sizeof pending);
    check_rows(api, &view);

    --reader.length;
    assert(api->read(&prepared, &workspace, &view) == MPD_HLS_INVALID && view.media.segment_count == 0);

    static const uint8_t delta[] = "#EXTM3U\n#EXT-X-SKIP:SKIPPED-SEGMENTS=3\n#EXTINF:4,\nclip.mp4\n";
    reader = (fixture_source){delta, sizeof delta - 1, 0};
    input.length = reader.length;
    assert(api->prepare(&input, effective_url, sizeof effective_url - 1, &prepared) == MPD_HLS_MEDIA_UNSUPPORTED);
    assert(api->read(&prepared, &workspace, &view) == MPD_HLS_INVALID && view.media.segment_count == 0);
}

static void check_last_window(const source_api *api)
{
    static const uint8_t text[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-PLAYLIST-TYPE:VOD\n"
        "#EXT-X-DATERANGE:ID=\"event\",START-DATE=\"2026-03-05T00:00:00Z\",X-MODE=\"stable\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:8@32\nclip.mp4\n"
        "#EXT-X-DATERANGE:ID=\"event\",DURATION=4\n";
    static const uint8_t base[] = "https://example.test/a/index.m3u8";
    fixture_source fixture = {text, sizeof text - 1, 0};
    uint8_t window[sizeof text - 1], arena[128];
    const mpd_hls_seekable_source input = {.read_at = read_span, .context = &fixture,
        .length = fixture.length, .window = window, .window_capacity = sizeof window};
    mpd_hls_prepared_media_source prepared;
    assert(api->prepare(&input, base, sizeof base - 1, &prepared) == 0);
    assert(prepared.storage.rows.segments == 1 && prepared.storage.rows.declarations == 1);
    mpd_hls_live_declaration date;
    mpd_hls_compact_run run;
    const mpd_hls_compact_workspace workspace = {
        .media = {.declarations = &date, .declaration_capacity = 1, .bytes = arena, .byte_capacity = sizeof arena},
        .segments = {.runs = &run, .run_capacity = 1, .capacity = 1}
    };
    mpd_hls_compact_snapshot view;
    assert(api->read(&prepared, &workspace, &view) == 0);
    test_clear_bytes(window, sizeof window);
    assert(view.media.playlist_type.length == 3 && memcmp(view.media.playlist_type.bytes, "VOD", 3) == 0);
    static const char attributes[] = "ID=\"event\",DURATION=4,START-DATE=\"2026-03-05T00:00:00Z\",X-MODE=\"stable\"";
    assert(date.id.length == 5 && memcmp(date.id.bytes, "event", 5) == 0);
    assert(date.attributes.length == sizeof attributes - 1 &&
        memcmp(date.attributes.bytes, attributes, sizeof attributes - 1) == 0);
    uint8_t url[64];
    mpd_hls_live_segment row;
    assert(api->write_row(&view, false, 0, &row, url, sizeof url) > 0);
    assert(row.range.start == 32 && row.range.end == 40);
}

int test_main(int argc, test_path_char **argv)
{
    assert(argc == 2);
    test_library library = test_library_open(argv[1]);
    assert(library);
    const source_api api = {
        (typeof(&mpd_hls_prepare_media_source_utf8))test_library_symbol(library, "mpd_hls_prepare_media_source_utf8"),
        (typeof(&mpd_hls_read_prepared_compact_media_source_utf8))test_library_symbol(library,
            "mpd_hls_read_prepared_compact_media_source_utf8"),
        (typeof(&mpd_hls_write_compact_media_row_utf8))test_library_symbol(library, "mpd_hls_write_compact_media_row_utf8"),
        (typeof(&mpd_hls_write_prefixed_url_utf8))test_library_symbol(library, "mpd_hls_write_prefixed_url_utf8")
    };
    assert(api.prepare && api.read && api.write_row && api.write_url);
    check_refill(&api);
    check_last_window(&api);
    test_library_close(library);
    puts("HLS prepared source refill test passed");
    return 0;
}
