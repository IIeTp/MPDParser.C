#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum {
    short_value_bytes = 4143, long_value_bytes = 8243,
    block_bytes = 12 * 1024, document_capacity = 14 * 1024,
    url_capacity = 16 * 1024, resolved_capacity = 9 * 1024
};

typedef struct {
    mpd_xml_token tokens[64];
    mpd_xml_resolved names[64];
    mpd_xml_binding namespaces[16];
    mpd_xml_name depth[16];
    mpd_dash_track tracks[2];
} xml_storage;

typedef struct {
    uint8_t urls[url_capacity];
    mpd_dash_list_url rows[2];
    mpd_dash_list_range ranges[2];
} plan_storage;

typedef struct {
    int32_t length, calls;
} short_reader;

static xml_storage reference_xml, stream_xml;
static plan_storage reference_plan, stream_plan;
static uint8_t document[document_capacity], block[block_bytes], projected[document_capacity];
static uint8_t scratch[5 * resolved_capacity], reference_url[resolved_capacity], stream_url[resolved_capacity];
static uint32_t hash[4];
static mpd_dash_stream_list_run runs[4];

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "DASH long row check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                           \
        }                                                                       \
    } while (false)

static mpd_dash_workspace parse_space(xml_storage *storage)
{
    return (mpd_dash_workspace){
        .tokens = storage->tokens, .names = storage->names,
        .token_capacity = sizeof storage->tokens / sizeof *storage->tokens,
        .nesting = storage->depth, .max_depth = sizeof storage->depth / sizeof *storage->depth,
        .scope = storage->namespaces, .scope_capacity = sizeof storage->namespaces / sizeof *storage->namespaces,
        .tracks = storage->tracks, .track_capacity = sizeof storage->tracks / sizeof *storage->tracks
    };
}

static mpd_dash_plan_workspace plan_space(plan_storage *storage)
{
    return (mpd_dash_plan_workspace){
        .urls = storage->urls, .url_capacity = sizeof storage->urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch
    };
}

static mpd_dash_compact_list_workspace list_space(plan_storage *storage)
{
    return (mpd_dash_compact_list_workspace){.rows = storage->rows, .ranges = storage->ranges, .row_capacity = 2};
}

static int32_t read_short(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    short_reader *reader = context;
    ++reader->calls;
    if (offset < 0 || offset > reader->length || capacity < 0 || capacity > block_bytes)
        return -1;
    int32_t count = reader->length - offset;
    if (count > capacity)
        count = capacity;
    if (count > 61)
        count = 61;
    memcpy(destination, document + offset, (size_t)count);
    return count;
}

static int32_t write_value(int32_t position, int32_t length, uint8_t fill, bool malformed)
{
    static const char prefix[] = "../segments/";
    static const char suffix[] = ".m4s?auth=q%2F0&amp;value=abc";
    static const char bad_suffix[] = ".m4s?auth=q%2F0&bad;value=abc";
    static_assert(sizeof suffix == sizeof bad_suffix);
    memcpy(document + position, prefix, sizeof prefix - 1);
    memset(document + position + sizeof prefix - 1, fill, (size_t)length - sizeof prefix - sizeof suffix + 2);
    memcpy(document + position + length - sizeof suffix + 1, malformed ? bad_suffix : suffix, sizeof suffix - 1);
    return position + length;
}

static int32_t make_document(bool malformed, int32_t *first, int32_t *second)
{
    static const char header[] =
        "<MPD><Period><AdaptationSet><Representation id='v'><SegmentList>";
    static const char opening[] = "<SegmentURL media='";
    static const char middle[] = "'/><SegmentURL mediaRange=\"4294967297-4294967307\" media = '";
    static const char footer[] = "' /></SegmentList></Representation></AdaptationSet></Period></MPD>";
    static_assert(sizeof header + sizeof opening + sizeof middle + sizeof footer +
        short_value_bytes + long_value_bytes <= document_capacity);
    int32_t position = sizeof header - 1;
    memcpy(document, header, (size_t)position);
    *first = position;
    memcpy(document + position, opening, sizeof opening - 1);
    position = write_value(position + sizeof opening - 1, short_value_bytes, 'a', false);
    *second = position + 3;
    memcpy(document + position, middle, sizeof middle - 1);
    position = write_value(position + sizeof middle - 1, long_value_bytes, 'b', malformed);
    memcpy(document + position, footer, sizeof footer - 1);
    return position + sizeof footer - 1;
}

