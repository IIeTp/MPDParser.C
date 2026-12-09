#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mpd-hls-compact.h"
#include "native-test-platform.h"

enum { seed_count = 128, update_count = 96, skipped = 3, url_capacity = 192 };
static const uint8_t base[] = "https://example.test/a/b/index.m3u8";

typedef struct {
    typeof(&mpd_hls_measure_packed_media_utf8) measure;
    typeof(&mpd_hls_read_packed_media_utf8) read;
    typeof(&mpd_hls_prepare_packed_media_source_utf8) prepare;
    typeof(&mpd_hls_read_prepared_packed_media_source_utf8) read_source;
    typeof(&mpd_hls_write_compact_media_row_utf8) row;
    typeof(&mpd_hls_visit_compact_media_rows_utf8) visit;
} media_api;

typedef struct {
    const uint8_t *bytes;
    int32_t length;
} media_input;

static int32_t read_at(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    const media_input *input = context;
    assert(offset >= 0 && offset <= input->length && capacity > 0);
    int32_t size = input->length - offset;
    if (size > capacity)
        size = capacity;
    if (size > 31)
        size = 31;
    memcpy(output, input->bytes + offset, (size_t)size);
    return size;
}

static int32_t make_url(char *url, int32_t sequence, int32_t period, int32_t mismatch)
{
    static const char *const hosts[] = {"east", "origin-long", "west"};
    const char *host = sequence == mismatch ? "alternate" : hosts[sequence % period];
    uint64_t bits = ((uint64_t)sequence + 1) * UINT64_C(0xe7037ed1a0b428db);
    const uint64_t tail = (bits ^ (bits >> 23)) * UINT64_C(0x9e3779b97f4a7c15);
    return sprintf(url, "https://%s.example.test/video/clip-%05d.m4s?sig=%016" PRIx64 "%016" PRIx64
        "&exp=18446744073709551615#track", host, sequence, bits, tail);
}

static int32_t make_playlist(uint8_t *input, int32_t first, int32_t count, int32_t period, int32_t mismatch)
{
    int32_t length = sprintf((char *)input, "#EXTM3U\n#EXT-X-TARGETDURATION:4\n");
    if (first)
        length += sprintf((char *)input + length, "#EXT-X-MEDIA-SEQUENCE:%d\n#EXT-X-SKIP:SKIPPED-SEGMENTS=%d\n",
            first - skipped, skipped);
    for (int32_t i = 0; i < count; ++i) {
        char url[url_capacity];
        make_url(url, first + i, period, mismatch);
        length += sprintf((char *)input + length, "#EXTINF:4,\n%s\n", url);
    }
    return length;
}

typedef struct {
    int32_t first, next, period, mismatch;
} visit_state;

static bool check_visit(void *context, int32_t ordinal, const mpd_hls_live_segment *row, const uint8_t *url, int32_t length)
{
    visit_state *check = context;
    char expected[url_capacity];
    assert(ordinal == check->next);
    assert(length == make_url(expected, check->first + ordinal, check->period, check->mismatch));
    assert(row && row->sequence == check->first + ordinal && row->duration == 4);
    assert(url && !memcmp(url, expected, (size_t)length));
    ++check->next;
    return true;
}

static void check_rows(const media_api *api, const mpd_hls_compact_snapshot *view, int32_t first,
    int32_t count, int32_t period, int32_t mismatch)
{
    uint8_t url[url_capacity];
    char expected[url_capacity];
    assert(view->media.segment_count == count && view->media.media_sequence == first);
    visit_state visited = {.first = first, .period = period, .mismatch = mismatch};
    assert(api->visit(view, false, 0, count, url, sizeof url, true, check_visit, &visited) == count);
    assert(visited.next == count);
    for (int32_t i = 0; i < count; ++i) {
        mpd_hls_live_segment row;
        const int32_t length = make_url(expected, first + i, period, mismatch);
        assert(api->row(view, false, i, NULL, NULL, 0) == length);
        assert(api->row(view, false, i, &row, url, length - 1) == MPD_HLS_CAPACITY);
        assert(api->row(view, false, i, &row, url, length) == length);
        assert(!memcmp(expected, url, (size_t)length));
    }
}

