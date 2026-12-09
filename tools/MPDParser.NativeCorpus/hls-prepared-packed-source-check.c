#include <assert.h>
#include "native-test-platform.h"
#include "mpd-hls-compact.h"

enum { row_count = 16, suffix_length = 700 };

typedef struct {
    const uint8_t *bytes;
    int32_t length, reads;
} fixture_source;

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

static mpd_hls_compact_workspace workspace(const mpd_hls_media_storage *plan, uint8_t *text, int32_t text_capacity,
    mpd_hls_compact_run runs[2][row_count], mpd_hls_live_declaration *declaration)
{
    assert(plan->rows.segments == row_count && plan->rows.parts == row_count);
    assert(!plan->rows.maps && !plan->rows.keys && plan->rows.declarations == 1);
    assert(!plan->segment_urls && !plan->part_urls);
    assert(plan->segment_runs > 0 && plan->segment_runs <= row_count);
    assert(plan->part_runs > 0 && plan->part_runs <= row_count);
    assert(plan->text_bytes > 0 && plan->text_bytes <= text_capacity);
    return (mpd_hls_compact_workspace){
        .media = {.bytes = text, .byte_capacity = plan->text_bytes,
            .declarations = declaration, .declaration_capacity = 1},
        .segments = {.runs = runs[0], .run_capacity = plan->segment_runs, .capacity = row_count},
        .parts = {.runs = runs[1], .run_capacity = plan->part_runs, .capacity = row_count}
    };
}

