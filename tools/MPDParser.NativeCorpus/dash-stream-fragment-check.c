#include "mpdparser.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { block_bytes = 4096, media_bytes = 20491, wide_bytes = 65551 };
static const uint8_t base[] = "https://example.test/a/manifest.mpd";
static const uint8_t directory[] = "https://example.test/a/";
static uint8_t document[4 * media_bytes + wide_bytes + 4096], projected[2048], input[block_bytes];
static uint8_t wide_input[wide_bytes + 128], urls[128], scratch[400];
static uint8_t comparison_urls[2 * media_bytes + 256];
static mpd_xml_token tokens[64];
static mpd_xml_resolved names[64];
static mpd_xml_binding namespaces[16];
static mpd_xml_name depth[16];
static mpd_dash_track tracks[2];
static mpd_dash_stream_list_run runs[4];
static mpd_dash_stream_list_slot slots[16];

typedef struct {
    int32_t offset, length;
    int64_t first, last;
} expected_row;

typedef struct {
    int32_t length, fail_from, read_limit;
    int64_t read_bytes;
} source_data;

typedef struct {
    const expected_row *rows;
    int32_t first, count, position, received, stop;
} visit_state;

static int32_t read_at(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    source_data *source = context;
    if (offset >= source->fail_from || offset < 0 || offset >= source->length)
        return -1;
    const int32_t left = source->length - offset;
    const int32_t limit = capacity < source->read_limit ? capacity : source->read_limit;
    const int32_t bytes = left < limit ? left : limit;
    memcpy(destination, document + offset, (size_t)bytes);
    source->read_bytes += bytes;
    return bytes;
}

static int32_t append_row(int32_t position, int32_t bytes, uint8_t key, uint8_t tail,
    const char *range, expected_row *expected)
{
    static const char tag[] = "<SegmentURL media='";
    memcpy(document + position, tag, sizeof tag - 1);
    position += sizeof tag - 1;
    expected->offset = position;
    expected->length = bytes;
    document[position] = key;
    document[position + 1] = '/';
    memset(document + position + 2, 'x', (size_t)bytes - 3);
    document[position + bytes - 1] = tail;
    position += bytes;
    return position + sprintf((char *)document + position, "'%s/>\r\n", range);
}

static int32_t playlist(expected_row *rows, bool duplicates)
{
    static const char first[] =
        "<MPD><Period><AdaptationSet><SegmentList><Initialization sourceURL='init.mp4'/>\r\n";
    static const char last[] =
        "</SegmentList><Representation id='v'/></AdaptationSet></Period></MPD>";
    memcpy(document, first, sizeof first - 1);
    int32_t position = sizeof first - 1;
    expected_row duplicate;
    rows[0] = (expected_row){.first = 0, .last = 9};
    rows[1] = (expected_row){.first = 10, .last = 19};
    rows[2] = (expected_row){.first = 0, .last = 9};
    rows[3] = (expected_row){.first = -1, .last = -1};
    position = append_row(position, media_bytes, 'a', '1', " mediaRange='0-9'", rows + 0);
    if (duplicates)
        position = append_row(position, media_bytes, 'a', '1', " mediaRange='0-9'", &duplicate);
    position = append_row(position, media_bytes, 'a', duplicates ? '1' : '2', " mediaRange='10-19'", rows + 1);
    position = append_row(position, media_bytes, 'b', duplicates ? '1' : '3', " mediaRange='0-9'", rows + 2);
    position = append_row(position, wide_bytes, 'c', '4', "", rows + 3);
    memcpy(document + position, last, sizeof last - 1);
    return position + sizeof last - 1;
}

static bool consume_fragment(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *bytes, int32_t offset, int32_t length)
{
    enum { directory_bytes = sizeof directory - 1 };
    visit_state *state = context;
    assert(position == state->position && position < state->count && length > 0);
    const int32_t expected_index = position + state->first - 1;
    const expected_row row = state->rows[expected_index];
    assert(segment->number == (int64_t)expected_index + 1 && segment->time == 0 && segment->duration == 0);
    assert(segment->resource.length == directory_bytes + row.length && segment->resource.offset == 0);
    assert(segment->resource.flags == (row.first < 0 ? 0u : (uint32_t)MPD_DASH_LOCATION_RANGE));
    if (row.first >= 0)
        assert(segment->resource.first_byte == row.first && segment->resource.last_byte == row.last);
    assert(offset == state->received && length <= segment->resource.length - offset);
    const int32_t prefix = offset < directory_bytes ? directory_bytes - offset : 0;
    const int32_t compared_prefix = prefix < length ? prefix : length;
    if (compared_prefix)
        assert(memcmp(bytes, directory + offset, (size_t)compared_prefix) == 0);
    if (length > compared_prefix) {
        const int32_t media_offset = offset + compared_prefix - directory_bytes;
        assert(memcmp(bytes + compared_prefix, document + row.offset + media_offset,
            (size_t)(length - compared_prefix)) == 0);
    }
    state->received += length;
    if (state->received == segment->resource.length) {
        state->received = 0;
        ++state->position;
    }
    return state->stop == 0 || state->position < state->stop;
}