static int check_valid_rows(void)
{
    int32_t first, second;
    short_reader reader = {.length = make_document(false, &first, &second)};
    CHECK(first > 0 && second < block_bytes && reader.length > block_bytes);
    mpd_xml_token media, range;
    CHECK(mpd_dash_sparse_list_row_utf8(document, reader.length, first, &media, &range) == 0);
    CHECK(mpd_dash_sparse_list_row_utf8(document, reader.length, second, &media, &range) == 0);

    const mpd_dash_source source = {.read_at = read_short, .context = &reader, .length = reader.length};
    mpd_dash_stream_workspace storage = {
        .input = block, .input_capacity = MPD_DASH_STREAM_MIN_INPUT,
        .xml = projected, .xml_capacity = 512,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
    const mpd_dash_workspace parse = parse_space(&stream_xml), reference_parse = parse_space(&reference_xml);
    mpd_dash_snapshot reference;
    mpd_dash_stream_snapshot streamed;
    CHECK(mpd_dash_read_snapshot_utf8(document, reader.length, 2, &reference_parse, NULL, &reference) == 0);
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &streamed) == MPD_DASH_CAPACITY);
    storage.xml_capacity = sizeof projected;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &streamed) == 0);
    CHECK(streamed.run_count == 0 && streamed.snapshot.input_length == reader.length);
    storage.input_capacity = sizeof block;
    storage.xml_capacity = 512;
    reader.calls = 0;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &streamed) == 0);
    CHECK(reader.calls >= reader.length / 61 && streamed.run_count == 1);
    CHECK(streamed.snapshot.input_length < 512 && streamed.runs[0].rows == 2 && streamed.runs[0].has_range);
    CHECK(streamed.runs[0].source_first == first && streamed.runs[0].source_last > block_bytes);
    CHECK(streamed.runs[0].longest_value_bytes == long_value_bytes);
    CHECK(streamed.runs[0].long_prefixes == 2);

    static const uint8_t effective_url[] = "https://example.test/a/mpd.mpd";
    const mpd_dash_plan_options full = {
        .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
        .max_references = 2, .max_declarations = 2
    };
    const mpd_dash_plan_workspace work = plan_space(&stream_plan), reference_work = plan_space(&reference_plan);
    const mpd_dash_compact_list_workspace rows = list_space(&stream_plan), reference_rows = list_space(&reference_plan);
    mpd_dash_compact_list_plan plan, baseline;
    CHECK(mpd_dash_plan_affix_list_snapshot_track_utf8(&reference, 0, &full, &reference_work,
        &reference_rows, hash, 4, &baseline) == 0);
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(&streamed, 0, &full, &work, &rows, hash, 4, true,
        block, sizeof block, &plan) == 0);
    CHECK(plan.packed.track.segment_count == 2 && baseline.packed.track.segment_count == 2);
    memset(document, 0x5c, sizeof document);
    memset(block, 0x5c, sizeof block);
    memset(projected, 0x5c, sizeof projected);
    for (int32_t i = 0; i < 2; ++i) {
        mpd_dash_plan_segment actual, expected;
        CHECK(mpd_dash_compact_list_segment(&plan, &rows, i, &actual) == 0);
        CHECK(mpd_dash_compact_list_segment(&baseline, &reference_rows, i, &expected) == 0);
        CHECK(actual.number == expected.number && actual.resource.flags == expected.resource.flags);
        CHECK(actual.resource.first_byte == expected.resource.first_byte && actual.resource.last_byte == expected.resource.last_byte);
        const int32_t size = mpd_dash_write_packed_list_url_utf8(&plan.packed, stream_plan.urls,
            &actual.resource, stream_url, sizeof stream_url);
        const int32_t expected_size = mpd_dash_write_packed_list_url_utf8(&baseline.packed, reference_plan.urls,
            &expected.resource, reference_url, sizeof reference_url);
        CHECK(size >= (i == 0 ? short_value_bytes : long_value_bytes) && size == expected_size);
        CHECK(memcmp(stream_url, reference_url, (size_t)size) == 0);
    }
    return 0;
}

static int check_late_entity(void)
{
    int32_t first, second;
    short_reader reader = {.length = make_document(true, &first, &second)};
    const mpd_dash_source source = {.read_at = read_short, .context = &reader, .length = reader.length};
    const mpd_dash_stream_workspace storage = {
        .input = block, .input_capacity = sizeof block, .xml = projected, .xml_capacity = sizeof projected,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    mpd_dash_stream_snapshot streamed;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &streamed) == MPD_DASH_INVALID);
    return 0;
}

int main(void)
{
    CHECK(check_valid_rows() == 0);
    CHECK(check_late_entity() == 0);
    puts("Long DASH rows across chunk boundaries, fallback, ownership and late XML validation passed");
    return 0;
}
