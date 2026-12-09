#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"

#include "mpd-hls-compact.h"

enum { seed_rows = 512, new_rows = 128, skipped_rows = 2, bytes_per_row = 128 };
static const uint8_t base[] = "https://cdn.example.test/a/b/index.m3u8";
static const char directory[] = "https://cdn.example.test/a/b/";

static void segment_url(char *text, int32_t ordinal, bool variable)
{
    uint64_t bits = ((uint64_t)ordinal + 1) * UINT64_C(0xe7037ed1a0b428db);
    bits ^= bits >> 36;
    const uint64_t second = (bits ^ (bits >> 23)) * UINT64_C(0x9e3779b97f4a7c15);
    if (variable)
        sprintf(text, "clip-%08d.m4s?sig={$head}%016" PRIx64 "&exp=123#track", ordinal, second);
    else
        sprintf(text, "clip-%08d.m4s?sig=%016" PRIx64 "%016" PRIx64 "&exp=123#track", ordinal, bits, second);
}

static int32_t playlist(uint8_t *input, int32_t first, int32_t count, bool irregular, bool variable)
{
    int32_t size = sprintf((char *)input, "#EXTM3U\n#EXT-X-TARGETDURATION:4\n");
    if (first) {
        size += sprintf((char *)input + size, "#EXT-X-MEDIA-SEQUENCE:%d\n#EXT-X-SKIP:SKIPPED-SEGMENTS=%d\n",
            first - skipped_rows, skipped_rows);
    }
    if (variable)
        size += sprintf((char *)input + size, "#EXT-X-DEFINE:NAME=\"head\",VALUE=\"abcdef0123456789\"\n");
    for (int32_t i = 0; i < count; ++i) {
        char url[128];
        segment_url(url, first + i, variable);
        if (irregular && i == count / 2)
            size += sprintf((char *)input + size, "# one offset differs\n");
        size += sprintf((char *)input + size, "#EXTINF:4,\n./%s\n", url);
    }
    return size;
}

static int32_t expected_url(char *expected, int32_t sequence, bool variable)
{
    memcpy(expected, directory, sizeof directory - 1);
    segment_url(expected + sizeof directory - 1, sequence, false);
    if (variable)
        memcpy(strstr(expected, "?sig=") + 5, "abcdef0123456789", 16);
    return (int32_t)strlen(expected);
}

typedef struct {
    int32_t first, completed;
    bool variable;
} signed_visit;

static bool check_visited_url(void *context, int32_t ordinal, const mpd_hls_live_segment *row,
    const uint8_t *url, int32_t length)
{
    signed_visit *visit = context;
    assert(ordinal == visit->completed);
    ++visit->completed;
    const int32_t sequence = visit->first + ordinal;
    char expected[128];
    assert(length == expected_url(expected, sequence, visit->variable));
    assert(row && row->sequence == sequence && row->duration == 4);
    assert(url && row->url.bytes == url && row->url.length == length);
    assert(memcmp(expected, url, (size_t)length) == 0);
    return true;
}

static void check_urls(typeof(&mpd_hls_write_compact_media_row_utf8) write,
    typeof(&mpd_hls_visit_compact_media_rows_utf8) visit,
    const mpd_hls_compact_snapshot *view, int32_t first, int32_t count, bool variable)
{
    assert(view->media.segment_count == count && view->media.media_sequence == first);
    char expected[128];
    uint8_t actual[128];
    const int32_t capacity = expected_url(expected, first, variable);
    signed_visit checked = {.first = first, .variable = variable};
    actual[capacity - 1] = 0xff;
    assert(visit(view, false, 0, count, actual, capacity - 1, true, check_visited_url, &checked) == MPD_HLS_CAPACITY &&
        checked.completed == 0 && actual[capacity - 1] == 0xff);
    assert(visit(view, false, 0, count, actual, capacity, true, check_visited_url, &checked) == count &&
        checked.completed == count);

    for (int32_t i = 0; i < count; ++i) {
        const int32_t length = expected_url(expected, first + i, variable);
        mpd_hls_live_segment row;
        assert(write(view, false, i, NULL, NULL, 0) == length);
        assert(write(view, false, i, &row, actual, length - 1) == MPD_HLS_CAPACITY);
        assert(write(view, false, i, &row, actual, length) == length);
        assert(row.sequence == first + i && row.duration == 4 && !memcmp(actual, expected, (size_t)length));
    }
}