static bool consume_full(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    assert(length == segment->resource.length);
    return consume_fragment(context, position, segment, url, 0, length);
}

int main(void)
{
    expected_row expected[4];
    source_data file = {.length = playlist(expected, false), .fail_from = INT32_MAX, .read_limit = 37};
    mpd_dash_source source = {.read_at = read_at, .context = &file, .length = file.length};
    mpd_dash_stream_workspace storage = {
        .input = input, .input_capacity = sizeof input, .xml = projected, .xml_capacity = sizeof projected,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs};
    const mpd_dash_workspace parse = {.tokens = tokens, .names = names, .token_capacity = 64,
        .scope = namespaces, .scope_capacity = 16, .nesting = depth, .max_depth = 16,
        .tracks = tracks, .track_capacity = 2};
    const mpd_dash_plan_workspace work = {.urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch};
    mpd_dash_plan_options options = {.effective_url = base, .effective_url_length = sizeof base - 1,
        .max_references = 8, .max_declarations = 8};
    mpd_dash_stream_snapshot snapshot;
    mpd_dash_track_plan track;
    assert(mpd_dash_read_stream_snapshot_utf8(&source, options.max_declarations, &storage, &parse, &snapshot) == 0);
    assert(snapshot.run_count == 1 && snapshot.runs[0].rows == 4 && snapshot.runs[0].has_range);
    visit_state state = {.rows = expected, .first = 1, .count = 4};
    file.read_bytes = 0;
    assert(mpd_dash_visit_stream_list_fragments_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        NULL, 0, consume_fragment, &state, &track) == 4);
    assert(state.position == 4 && state.received == 0 && track.segment_count == 4 && track.initialization.length > 0);
    assert(track.url_bytes == track.base_url.length + track.initialization.length);
    assert(file.read_bytes == 3 * media_bytes + wide_bytes + 2 * (sizeof "0-9" - 1) + sizeof "10-19" - 1);

    // The full URL visitor can also borrow long relative paths from a larger input.
    state = (visit_state){.rows = expected, .first = 1, .count = 4};
    assert(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, wide_input, sizeof wide_input,
        slots, 16, consume_full, &state, &track) == 4);
    assert(state.position == 4 && state.received == 0);

    file.length = source.length = playlist(expected, true);
    assert(mpd_dash_read_stream_snapshot_utf8(&source, options.max_declarations, &storage, &parse, &snapshot) == 0);
    assert(snapshot.run_count == 1 && snapshot.runs[0].rows == 5);
    state = (visit_state){.rows = expected, .first = 1, .count = 4};
    assert(mpd_dash_visit_stream_list_fragments_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        NULL, 0, consume_fragment, &state, &track) == MPD_DASH_COMPACT_UNSUPPORTED);
    assert(state.position == 0);
    assert(mpd_dash_visit_stream_list_fragments_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, 16, consume_fragment, &state, &track) == 4);
    assert(state.position == 4);

    mpd_dash_plan_workspace comparison = work;
    comparison.urls = comparison_urls;
    comparison.url_capacity = sizeof comparison_urls;
    state = (visit_state){.rows = expected, .first = 1, .count = 4};
    assert(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &comparison, wide_input, sizeof wide_input,
        slots, 16, consume_full, &state, &track) == 4);
    assert(state.position == 4 && state.received == 0);

    options.first = 2;
    options.last = 3;
    state = (visit_state){.rows = expected, .first = 2, .count = 2};
    assert(mpd_dash_visit_stream_list_fragments_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, 16, consume_fragment, &state, &track) == 2);
    assert(state.position == 2);
    state = (visit_state){.rows = expected, .first = 2, .count = 2, .stop = 1};
    assert(mpd_dash_visit_stream_list_fragments_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, 16, consume_fragment, &state, &track) == 1);
    assert(state.position == 1);

    // A non-literal path near the end of a read cannot be borrowed unchanged.
    document[expected[3].offset + expected[3].length - 4] = '%';
    const int32_t rejected = mpd_dash_read_stream_snapshot_utf8(&source, options.max_declarations, &storage, &parse, &snapshot);
    assert(rejected < 0);
    puts("DASH source fragments preserve long URLs, byte ranges, duplicates, windows and short reads.");
}
