#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum {
    short_value_bytes = 4143, long_value_bytes = 8243,
    block_bytes = 12 * 1024, canonical_block_bytes = 20 * 1024,
    document_capacity = 2 * canonical_block_bytes, url_capacity = canonical_block_bytes,
    resolved_capacity = 9 * 1024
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
    int32_t length, calls, capacity_limit;
    const uint8_t *input;
} short_reader;

static xml_storage reference_xml, stream_xml;
static plan_storage reference_plan, stream_plan;
static uint8_t document[document_capacity], block[block_bytes], projected[document_capacity];
static uint8_t canonical_block[canonical_block_bytes];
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
    if (offset < 0 || offset > reader->length || capacity < 0 || capacity > reader->capacity_limit)
        return -1;
    int32_t count = reader->length - offset;
    if (count > capacity)
        count = capacity;
    if (count > 61)
        count = 61;
    const uint8_t *input = reader->input ? reader->input : document;
    memcpy(destination, input + offset, (size_t)count);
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
    short_reader reader = {.length = make_document(false, &first, &second), .capacity_limit = block_bytes};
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
    short_reader reader = {.length = make_document(true, &first, &second), .capacity_limit = block_bytes};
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

static int check_canonical_query_scratch(void)
{
    static const char header[] =
        "<MPD><Period><AdaptationSet><Representation id='v'><SegmentList><SegmentURL media=\"";
    static const char query[] = "https://example.test/a/media.m4s?sig=";
    static const char suffix[] =
        "&amp;n=0\" mediaRange='10-20'/></SegmentList></Representation></AdaptationSet></Period></MPD>";
    static const uint8_t tail[] = "&n=0", effective_url[] = "https://example.test/a/mpd.mpd";
    enum { head_bytes = MPD_DASH_STREAM_INITIAL_INPUT + 64, scratch_bytes = 15 };
    static_assert(sizeof header + head_bytes + sizeof suffix <= document_capacity);
    const int32_t head = sizeof header - 1;
    memcpy(document, header, (size_t)head);
    memcpy(document + head, query, sizeof query - 1);
    memset(document + head + sizeof query - 1, 'a', head_bytes - (sizeof query - 1));
    memcpy(document + head + head_bytes, suffix, sizeof suffix - 1);
    short_reader reader = {
        .length = head + head_bytes + sizeof suffix - 1, .capacity_limit = canonical_block_bytes
    };
    const mpd_dash_source source = {.read_at = read_short, .context = &reader, .length = reader.length};
    const mpd_dash_stream_workspace storage = {
        .input = canonical_block, .input_capacity = sizeof canonical_block,
        .xml = projected, .xml_capacity = 512,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    mpd_dash_stream_snapshot snapshot;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &snapshot) == 0);
    CHECK(snapshot.run_count == 1 && snapshot.runs[0].rows == 1);

    const mpd_dash_plan_options options = {
        .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
        .max_references = 2, .max_declarations = 2
    };
    const mpd_dash_compact_list_workspace rows = list_space(&stream_plan);
    const int32_t url_bytes = head_bytes + sizeof tail - 1;
    uint8_t query_scratch[scratch_bytes];
    mpd_dash_plan_workspace work = plan_space(&stream_plan);
    work.url_capacity = options.effective_url_length + url_bytes;
    work.scratch = canonical_block + sizeof "<SegmentURL media=\"" - 2;
    work.scratch_capacity = scratch_bytes;
    mpd_dash_compact_list_plan plan;
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4, true,
        canonical_block, sizeof canonical_block, &plan) == MPD_DASH_CAPACITY);
    work.scratch = query_scratch;
    work.scratch_capacity = scratch_bytes - 1;
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4, true,
        canonical_block, sizeof canonical_block, &plan) == MPD_DASH_CAPACITY);
    work.scratch_capacity = scratch_bytes;
    --work.url_capacity;
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4, true,
        canonical_block, sizeof canonical_block, &plan) == MPD_DASH_CAPACITY);
    ++work.url_capacity;
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4, true,
        canonical_block, sizeof canonical_block, &plan) == 0);
    CHECK(plan.packed.track.url_bytes == work.url_capacity && plan.packed.track.segment_count == 1);

    mpd_dash_plan_segment expanded_rows[2];
    mpd_dash_plan_workspace expanded = work;
    expanded.segments = expanded_rows;
    expanded.segment_capacity = 2;
    expanded.urls = reference_plan.urls;
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = 4};
    mpd_dash_track_plan direct;
    --expanded.scratch_capacity;
    CHECK(mpd_dash_plan_source_track_utf8(&snapshot, 0, &options, &expanded, &list, canonical_block,
        sizeof canonical_block, &direct) == MPD_DASH_CAPACITY);
    ++expanded.scratch_capacity;
    --expanded.url_capacity;
    CHECK(mpd_dash_plan_source_track_utf8(&snapshot, 0, &options, &expanded, &list, canonical_block,
        sizeof canonical_block, &direct) == MPD_DASH_CAPACITY);
    ++expanded.url_capacity;
    CHECK(mpd_dash_plan_source_track_utf8(&snapshot, 0, &options, &expanded, &list, canonical_block,
        sizeof canonical_block, &direct) == 0);
    CHECK(direct.url_bytes == expanded.url_capacity && direct.segment_count == 1);
    CHECK(expanded_rows[0].number == 1 && expanded_rows[0].resource.first_byte == 10 &&
        expanded_rows[0].resource.last_byte == 20 && expanded_rows[0].resource.flags == MPD_DASH_LOCATION_RANGE &&
        expanded_rows[0].resource.length == url_bytes &&
        memcmp(expanded.urls + expanded_rows[0].resource.offset, query, sizeof query - 1) == 0 &&
        memcmp(expanded.urls + expanded_rows[0].resource.offset + head_bytes, tail, sizeof tail - 1) == 0);

    memset(document, 0x5c, sizeof document);
    memset(canonical_block, 0x5c, sizeof canonical_block);
    mpd_dash_plan_segment segment;
    CHECK(mpd_dash_compact_list_segment(&plan, &rows, 0, &segment) == 0);
    CHECK(segment.number == 1 && segment.resource.flags == MPD_DASH_LOCATION_RANGE &&
        segment.resource.first_byte == 10 && segment.resource.last_byte == 20);
    CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, stream_plan.urls, &segment.resource,
        canonical_block, url_bytes) == url_bytes);
    CHECK(memcmp(canonical_block, query, sizeof query - 1) == 0);
    for (int32_t i = sizeof query - 1; i < head_bytes; ++i)
        CHECK(canonical_block[i] == 'a');
    CHECK(memcmp(canonical_block + head_bytes, tail, sizeof tail - 1) == 0);
    return 0;
}

