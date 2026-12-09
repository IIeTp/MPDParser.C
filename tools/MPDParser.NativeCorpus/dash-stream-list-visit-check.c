#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { row_count = 160, payload_bytes = 8192, read_bytes = 8448, slot_count = 256 };
static uint8_t document[(row_count + 20) * (payload_bytes + 192)];
static uint8_t input[read_bytes], xml[2048], urls[16768], scratch[1920];
static mpd_xml_token tokens[96];
static mpd_xml_resolved names[96];
static mpd_xml_binding namespaces[16];
static mpd_xml_name depth[16];
static mpd_dash_track tracks[4];
static mpd_dash_stream_list_run runs[8];
static mpd_dash_stream_list_slot slots[slot_count];
static const uint8_t effective_url[] = "https://example.test/a/manifest.mpd";

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "DASH stream list check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                           \
        }                                                                       \
    } while (false)

typedef struct {
    int32_t length, max_read, fail_from;
    int64_t read_bytes;
} source_data;

typedef struct {
    int32_t first, seen, stop;
    bool matches;
} visit_state;

static int32_t read_at(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    source_data *source = context;
    if (offset >= source->fail_from)
        return -1;
    int32_t left = source->length - offset;
    if (left > source->max_read)
        left = source->max_read;
    const int32_t count = left < capacity ? left : capacity;
    memcpy(destination, document + offset, (size_t)count);
    source->read_bytes += count;
    return count;
}

static int32_t append_row(int32_t position, int32_t row, bool duplicate)
{
    char *bytes = (char *)document;
    position += sprintf(bytes + position, "<d:SegmentURL media='%s",
        duplicate ? "HTTPS://example.test/a/" : "");
    memset(bytes + position, 'a' + row % 26, payload_bytes);
    position += payload_bytes;
    return position + sprintf(bytes + position, "/%03d.m4s?x=1%s2=2' mediaRange='%d-%d'/>\n",
        row, duplicate ? "&#38;" : "&amp;", row * 1024, row * 1024 + 1023);
}

static int32_t build_document(void)
{
    char *bytes = (char *)document;
    int32_t position = sprintf(bytes, "<d:MPD xmlns:d='urn:mpeg:dash:schema:mpd:2011'>"
        "<d:Period><d:AdaptationSet><d:SegmentList><d:Initialization sourceURL='init.mp4'/>"
        "<d:SegmentURL media='init.mp4'/><d:SegmentURL/>\n");
    for (int32_t row = 0; row < row_count; ++row) {
        position = append_row(position, row, false);
        if (row % 13 == 0)
            position = append_row(position, row, true);
    }
    return position + sprintf(bytes + position, "</d:SegmentList><d:Representation id='v'/>"
        "</d:AdaptationSet></d:Period></d:MPD>");
}

static bool consume(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    visit_state *state = context;
    static const char prefix[] = "https://example.test/a/";
    char suffix[32];
    const int32_t row = state->first + position - 1;
    const int32_t bytes = snprintf(suffix, sizeof suffix, "/%03d.m4s?x=1&2=2", row);
    state->matches = position == state->seen && segment->number == (int64_t)row + 1 &&
        segment->time == 0 && segment->duration == 0 && segment->resource.length == length &&
        segment->resource.flags == MPD_DASH_LOCATION_RANGE &&
        segment->resource.first_byte == row * 1024 && segment->resource.last_byte == row * 1024 + 1023 &&
        length == sizeof prefix - 1 + payload_bytes + bytes && memcmp(url, prefix, sizeof prefix - 1) == 0 &&
        memcmp(url + sizeof prefix - 1 + payload_bytes, suffix, (size_t)bytes) == 0;
    for (int32_t i = 0; state->matches && i < payload_bytes; ++i)
        state->matches = url[sizeof prefix - 1 + (size_t)i] == 'a' + row % 26;
    ++state->seen;
    return state->matches && state->seen != state->stop;
}

static bool consume_collision(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    static const char *const urls[] = {
        "https://example.test/a/short-01191d.m4s", "https://example.test/a/short-02ca89.m4s"};
    visit_state *state = context;
    state->matches = position == state->seen && position < 2 && segment->number == (int64_t)position + 1 &&
        (size_t)length == strlen(urls[position]) && memcmp(url, urls[position], (size_t)length) == 0;
    ++state->seen;
    return state->matches;
}

