#include <assert.h>
#include <string.h>

#include "mpd-hls-compact.h"
#include "native-test-platform.h"

typedef struct {
    const uint8_t *bytes;
    int32_t length, limit, calls;
} short_input;

static int32_t read_short_input(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    short_input *input = context;
    if (offset < 0 || offset >= input->length)
        return -1;
    ++input->calls;
    int32_t bytes = input->length - offset;
    if (capacity > input->limit)
        capacity = input->limit;
    if (bytes > capacity)
        bytes = capacity;
    memcpy(output, input->bytes + offset, (size_t)bytes);
    return bytes;
}

int test_main(int argc, test_path_char **argv)
{
    assert(argc == 2);
    const test_library library = test_library_open(argv[1]);
    assert(library);
    typeof(&mpd_hls_prepare_packed_media_source_with_context_utf8) prepare =
        (typeof(prepare))test_library_symbol(library, "mpd_hls_prepare_packed_media_source_with_context_utf8");
    typeof(&mpd_hls_read_prepared_packed_media_source_with_context_utf8) read =
        (typeof(read))test_library_symbol(library, "mpd_hls_read_prepared_packed_media_source_with_context_utf8");
    typeof(&mpd_hls_read_prepared_packed_media_source_utf8) read_plain =
        (typeof(read_plain))test_library_symbol(library, "mpd_hls_read_prepared_packed_media_source_utf8");
    typeof(&mpd_hls_write_compact_media_row_utf8) write =
        (typeof(write))test_library_symbol(library, "mpd_hls_write_compact_media_row_utf8");
    assert(prepare && read && read_plain && write);

    static const uint8_t base[] = "https://example.test/p.m3u8?ticket=a%2Fb";
    static const uint8_t bad_base[] = "https://example.test/p.m3u8?other=x";
    static const uint8_t source[] =
        "#EXTM3U\r\n#EXT-X-VERSION:9\r\n"
        "#EXT-X-DEFINE:NAME=\"cdn\",VALUE=\"https://edge.example.net/live/\"\r\n"
        "#EXT-X-DEFINE:IMPORT=\"track\"\r\n"
        "#EXT-X-DEFINE:QUERYPARAM=\"ticket\"\r\n"
        "# ignored note with unicode \xc3\xa9 before target\r\n"
        "#EXT-X-TARGETDURATION:4\r\n#EXT-X-PLAYLIST-TYPE:EVENT\r\n"
        "#EXT-X-PART-INF:PART-TARGET=1\r\n"
        "#EXT-X-MAP:URI=\"{$cdn}{$track}/init.mp4\"\r\n"
        "#EXT-X-PART:DURATION=1,URI=\"{$cdn}{$track}/part.m4s?ticket={$ticket}\"\r\n"
        "#EXTINF:4,\r\n{$cdn}{$track}/seg.m4s?ticket={$ticket}\r\n";
    static const uint8_t unknown[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\n{$missing}/part.m4s\n";
    static const mpd_hls_variable imported = {
        .name = (const uint8_t *)"track", .name_length = 5, .value = (const uint8_t *)"audio", .value_length = 5
    };
    const mpd_hls_variable_options options = {.master_variables = &imported, .master_variable_count = 1};
    uint8_t raw[sizeof source], window[128], retained[512], pending[32];
    memcpy(raw, source, sizeof source);
    short_input input = {.bytes = raw, .length = sizeof raw - 1, .limit = 7};
    const mpd_hls_seekable_source seekable = {
        .read_at = read_short_input, .context = &input, .length = input.length,
        .window = window, .window_capacity = sizeof window,
        .retained = retained, .retained_capacity = sizeof retained,
        .pending = pending, .pending_capacity = sizeof pending
    };
    enum { definition_bytes = 3 + sizeof "https://edge.example.net/live/" - 1 + 5 + 6 };
    mpd_hls_variable variables[3];
    uint8_t definitions[definition_bytes], query[3], block[256];
    mpd_hls_source_variable_workspace context = {
        .variables = {.variables = variables, .variable_capacity = 3, .query_values = query, .query_capacity = 3},
        .definitions = definitions, .definition_capacity = sizeof definitions,
        .block = block, .block_capacity = sizeof block
    };
    mpd_hls_prepared_packed_media_source prepared;
    assert(prepare(&seekable, base, sizeof base - 1, NULL, &context, &prepared) == MPD_HLS_INVALID);
    assert(prepare(&seekable, bad_base, sizeof bad_base - 1, &options, &context, &prepared) == MPD_HLS_INVALID);
    mpd_hls_seekable_source absent = seekable;
    short_input absent_input = {.bytes = unknown, .length = sizeof unknown - 1, .limit = 7};
    absent.context = &absent_input;
    absent.length = absent_input.length;
    assert(prepare(&absent, base, sizeof base - 1, &options, &context, &prepared) == MPD_HLS_INVALID);
    absent = seekable;
    absent.window_capacity = 20;
    assert(prepare(&absent, base, sizeof base - 1, &options, &context, &prepared) == MPD_HLS_CAPACITY);
    --context.definition_capacity;
    assert(prepare(&seekable, base, sizeof base - 1, &options, &context, &prepared) == MPD_HLS_CAPACITY);
    ++context.definition_capacity;
    --context.variables.query_capacity;
    assert(prepare(&seekable, base, sizeof base - 1, &options, &context, &prepared) == MPD_HLS_CAPACITY);
    ++context.variables.query_capacity;
    context.block_capacity = 1;
    assert(prepare(&seekable, base, sizeof base - 1, &options, &context, &prepared) == MPD_HLS_CAPACITY);
    context.block_capacity = sizeof block;
    const int32_t calls = input.calls;
    assert(prepare(&seekable, base, sizeof base - 1, &options, &context, &prepared) == 0);
    assert(input.calls - calls >= (input.length + input.limit - 1) / input.limit);

    uint8_t arena[1024];
    mpd_hls_live_map map;
    mpd_hls_live_declaration declaration;
    mpd_hls_line segment_url, part_url;
    mpd_hls_compact_run segment_run, part_run;
    const mpd_hls_media_storage *capacity = &prepared.storage.media;
    assert(capacity->rows.segments == 1 && capacity->rows.parts == 1 && capacity->rows.maps == 1);
    assert(capacity->rows.keys == 0 && capacity->rows.declarations == 1);
    assert(capacity->text_bytes <= (int32_t)sizeof arena);
    assert(capacity->segment_runs == 1 && capacity->part_runs == 1);
    mpd_hls_compact_workspace workspace = {
        .media = {.maps = &map, .map_capacity = 1, .declarations = &declaration, .declaration_capacity = 1,
            .bytes = arena, .byte_capacity = capacity->text_bytes},
        .segments = {.runs = &segment_run, .run_capacity = 1, .capacity = 1,
            .urls = &segment_url, .url_capacity = capacity->segment_urls},
        .parts = {.runs = &part_run, .run_capacity = 1, .capacity = 1,
            .urls = &part_url, .url_capacity = capacity->part_urls}
    };
    mpd_hls_compact_snapshot view;
    assert(read_plain(&prepared, &workspace, &view) == MPD_HLS_INVALID);
    assert(read(&prepared, NULL, &context, &workspace, &view) == MPD_HLS_INVALID);
    --workspace.media.byte_capacity;
    assert(read(&prepared, &options, &context, &workspace, &view) == MPD_HLS_CAPACITY);
    ++workspace.media.byte_capacity;
    assert(read(&prepared, &options, &context, &workspace, &view) == 0);
    test_clear_bytes(raw, sizeof raw);
    test_clear_bytes(window, sizeof window);
    test_clear_bytes(retained, sizeof retained);
    test_clear_bytes(pending, sizeof pending);
    test_clear_bytes(definitions, sizeof definitions);
    test_clear_bytes(query, sizeof query);
    test_clear_bytes(block, sizeof block);
    assert(view.media.playlist_type.length == 5 && !memcmp(view.media.playlist_type.bytes, "EVENT", 5));
    for (int32_t part = 0; part < 2; ++part) {
        const char *expected = part ? "https://edge.example.net/live/audio/part.m4s?ticket=a/b" :
            "https://edge.example.net/live/audio/seg.m4s?ticket=a/b";
        const int32_t length = (int32_t)strlen(expected);
        uint8_t url[128];
        assert(write(&view, part != 0, 0, NULL, url, length - 1) == MPD_HLS_CAPACITY);
        assert(write(&view, part != 0, 0, NULL, url, length) == length);
        assert(!memcmp(expected, url, (size_t)length));
    }

    test_library_close(library);
    return 0;
}