static int check_relative_scratch(const char *prefix, const char *resolved_prefix, bool borrowed)
{
    static const char header[] =
        "<MPD><Period><AdaptationSet><Representation id='v'><SegmentList>";
    static const char opener[] = "<SegmentURL media=\"";
    static const char closer[] = "\"/>";
    static const char footer[] = "</SegmentList></Representation></AdaptationSet></Period></MPD>";
    static const uint8_t effective_url[] = "https://example.test/a/mpd.mpd";
    static const uint8_t directory[] = "https://example.test/a/";
    enum { stem_bytes = MPD_DASH_STREAM_INITIAL_INPUT + 64, scratch_bytes = 5 * 256 };
    const int32_t prefix_bytes = (int32_t)strlen(prefix);
    const int32_t resolved_prefix_bytes = (int32_t)strlen(resolved_prefix);
    int32_t cursor = sizeof header - 1;
    memcpy(document, header, (size_t)cursor);
    for (uint8_t numeral = '0'; numeral <= '1'; ++numeral) {
        memcpy(document + cursor, opener, sizeof opener - 1);
        cursor += sizeof opener - 1;
        memcpy(document + cursor, prefix, (size_t)prefix_bytes);
        cursor += prefix_bytes;
        memset(document + cursor, 'a', stem_bytes);
        cursor += stem_bytes;
        document[cursor++] = numeral;
        memcpy(document + cursor, ".m4s", 4);
        cursor += 4;
        memcpy(document + cursor, closer, sizeof closer - 1);
        cursor += sizeof closer - 1;
    }
    memcpy(document + cursor, footer, sizeof footer - 1);
    short_reader reader = {.length = cursor + sizeof footer - 1, .capacity_limit = canonical_block_bytes};
    const mpd_dash_source source = {.read_at = read_short, .context = &reader, .length = reader.length};
    const mpd_dash_stream_workspace storage = {
        .input = canonical_block, .input_capacity = sizeof canonical_block,
        .xml = projected, .xml_capacity = 512,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    mpd_dash_stream_snapshot snapshot;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &snapshot) == 0);
    CHECK(snapshot.run_count == 1 && snapshot.runs[0].rows == 2);
    const mpd_dash_plan_options options = {
        .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
        .max_references = 2, .max_declarations = 2
    };
    const mpd_dash_compact_list_workspace rows = list_space(&stream_plan);
    const int32_t url_bytes = sizeof directory - 1 + resolved_prefix_bytes + stem_bytes + 5;
    mpd_dash_plan_workspace work = plan_space(&stream_plan);
    work.scratch_capacity = scratch_bytes;
    work.url_capacity = options.effective_url_length + url_bytes + 1;
    mpd_dash_compact_list_plan plan;
    if (borrowed) {
        work.scratch = canonical_block + sizeof opener - 2;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4,
            16, true, canonical_block, sizeof canonical_block, &plan) == MPD_DASH_CAPACITY);
        work.scratch = scratch;
    } else {
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4,
            16, true, canonical_block, sizeof canonical_block, &plan) == MPD_DASH_CAPACITY);
        work.scratch_capacity = sizeof scratch;
    }
    --work.url_capacity;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4,
        16, true, canonical_block, sizeof canonical_block, &plan) == MPD_DASH_CAPACITY);
    ++work.url_capacity;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4,
        16, true, canonical_block, sizeof canonical_block, &plan) == 0);
    CHECK(plan.packed.track.url_bytes == work.url_capacity && plan.packed.track.segment_count == 2);

    memset(document, 0x5c, sizeof document);
    memset(canonical_block, 0x5c, sizeof canonical_block);
    memset(scratch, 0x5c, sizeof scratch);
    for (int32_t i = 0; i < 2; ++i) {
        mpd_dash_plan_segment segment;
        CHECK(mpd_dash_compact_list_segment(&plan, &rows, i, &segment) == 0);
        CHECK(segment.number == i + 1 && segment.resource.flags == 0);
        CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, stream_plan.urls, &segment.resource,
            canonical_block, url_bytes) == url_bytes);
        CHECK(memcmp(canonical_block, directory, sizeof directory - 1) == 0);
        CHECK(memcmp(canonical_block + sizeof directory - 1, resolved_prefix, (size_t)resolved_prefix_bytes) == 0);
        for (int32_t j = sizeof directory - 1 + resolved_prefix_bytes; j < url_bytes - 5; ++j)
            CHECK(canonical_block[j] == 'a');
        CHECK(canonical_block[url_bytes - 5] == '0' + i);
        CHECK(memcmp(canonical_block + url_bytes - 4, ".m4s", 4) == 0);
    }
    return 0;
}