static void check_direct_declarations(typeof(&mpd_hls_prepare_packed_media_source_utf8) prepare,
    typeof(&mpd_hls_read_prepared_packed_media_source_utf8) read)
{
    enum { date_count = 64 };
    static const char header[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n";
    static const char footer[] = "#EXTINF:4,\nmedia.m4s\n";
    static const uint8_t base[] = "https://example.test/a/index.m3u8";
    char source[8192];
    memcpy(source, header, sizeof header - 1);
    int32_t used = sizeof header - 1;
    for (int32_t i = 0; i < date_count; ++i) {
        const int32_t remaining = (int32_t)sizeof source - used;
        const int written = snprintf(source + used, (size_t)remaining,
            "#EXT-X-DATERANGE:ID=\"event-%02d\",START-DATE=\"2026-03-05T00:00:00Z\",X-MODE=\"stable\"\n", i);
        assert(written > 0 && written < remaining);
        used += written;
    }
    memcpy(source + used, footer, sizeof footer - 1);
    used += sizeof footer - 1;

    uint8_t window[128], retained[512];
    fixture_source reader = {(const uint8_t *)source, used, 0};
    mpd_hls_seekable_source input = {
        .read_at = read_one, .context = &reader, .length = used,
        .window = window, .window_capacity = sizeof window,
        .retained = retained, .retained_capacity = sizeof retained
    };
    mpd_hls_prepared_packed_media_source prepared;
    assert(prepare(&input, base, sizeof base - 1, &prepared) == 0);
    const mpd_hls_media_storage *size = &prepared.storage.media;
    assert(size->rows.declarations == date_count && size->rows.segments == 1 && size->segment_runs == 1);
    uint8_t text[8192];
    mpd_hls_live_declaration declarations[date_count];
    mpd_hls_compact_run run;
    assert(size->text_bytes > 0 && (size_t)size->text_bytes <= sizeof text);
    const mpd_hls_compact_workspace work = {
        .media = {.bytes = text, .byte_capacity = size->text_bytes,
            .declarations = declarations, .declaration_capacity = date_count},
        .segments = {.runs = &run, .run_capacity = 1, .capacity = 1}
    };
    mpd_hls_compact_snapshot result;
    assert(read(&prepared, &work, &result) == 0);
    assert(result.media.segment_count == 1 && result.media.declaration_count == date_count);
    test_clear_bytes(window, sizeof window);
    test_clear_bytes(retained, sizeof retained);
    test_clear_bytes(source, sizeof source);
    for (int32_t i = 0; i < date_count; ++i) {
        char expected[96];
        const int length = snprintf(expected, sizeof expected,
            "ID=\"event-%02d\",START-DATE=\"2026-03-05T00:00:00Z\",X-MODE=\"stable\"", i);
        const mpd_hls_live_declaration *row = result.media.declarations + i;
        assert(row->kind == MPD_HLS_TAG_DATE_RANGE && row->attributes.length == length);
        assert(memcmp(row->attributes.bytes, expected, (size_t)length) == 0);
        assert(row->id.length == 8 && memcmp(row->id.bytes, expected + 4, 8) == 0);
    }
}

int test_main(int argc, test_path_char **argv)
{
    assert(argc == 2);
    test_library library = test_library_open(argv[1]);
    assert(library);
#define LOAD(name, symbol) \
    typeof(&symbol) name = (typeof(&symbol))test_library_symbol(library, #symbol); \
    assert(name && #symbol)
    LOAD(prepare, mpd_hls_prepare_packed_media_source_utf8);
    LOAD(read, mpd_hls_read_prepared_packed_media_source_utf8);
    LOAD(measure_flat, mpd_hls_measure_packed_media_utf8);
    LOAD(read_flat, mpd_hls_read_packed_media_utf8);
    LOAD(write_row, mpd_hls_write_compact_media_row_utf8);
#undef LOAD

    static const char header[] = "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n"
        "#EXT-X-MEDIA-SEQUENCE:512\n#EXT-X-PART-INF:PART-TARGET=1\n";
    static const uint8_t base[] = "https://example.test/a/index.m3u8";
    char suffix[suffix_length + 1], text[2 * row_count * (suffix_length + 80)];
    memset(suffix, 'a', suffix_length);
    suffix[suffix_length] = '\0';
    memcpy(text, header, sizeof header - 1);
    int32_t used = sizeof header - 1;
    for (int32_t i = 0; i < row_count; ++i) {
        const int32_t remaining = (int32_t)sizeof text - used;
        const int written = snprintf(text + used, (size_t)remaining,
            "#EXT-X-PART:DURATION=1,URI=\"part-%02d.m4s?q=%s\"\n#EXTINF:4,\nsegment-%02d.m4s?q=%s\n",
            i, suffix, i, suffix);
        assert(written > 0 && written < remaining);
        used += written;
    }

    uint8_t window[suffix_length + 64], retained[8 * sizeof window];
    fixture_source reader = {(const uint8_t *)text, used, 0};
    const mpd_hls_seekable_source input = {
        .read_at = read_one, .context = &reader, .length = used,
        .window = window, .window_capacity = sizeof window,
        .retained = retained, .retained_capacity = sizeof retained
    };
    mpd_hls_prepared_packed_media_source prepared;
    assert(prepare(&input, base, sizeof base - 1, &prepared) == 0);
    const mpd_hls_packed_media_storage *plan = &prepared.storage;
    assert(plan->segments.bytes > 0 && plan->parts.bytes > 0);
    assert(plan->media.text_bytes < used / 8);

    mpd_hls_packed_media_storage flat;
    assert(measure_flat((const uint8_t *)text, used, base, sizeof base - 1, NULL, NULL, &flat) == 0);
    assert(plan->segments.bytes == flat.segments.bytes && plan->parts.bytes == flat.parts.bytes);
    uint8_t ready[2][2 * (suffix_length + 128)];
    mpd_hls_compact_run runs[2][2][row_count];
    mpd_hls_live_declaration declarations[2];
    mpd_hls_compact_workspace work = workspace(&plan->media, ready[0], sizeof ready[0], runs[0], declarations);
    const mpd_hls_compact_workspace flat_work = workspace(&flat.media, ready[1], sizeof ready[1], runs[1], declarations + 1);
    mpd_hls_compact_snapshot actual, expected;
    --work.media.byte_capacity;
    const int32_t reads = reader.reads;
    assert(read(&prepared, &work, &actual) == MPD_HLS_CAPACITY);
    assert(!actual.media.segment_count && !actual.media.part_count && reader.reads == reads);
    ++work.media.byte_capacity;
    assert(read(&prepared, &work, &actual) == 0 && reader.reads > used);
    assert(read_flat((const uint8_t *)text, used, base, sizeof base - 1, NULL, &flat_work, &flat, &expected) == 0);

    test_clear_bytes(window, sizeof window);
    test_clear_bytes(retained, sizeof retained);
    test_clear_bytes(text, sizeof text);
    assert(actual.media.segment_count == row_count && actual.media.part_count == row_count && actual.media.duration == 64);
    for (int32_t part = 0; part <= 1; ++part) {
        for (int32_t i = 0; i < row_count; ++i) {
            uint8_t actual_url[suffix_length + 64], expected_url[suffix_length + 64];
            mpd_hls_live_segment row, reference;
            const int32_t length = write_row(&actual, part != 0, i, &row, actual_url, sizeof actual_url);
            assert(length > suffix_length &&
                length == write_row(&expected, part != 0, i, &reference, expected_url, sizeof expected_url));
            assert(memcmp(actual_url, expected_url, (size_t)length) == 0);
            assert(row.sequence == 512 + i && row.sequence == reference.sequence);
            assert(row.duration == (part ? 1 : 4) && row.duration == reference.duration);
            assert(row.part_index == reference.part_index && row.flags == reference.flags);
        }
    }
    // SKIP is recognized only after whitespace. The rest of a comment can
    // still require the contiguous parser if it contains a variable reference.
    static const char embedded_skip[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "# comment #EXT-X-SKIP:SKIPPED-SEGMENTS=3\n#EXTINF:4,\nmedia.m4s\n";
    static const char embedded_variable[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "# comment #EXT-X-SKIP:SKIPPED-SEGMENTS=3 {$x}\n#EXTINF:4,\nmedia.m4s\n";
    mpd_hls_seekable_source tagged = input;
    reader = (fixture_source){(const uint8_t *)embedded_skip, sizeof embedded_skip - 1, 0};
    tagged.length = reader.length;
    assert(prepare(&tagged, base, sizeof base - 1, &prepared) == 0);
    reader = (fixture_source){(const uint8_t *)embedded_variable, sizeof embedded_variable - 1, 0};
    tagged.length = reader.length;
    assert(prepare(&tagged, base, sizeof base - 1, &prepared) == MPD_HLS_MEDIA_UNSUPPORTED);
    check_direct_declarations(prepare, read);
    test_library_close(library);
    puts("HLS packed prepared source refill and ownership passed");
    return 0;
}