static uint8_t *read_playlist(const media_api *api, uint8_t *bytes, int32_t first, int32_t count,
    int32_t period, int32_t mismatch, bool seekable, mpd_hls_compact_run *runs, mpd_hls_compact_span *history,
    const mpd_hls_compact_snapshot *previous, mpd_hls_compact_snapshot *view)
{
    const int32_t length = make_playlist(bytes, first, count, period, mismatch);
    media_input input = {.bytes = bytes, .length = length};
    uint8_t window[url_capacity], retained[512];
    const mpd_hls_seekable_source source = {
        .read_at = read_at, .context = &input, .length = length,
        .window = window, .window_capacity = sizeof window,
        .retained = retained, .retained_capacity = sizeof retained
    };
    mpd_hls_prepared_packed_media_source prepared;
    mpd_hls_packed_media_storage plan;
    if (seekable) {
        assert(api->prepare(&source, base, sizeof base - 1, &prepared) == 0);
        plan = prepared.storage;
    } else {
        assert(api->measure(bytes, length, base, sizeof base - 1, previous, NULL, &plan) == 0);
    }
    const int32_t compact_limit = count * 21 + 256;
    assert(plan.segments.bytes > 0 && plan.media.segment_urls == 0 && plan.media.history_spans == (previous != NULL));
    assert(mismatch < 0 ? plan.segments.bytes < compact_limit : plan.segments.bytes > compact_limit);
    uint8_t *arena = malloc((size_t)plan.media.text_bytes + 1);
    assert(arena);
    arena[plan.media.text_bytes] = 0xfe;
    mpd_hls_compact_workspace workspace = {
        .media = {.bytes = arena, .byte_capacity = plan.media.text_bytes - 1},
        .segments = {.runs = runs, .capacity = count, .run_capacity = 2},
        .history = history, .history_capacity = previous != NULL
    };
    if (seekable)
        assert(api->read_source(&prepared, &workspace, view) == MPD_HLS_CAPACITY);
    else
        assert(api->read(bytes, length, base, sizeof base - 1, previous, &workspace, &plan, view) == MPD_HLS_CAPACITY);
    ++workspace.media.byte_capacity;
    if (seekable)
        assert(api->read_source(&prepared, &workspace, view) == 0);
    else
        assert(api->read(bytes, length, base, sizeof base - 1, previous, &workspace, &plan, view) == 0);
    assert(arena[plan.media.text_bytes] == 0xfe);
    test_clear_bytes(bytes, (size_t)length);
    return arena;
}

#define LOAD(field, symbol) .field = (typeof(&symbol))test_library_symbol(library, #symbol)
int test_main(int argc, test_path_char **argv)
{
    const test_library library = argc == 2 ? test_library_open(argv[1]) : NULL;
    assert(library);
    const media_api api = {
        LOAD(measure, mpd_hls_measure_packed_media_utf8), LOAD(read, mpd_hls_read_packed_media_utf8),
        LOAD(prepare, mpd_hls_prepare_packed_media_source_utf8),
        LOAD(read_source, mpd_hls_read_prepared_packed_media_source_utf8),
        LOAD(row, mpd_hls_write_compact_media_row_utf8), LOAD(visit, mpd_hls_visit_compact_media_rows_utf8)
    };
    assert(api.measure && api.read && api.prepare && api.read_source && api.row && api.visit);
    uint8_t *bytes = malloc(seed_count * (url_capacity + 16));
    assert(bytes);
    for (int32_t period = 2; period <= 3; ++period) {
        mpd_hls_compact_snapshot seed, updated;
        mpd_hls_compact_run seed_runs[2], update_runs[2];
        mpd_hls_compact_span history;
        uint8_t *arena = read_playlist(&api, bytes, 0, seed_count, period, -1, true, seed_runs, NULL, NULL, &seed);
        check_rows(&api, &seed, 0, seed_count, period, -1);
        uint8_t *update = read_playlist(&api, bytes, seed_count, update_count, period, -1, false,
            update_runs, &history, &seed, &updated);
        memset(&seed, 0, sizeof seed);
        check_rows(&api, &updated, seed_count - skipped, skipped + update_count, period, -1);
        free(update);
        free(arena);
    }
    for (int32_t i = 0; i < 2; ++i) {
        const int32_t mismatch = i ? seed_count - 1 : 2;
        mpd_hls_compact_snapshot view;
        mpd_hls_compact_run runs[2];
        uint8_t *arena = read_playlist(&api, bytes, 0, seed_count, 2, mismatch, i != 0, runs, NULL, NULL, &view);
        check_rows(&api, &view, 0, seed_count, 2, mismatch);
        free(arena);
    }
    free(bytes);
    test_library_close(library);
    puts("Periodic HLS affixes passed exact capacities, delta history and fallback");
    return 0;
}