int test_main(int argc, test_path_char **argv)
{
    const test_library library = argc == 2 ? test_library_open(argv[1]) : NULL;
    assert(library);
    typeof(&mpd_hls_measure_packed_media_utf8) measure =
        (typeof(measure))test_library_symbol(library, "mpd_hls_measure_packed_media_utf8");
    typeof(&mpd_hls_read_packed_media_utf8) read =
        (typeof(read))test_library_symbol(library, "mpd_hls_read_packed_media_utf8");
    typeof(&mpd_hls_write_compact_media_row_utf8) write =
        (typeof(write))test_library_symbol(library, "mpd_hls_write_compact_media_row_utf8");
    typeof(&mpd_hls_visit_compact_media_rows_utf8) visit =
        (typeof(visit))test_library_symbol(library, "mpd_hls_visit_compact_media_rows_utf8");
    assert(measure && read && write && visit);

    uint8_t *input = malloc((size_t)seed_rows * bytes_per_row);
    assert(input);
    mpd_hls_packed_media_storage plan;
    int32_t length = playlist(input, 0, seed_rows, true, false);
    assert(measure(input, length, base, sizeof base - 1, NULL, NULL, &plan) == 0);
    assert(plan.segments.bytes > 0 && plan.segments.bytes < seed_rows * 17);
    uint8_t *irregular_arena = malloc((size_t)plan.media.text_bytes);
    mpd_hls_compact_run irregular_runs[2];
    const mpd_hls_compact_workspace irregular_work = {
        .media = {.bytes = irregular_arena, .byte_capacity = plan.media.text_bytes},
        .segments = {.runs = irregular_runs, .capacity = seed_rows, .run_capacity = 2}
    };
    mpd_hls_compact_snapshot irregular;
    assert(irregular_arena && read(input, length, base, sizeof base - 1, NULL, &irregular_work, &plan, &irregular) == 0);
    memset(input, 0, (size_t)length);
    check_urls(write, visit, &irregular, 0, seed_rows, false);
    free(irregular_arena);

    length = playlist(input, 0, seed_rows, false, true);
    mpd_hls_variable variables[1];
    const mpd_hls_variable_workspace variable_work = {.variables = variables, .variable_capacity = 1};
    uint8_t variable_line[128];
    const mpd_hls_compact_workspace expansion = {
        .expansion = &variable_work, .line = variable_line, .line_capacity = sizeof variable_line
    };
    assert(measure(input, length, base, sizeof base - 1, NULL, &expansion, &plan) == 0);
    assert(plan.segments.bytes > 0 && plan.segments.bytes < seed_rows * 17);
    uint8_t *variable_arena = malloc((size_t)plan.media.text_bytes);
    mpd_hls_compact_run variable_runs[2];
    mpd_hls_compact_workspace variable_playback = expansion;
    variable_playback.media.bytes = variable_arena;
    variable_playback.media.byte_capacity = plan.media.text_bytes;
    variable_playback.segments = (mpd_hls_compact_rows_buffer){
        .runs = variable_runs, .capacity = seed_rows, .run_capacity = 2
    };
    mpd_hls_compact_snapshot variable_view;
    assert(variable_arena && read(input, length, base, sizeof base - 1, NULL, &variable_playback, &plan, &variable_view) == 0);
    memset(input, 0, (size_t)length);
    memset(variable_line, 0, sizeof variable_line);
    check_urls(write, visit, &variable_view, 0, seed_rows, true);
    free(variable_arena);

    length = playlist(input, 0, seed_rows, false, false);
    assert(measure(input, length, base, sizeof base - 1, NULL, NULL, &plan) == 0);
    assert(plan.segments.bytes > 0 && plan.segments.bytes < seed_rows * 17);
    uint8_t *arena = malloc((size_t)plan.media.text_bytes);
    assert(arena);
    mpd_hls_compact_run runs[2];
    const mpd_hls_compact_workspace work = {
        .media = {.bytes = arena, .byte_capacity = plan.media.text_bytes},
        .segments = {.runs = runs, .capacity = seed_rows, .run_capacity = 2}
    };
    mpd_hls_compact_snapshot view;
    assert(read(input, length, base, sizeof base - 1, NULL, &work, &plan, &view) == 0);
    test_clear_bytes(input, (size_t)length);
    free(input);
    check_urls(write, visit, &view, 0, seed_rows, false);

    uint8_t delta_source[new_rows * bytes_per_row];
    const int32_t delta_length = playlist(delta_source, seed_rows, new_rows, false, false);
    assert(measure(delta_source, delta_length, base, sizeof base - 1, &view, NULL, &plan) == 0);
    assert(plan.segments.bytes > 0 && plan.segments.bytes < new_rows * 16 + 256 && plan.media.history_spans == 1);
    uint8_t *delta_arena = malloc((size_t)plan.media.text_bytes);
    assert(delta_arena);
    mpd_hls_compact_run delta_runs[2];
    mpd_hls_compact_span history[1];
    const mpd_hls_compact_workspace delta_work = {
        .media = {.bytes = delta_arena, .byte_capacity = plan.media.text_bytes},
        .segments = {.runs = delta_runs, .capacity = new_rows, .run_capacity = 2},
        .history = history, .history_capacity = 1
    };
    mpd_hls_compact_snapshot merged;
    assert(read(delta_source, delta_length, base, sizeof base - 1, &view, &delta_work, &plan, &merged) == 0);
    memset(delta_source, 0, (size_t)delta_length);
    memset(&view, 0, sizeof view);
    check_urls(write, visit, &merged, seed_rows - skipped_rows, skipped_rows + new_rows, false);
    free(delta_arena);
    free(arena);
    test_library_close(library);
    puts("Packed HLS owned signatures, irregular offsets and retained delta passed");
    return 0;
}