static int check_repeated_window(void)
{
    static const char header[] = "<MPD><Period><AdaptationSet><Representation id='v'><SegmentList>";
    static const char opening[] = "<SegmentURL media=\"";
    static const char query[] = "https://example.test/a/media.m4s?sig=";
    static const char endings[][sizeof "\" mediaRange='10-20'/>"] = {"\" mediaRange='10-20'/>", "\" mediaRange='30-40'/>"};
    static const char footer[] = "</SegmentList></Representation></AdaptationSet></Period></MPD>";
    static const char suffix[] = "&amp;x=1";
    static const uint8_t base[] = "https://example.test/a/mpd.mpd";
    enum { head_bytes = 63 * 1024 + 64, narrow_capacity = 5120 };
    static_assert(sizeof header + 2 * (head_bytes + sizeof opening + sizeof suffix + sizeof endings[0]) +
        sizeof footer <= MPD_DASH_STREAM_MAX_INPUT);
    static uint8_t source_bytes[MPD_DASH_STREAM_MAX_INPUT], input[MPD_DASH_STREAM_MAX_INPUT];
    static uint8_t urls[head_bytes + 128], wide_scratch[5 * (head_bytes + 128) / 2];
    int32_t position = sizeof header - 1, last_digit = 0;
    memcpy(source_bytes, header, (size_t)position);
    for (int32_t row = 0; row < 2; ++row) {
        memcpy(source_bytes + position, opening, sizeof opening - 1);
        position += sizeof opening - 1;
        memcpy(source_bytes + position, query, sizeof query - 1);
        position += sizeof query - 1;
        const int32_t bytes = head_bytes - (sizeof query - 1);
        memset(source_bytes + position, 'a', (size_t)bytes);
        position += bytes;
        memcpy(source_bytes + position, suffix, sizeof suffix - 1);
        last_digit = position + sizeof suffix - 2;
        position += sizeof suffix - 1;
        memcpy(source_bytes + position, endings[row], sizeof endings[row] - 1);
        position += sizeof endings[row] - 1;
    }
    memcpy(source_bytes + position, footer, sizeof footer - 1);
    short_reader reader = {.length = position + sizeof footer - 1, .capacity_limit = sizeof input, .input = source_bytes};
    const mpd_dash_source source = {.read_at = read_short, .context = &reader, .length = reader.length};
    const mpd_dash_stream_workspace storage = {.input = input, .input_capacity = sizeof input,
        .xml = projected, .xml_capacity = 512, .runs = runs, .run_capacity = sizeof runs / sizeof *runs};
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    const mpd_dash_plan_options options = {.effective_url = base, .effective_url_length = sizeof base - 1,
        .last = 1, .max_references = 2, .max_declarations = 2};
    const mpd_dash_compact_list_workspace rows = list_space(&stream_plan);
    mpd_dash_plan_workspace work = {.urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = narrow_capacity};
    mpd_dash_stream_snapshot snapshot;
    mpd_dash_compact_list_plan plan;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &snapshot) == 0);
    CHECK(snapshot.run_count == 1 && snapshot.runs[0].rows == 2);
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4,
        16, true, input, sizeof input, &plan) == 0);
    CHECK(plan.packed.track.segment_count == 1);

    source_bytes[last_digit] = '2';
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &storage, &parse, &snapshot) == 0);
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4,
        16, true, input, sizeof input, &plan) == MPD_DASH_CAPACITY);
    work.scratch = wide_scratch;
    work.scratch_capacity = sizeof wide_scratch;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 4,
        16, true, input, sizeof input, &plan) == 0);
    CHECK(plan.packed.track.segment_count == 1);
    mpd_dash_plan_segment segment;
    CHECK(mpd_dash_compact_list_segment(&plan, &rows, 0, &segment) == 0);
    CHECK(segment.number == 1 && segment.resource.first_byte == 10 && segment.resource.last_byte == 20);
    CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, urls, &segment.resource, input, sizeof input)
        == head_bytes + 4);
    CHECK(memcmp(input + head_bytes, "&x=1", 4) == 0);
    return 0;
}

int main(void)
{
    CHECK(check_valid_rows() == 0);
    CHECK(check_late_entity() == 0);
    CHECK(check_canonical_query_scratch() == 0);
    CHECK(check_relative_scratch("", "", true) == 0);
    CHECK(check_relative_scratch("v/", "v/", true) == 0);
    CHECK(check_relative_scratch("v/../", "", false) == 0);
    CHECK(check_relative_scratch("%76/", "v/", false) == 0);
    CHECK(check_repeated_window() == 0);
    puts("Long DASH rows across chunk boundaries, fallback, ownership and late XML validation passed");
    return 0;
}