static bool consume_wide(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    enum { wide_value = 65536 };
    static const char prefix[] = "https://example.test/clip.m4s?auth=";
    static const char tail[] = "&tail=1";
    visit_state *state = context;
    state->matches = position == state->seen && position < 2 && segment->number == (int64_t)position + 1 &&
        length == wide_value + sizeof prefix + sizeof tail - 2 && memcmp(url, prefix, sizeof prefix - 1) == 0 &&
        memcmp(url + length - (sizeof tail - 1), tail, sizeof tail - 1) == 0;
    for (int32_t i = 0; state->matches && i < wide_value; ++i)
        state->matches = url[sizeof prefix - 1 + (size_t)i] == 'a' + position;
    ++state->seen;
    return state->matches;
}

static bool consume_numeric(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    static const char *const urls[] = {
        "https://example.test/part/0.m4s", "https://example.test/part/007.m4s", "https://example.test/part/8.m4s"};
    visit_state *state = context;
    state->matches = position == state->seen && position < 3 && segment->number == (int64_t)position + 1 &&
        (size_t)length == strlen(urls[position]) && memcmp(url, urls[position], (size_t)length) == 0;
    ++state->seen;
    return state->matches;
}

int main(void)
{
    source_data file = {.length = build_document(), .max_read = read_bytes, .fail_from = INT32_MAX};
    CHECK((size_t)file.length < sizeof document);
    const mpd_dash_source source = {.read_at = read_at, .context = &file, .length = file.length};
    const mpd_dash_stream_workspace storage = {
        .input = input, .input_capacity = sizeof input, .xml = xml, .xml_capacity = sizeof xml,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs};
    const mpd_dash_workspace parse = {.tokens = tokens, .names = names, .token_capacity = 96,
        .scope = namespaces, .scope_capacity = 16, .nesting = depth, .max_depth = 16,
        .tracks = tracks, .track_capacity = 4};
    const mpd_dash_plan_workspace work = {.urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch};
    mpd_dash_plan_options options = {.effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
        .max_references = row_count, .max_declarations = row_count + 20};
    mpd_dash_stream_snapshot snapshot;
    mpd_dash_track_plan track;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, options.max_declarations, &storage, &parse, &snapshot) == 0);
    int32_t projected_rows = 0;
    for (int32_t i = 0; i < snapshot.run_count; ++i)
        projected_rows += snapshot.runs[i].rows;
    CHECK(projected_rows > row_count);

    visit_state state = {.first = 1, .matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, slot_count, consume, &state, &track) == row_count);
    CHECK(state.matches && state.seen == row_count && track.segment_count == row_count);
    CHECK(track.kind == MPD_DASH_ADDRESS_LIST && track.initialization.length == sizeof "https://example.test/a/init.mp4" - 1);
    CHECK(memcmp(urls + track.initialization.offset, "https://example.test/a/init.mp4", (size_t)track.initialization.length) == 0);
    CHECK(track.url_bytes == track.base_url.length + track.initialization.length);

    file.max_read = 437;
    options.first = 18;
    options.last = 115;
    state = (visit_state){.first = options.first, .matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, slot_count, consume, &state, &track) == 98);
    CHECK(state.matches && state.seen == 98 && track.segment_count == 98);

    state = (visit_state){.first = options.first, .stop = 7, .matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, slot_count, consume, &state, &track) == 7);
    CHECK(state.matches && state.seen == 7 && track.segment_count == 7);

    options.first = 0;
    options.last = 0;
    state = (visit_state){.first = 1, .matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, 1, consume, &state, &track) == MPD_DASH_CAPACITY);
    CHECK(state.matches && state.seen == 1 && track.segment_count == 0);

    file.fail_from = 4 * read_bytes;
    state = (visit_state){.first = 1, .matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, slot_count, consume, &state, &track) == MPD_DASH_INVALID);
    CHECK(state.matches && state.seen > 0 && state.seen < row_count && track.segment_count == 0);

    // Both URLs map to the same 32-bit hash. Only the exact repeat is dropped.
    static const char collision[] = "<MPD><Period><AdaptationSet><SegmentList>"
        "<SegmentURL media='short-01191d.m4s'/><SegmentURL media='short-02ca89.m4s'/>"
        "<SegmentURL media='short-01191d.m4s'/></SegmentList><Representation id='v'/>"
        "</AdaptationSet></Period></MPD>";
    memcpy(document, collision, sizeof collision);
    file = (source_data){.length = sizeof collision - 1, .max_read = read_bytes, .fail_from = INT32_MAX};
    mpd_dash_source small = source;
    small.length = file.length;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&small, options.max_declarations, &storage, &parse, &snapshot) == 0);
    state = (visit_state){.matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        slots, 2, consume_collision, &state, &track) == 2);
    CHECK(state.matches && state.seen == 2);

    static const char numbered[] = "<MPD><Period><AdaptationSet><SegmentList>"
        "<SegmentURL media='../part/0.m4s'/><SegmentURL media='../part/007.m4s'/>"
        "<SegmentURL media='../part/8.m4s'/></SegmentList><Representation id='v'/>"
        "</AdaptationSet></Period></MPD>";
    memcpy(document, numbered, sizeof numbered);
    file.length = small.length = sizeof numbered - 1;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&small, options.max_declarations, &storage, &parse, &snapshot) == 0);
    state = (visit_state){.matches = true};
    file.read_bytes = 0;
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        NULL, 0, consume_numeric, &state, &track) == 3 && state.matches && state.seen == 3);
    CHECK(snapshot.run_count == 1 && file.read_bytes == snapshot.runs[0].source_last - snapshot.runs[0].source_first);
    mpd_dash_stream_list_slot unused_slot = {.hash = 42, .row = 17};
    state = (visit_state){.matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        &unused_slot, 1, consume_numeric, &state, &track) == 3 && state.matches && state.seen == 3);
    CHECK(unused_slot.hash == 42 && unused_slot.row == 17);
    mpd_dash_plan_options limited = options;
    limited.max_declarations = 2;
    state = (visit_state){.matches = true};
    file.read_bytes = 0;
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &limited, &work, input, sizeof input,
        NULL, 0, consume_numeric, &state, &track) == MPD_DASH_ITEM_LIMIT && state.seen == 0 && file.read_bytes == 0);
    char *third = strstr((char *)document, "8.m4s");
    CHECK(third);
    *third = '7';
    CHECK(mpd_dash_read_stream_snapshot_utf8(&small, options.max_declarations, &storage, &parse, &snapshot) == 0);
    state = (visit_state){.matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        NULL, 0, consume_numeric, &state, &track) == MPD_DASH_COMPACT_UNSUPPORTED && state.seen == 0);

    static const char mixed[] = "<MPD><Period><AdaptationSet><SegmentList>"
        "<SegmentURL media='../part/0.m4s' index='other.idx'/>"
        "<SegmentURL media='../part/0.m4s'/><SegmentURL media='../part/8.m4s'/>"
        "</SegmentList><Representation id='v'/></AdaptationSet></Period></MPD>";
    memcpy(document, mixed, sizeof mixed);
    file.length = small.length = sizeof mixed - 1;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&small, options.max_declarations, &storage, &parse, &snapshot) == 0);
    CHECK(snapshot.run_count == 1);
    state = (visit_state){.matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, input, sizeof input,
        NULL, 0, consume_numeric, &state, &track) == MPD_DASH_COMPACT_UNSUPPORTED && state.seen == 0);

    static uint8_t wide_input[67584], wide_urls[67584];
    mpd_dash_stream_workspace wide_storage = storage;
    wide_storage.input = wide_input;
    wide_storage.input_capacity = sizeof wide_input;
    char *bytes = (char *)document;
    int32_t position = sprintf(bytes, "<MPD><Period><AdaptationSet><SegmentList>");
    for (int32_t row = 0; row < 3; ++row) {
        position += sprintf(bytes + position, "<SegmentURL media='https://example.test/clip.m4s?auth=");
        memset(bytes + position, 'a' + (row & 1), 65536);
        position += 65536;
        position += sprintf(bytes + position, "&amp;tail=1'/>");
    }
    position += sprintf(bytes + position, "</SegmentList><Representation id='v'/></AdaptationSet></Period></MPD>");
    file.length = small.length = position;
    file.max_read = 531;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&small, options.max_declarations, &wide_storage, &parse, &snapshot) == 0);
    state = (visit_state){.matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &work, wide_input, sizeof wide_input,
        slots, slot_count, consume_wide, &state, &track) == MPD_DASH_CAPACITY);
    CHECK(state.matches && state.seen == 2);
    mpd_dash_plan_workspace wide_work = work;
    wide_work.urls = wide_urls;
    wide_work.url_capacity = sizeof wide_urls;
    state = (visit_state){.matches = true};
    CHECK(mpd_dash_visit_stream_list_track_utf8(&snapshot, 0, &options, &wide_work, wide_input, sizeof wide_input,
        slots, slot_count, consume_wide, &state, &track) == 2 && state.matches && state.seen == 2);
    puts("DASH source list preserves long decoded URLs, exact deduplication, ranges, and callback windows.");
    return 0;
}
