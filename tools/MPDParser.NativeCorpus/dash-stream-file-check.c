#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { entry_count = 64, row_capacity = 128, hash_capacity = 2 * row_capacity };

typedef struct {
    mpd_xml_token tokens[256];
    mpd_xml_resolved names[256];
    mpd_xml_name depth[16];
    mpd_xml_binding bindings[24];
    mpd_dash_track tracks[4];
} xml_storage;

typedef struct {
    mpd_dash_list_url rows[row_capacity];
    mpd_dash_list_range ranges[row_capacity];
    uint8_t urls[16384];
} list_storage;

typedef struct {
    const uint8_t *bytes;
    int32_t size, max_return, fail_at, failure, calls;
} short_reader;

static xml_storage whole_xml, chunk_xml;
static list_storage whole_list, chunk_list;
static mpd_dash_stream_list_run runs[16];
static uint32_t hash[hash_capacity];
static uint8_t document[16384], chunk[2048], projected[4096], scratch[5 * 512];
static uint8_t output[512], expected_output[512];
static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd?token=u%2Fv#position";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_capacity, .max_declarations = row_capacity
};

#define CHECK(condition)                                                                  \
    do {                                                                                  \
        if (!(condition)) {                                                               \
            fprintf(stderr, "DASH stream file check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                     \
        }                                                                                 \
    } while (false)

static int32_t read_short(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    short_reader *reader = context;
    ++reader->calls;
    if (offset < 0 || offset > reader->size || capacity < 0 || capacity > (int32_t)sizeof chunk)
        return -1;
    if (offset >= reader->fail_at)
        return reader->failure;
    int32_t count = reader->size - offset;
    if (count > reader->fail_at - offset)
        count = reader->fail_at - offset;
    if (count > reader->max_return)
        count = reader->max_return;
    if (count > capacity)
        count = capacity;
    memcpy(destination, reader->bytes + offset, (size_t)count);
    return count;
}

static mpd_dash_workspace parse_space(xml_storage *storage)
{
    return (mpd_dash_workspace){
        .tokens = storage->tokens, .names = storage->names,
        .token_capacity = sizeof storage->tokens / sizeof *storage->tokens,
        .nesting = storage->depth, .max_depth = sizeof storage->depth / sizeof *storage->depth,
        .scope = storage->bindings, .scope_capacity = sizeof storage->bindings / sizeof *storage->bindings,
        .tracks = storage->tracks, .track_capacity = sizeof storage->tracks / sizeof *storage->tracks
    };
}

static mpd_dash_plan_workspace plan_space(list_storage *storage)
{
    return (mpd_dash_plan_workspace){
        .urls = storage->urls, .url_capacity = sizeof storage->urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch
    };
}

static mpd_dash_compact_list_workspace list_space(list_storage *storage)
{
    return (mpd_dash_compact_list_workspace){
        .rows = storage->rows, .ranges = storage->ranges, .row_capacity = row_capacity
    };
}

static bool matching_location(mpd_dash_location a, const uint8_t *a_urls,
    mpd_dash_location b, const uint8_t *b_urls)
{
    return a.length == b.length && a.flags == b.flags &&
        a.first_byte == b.first_byte && a.last_byte == b.last_byte &&
        memcmp(a_urls + a.offset, b_urls + b.offset, (size_t)a.length) == 0;
}

static bool matching_plan(mpd_dash_track_plan a, mpd_dash_track_plan b)
{
    return a.kind == b.kind && a.segment_count == b.segment_count &&
        a.timescale == b.timescale && a.presentation_time_offset == b.presentation_time_offset &&
        matching_location(a.base_url, whole_list.urls, b.base_url, chunk_list.urls) &&
        matching_location(a.initialization, whole_list.urls, b.initialization, chunk_list.urls) &&
        matching_location(a.index, whole_list.urls, b.index, chunk_list.urls);
}

static bool matching_row(mpd_dash_plan_segment a, mpd_dash_plan_segment b)
{
    return a.number == b.number && a.time == b.time && a.duration == b.duration &&
        a.resource.flags == b.resource.flags && a.resource.first_byte == b.resource.first_byte &&
        a.resource.last_byte == b.resource.last_byte;
}

static int32_t read_stream(short_reader *reader, const mpd_dash_workspace *parse, mpd_dash_stream_snapshot *snapshot)
{
    const mpd_dash_source source = {.read_at = read_short, .context = reader, .length = reader->size};
    const mpd_dash_stream_workspace storage = {
        .input = chunk, .input_capacity = sizeof chunk,
        .xml = projected, .xml_capacity = sizeof projected,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
    return mpd_dash_read_stream_snapshot_utf8(&source, 16, &storage, parse, snapshot);
}

static int compact_parity(const mpd_dash_snapshot *whole, const mpd_dash_stream_snapshot *streamed,
    int32_t ordinal, const mpd_dash_plan_options *options, int32_t count, bool prove_ownership)
{
    const mpd_dash_plan_workspace reference_work = plan_space(&whole_list), work = plan_space(&chunk_list);
    const mpd_dash_compact_list_workspace reference_saved = list_space(&whole_list), saved = list_space(&chunk_list);
    mpd_dash_compact_list_plan reference, plan;
    CHECK(mpd_dash_plan_affix_list_snapshot_track_utf8(whole, ordinal, options, &reference_work,
        &reference_saved, hash, hash_capacity, &reference) == 0);
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(streamed, ordinal, options, &work, &saved, hash,
        hash_capacity, true, chunk, sizeof chunk, &plan) == 0);
    CHECK(reference.packed.track.segment_count == count);
    CHECK(reference.first_number == plan.first_number);
    CHECK(matching_plan(reference.packed.track, plan.packed.track));
    if (prove_ownership) {
        memset(document, 0x5c, sizeof document);
        memset(chunk, 0x5c, sizeof chunk);
        memset(projected, 0x5c, sizeof projected);
        memset(&chunk_xml, 0x5c, sizeof chunk_xml);
        memset(scratch, 0x5c, sizeof scratch);
        memset(runs, 0x5c, sizeof runs);
    }

    for (int32_t i = 0; i < count; ++i) {
        mpd_dash_plan_segment expected, actual;
        CHECK(mpd_dash_compact_list_segment(&reference, &reference_saved, i, &expected) == 0);
        CHECK(mpd_dash_compact_list_segment(&plan, &saved, i, &actual) == 0);
        const int32_t expected_size = mpd_dash_write_packed_list_url_utf8(&reference.packed, whole_list.urls,
            &expected.resource, expected_output, sizeof expected_output);
        const int32_t size = mpd_dash_write_packed_list_url_utf8(&plan.packed, chunk_list.urls,
            &actual.resource, output, sizeof output);
        CHECK(size >= 0 && size == expected_size && matching_row(actual, expected));
        CHECK(memcmp(output, expected_output, (size_t)size) == 0);
    }
    return 0;
}

static int32_t make_document(bool ranges, bool mismatch)
{
    static const char header[] =
        "<?xml version='1.0'?><MPD xmlns='urn:mpeg:dash:schema:mpd:2011'"
        " xmlns:d='urn:mpeg:dash:schema:mpd:2011' xmlns:f='urn:foreign'><Period>"
        "<BaseURL>../assets/</BaseURL><SegmentList><Initialization sourceURL='init.m4s' range='0-31'/>";
    static const char footer[] =
        "</SegmentList><AdaptationSet><Representation id='a'/><Representation id='b'/></AdaptationSet>"
        "</Period></MPD>";
    size_t size = sizeof header - 1;
    memcpy(document, header, size);
    for (int32_t i = 0; i < entry_count; ++i) {
        const char *separator = i == 22 ?
            "\r\n<!-- <SegmentURL media='ignored'/> <SegmentURL media='ignored-again'/> -->\t" :
            (i & 1 ? "\r\n\t" : "");
        const char *escape = i & 1 ? "&amp;" : "&#38;";
        const char *fragment = mismatch && i == entry_count - 1 ? "#different" : "#track";
        const char *format = ranges && (i & 1)
            ? "%s<SegmentURL mediaRange='32-63' media = \"video/%d.m4s?m=%%2F%d%sx=2%s\" />"
            : "%s<SegmentURL media='video/%d.m4s?m=%%2F%d%sx=2%s'/>";
        int written = snprintf((char *)document + size, sizeof document - size, format,
            separator, (int)i, (int)i, escape, fragment);
        if (written <= 0 || (size_t)written >= sizeof document - size)
            return -1;
        size += (size_t)written;
    }
    if (ranges) {
        static const char extra[] =
            "<![CDATA[<SegmentURL media='not-an-element'/>]]>"
            "<f:SegmentURL media='foreign-prefixed.m4s'/>"
            "<SegmentURL xmlns='urn:foreign' media='foreign-default.m4s'/>"
            "<d:SegmentURL media='dash-prefixed.m4s'/>"
            "<SegmentURL media='additional-attribute.m4s' index='index.m4s'/>"
            "<SegmentURL media='explicit-close.m4s'></SegmentURL>"
            "<SegmentURL media='init.m4s'/>"
            "<SegmentURL media='video/\xc3\xa4.m4s' mediaRange='0-31'/>"
            "<SegmentURL media='video/\xc3\xa4.m4s' mediaRange='0-31'/>"
            "<SegmentURL media='video/\xc3\xa4.m4s' mediaRange='32-63'/>";
        if (sizeof extra - 1 > sizeof document - size)
            return -1;
        memcpy(document + size, extra, sizeof extra - 1);
        size += sizeof extra - 1;
    }
    if (sizeof footer - 1 > sizeof document - size)
        return -1;
    memcpy(document + size, footer, sizeof footer - 1);
    return (int32_t)(size + sizeof footer - 1);
}

static int check_ranged(void)
{
    const int32_t size = make_document(true, false);
    CHECK(size > (int32_t)sizeof chunk);
    const mpd_dash_workspace parse = parse_space(&chunk_xml), reference_parse = parse_space(&whole_xml);
    mpd_dash_snapshot whole;
    mpd_dash_stream_snapshot streamed;
    short_reader reader = {.bytes = document, .size = size, .max_return = 7, .fail_at = INT32_MAX};
    CHECK(mpd_dash_read_snapshot_utf8(document, size, 16, &reference_parse, NULL, &whole) == 0);
    CHECK(read_stream(&reader, &parse, &streamed) == 0);
    CHECK(reader.calls > size / 8 && streamed.run_count >= 2);
    CHECK(streamed.snapshot.document.track_count == 2 && whole.document.track_count == 2);
    CHECK(streamed.snapshot.document.source_length * 2 < size);
    for (int32_t i = 0; i < streamed.snapshot.document.track_count; ++i) {
        // The unbounded media URL remains distinct from the ranged initialization.
        CHECK(compact_parity(&whole, &streamed, i, &full, entry_count + 6, false) == 0);
        mpd_dash_plan_options window = full;
        window.first = 18;
        window.last = 39;
        CHECK(compact_parity(&whole, &streamed, i, &window, 22, i == 1) == 0);
    }
    return 0;
}

static int check_affine(bool mismatch)
{
    const int32_t size = make_document(false, mismatch);
    CHECK(size > (int32_t)sizeof chunk);
    const mpd_dash_workspace parse = parse_space(&chunk_xml), reference_parse = parse_space(&whole_xml);
    mpd_dash_snapshot whole;
    mpd_dash_stream_snapshot streamed;
    short_reader reader = {.bytes = document, .size = size, .max_return = 31, .fail_at = INT32_MAX};
    CHECK(mpd_dash_read_snapshot_utf8(document, size, 16, &reference_parse, NULL, &whole) == 0);
    CHECK(read_stream(&reader, &parse, &streamed) == 0 && streamed.run_count >= 2);

    const mpd_dash_plan_workspace reference_work = plan_space(&whole_list), work = plan_space(&chunk_list);
    mpd_dash_affine_list_plan reference, plan;
    if (mismatch) {
        CHECK(mpd_dash_plan_stream_affine_list_track_utf8(&streamed, 0, &full, &work, chunk, sizeof chunk,
            &plan) == MPD_DASH_COMPACT_UNSUPPORTED);
        return compact_parity(&whole, &streamed, 0, &full, entry_count, true);
    }

    mpd_dash_plan_options window = full;
    window.first = 18;
    window.last = 39;
    CHECK(mpd_dash_plan_affine_list_snapshot_track_utf8(&whole, 0, &window, &reference_work, &reference) == 0);
    CHECK(mpd_dash_plan_stream_affine_list_track_utf8(&streamed, 0, &window, &work, chunk, sizeof chunk, &plan) == 0);
    CHECK(reference.track.segment_count == 22 && plan.first_number == 18 && matching_plan(reference.track, plan.track));
    memset(document, 0x5c, sizeof document);
    memset(chunk, 0x5c, sizeof chunk);
    memset(projected, 0x5c, sizeof projected);
    memset(&chunk_xml, 0x5c, sizeof chunk_xml);
    memset(scratch, 0x5c, sizeof scratch);
    memset(runs, 0x5c, sizeof runs);
    for (int32_t i = 0; i < 22; ++i) {
        mpd_dash_plan_segment actual, expected;
        const int32_t expected_size = mpd_dash_affine_list_segment_utf8(&reference, whole_list.urls, i,
            expected_output, sizeof expected_output, &expected);
        const int32_t length = mpd_dash_affine_list_segment_utf8(&plan, chunk_list.urls, i,
            output, sizeof output, &actual);
        CHECK(length >= 0 && length == expected_size && matching_row(actual, expected));
        CHECK(memcmp(output, expected_output, (size_t)length) == 0);
    }
    return 0;
}

static int rejected(const char *text, int32_t max_depth, int32_t expected)
{
    const int32_t size = (int32_t)strlen(text);
    mpd_dash_workspace parse = parse_space(&chunk_xml), reference_parse = parse_space(&whole_xml);
    parse.max_depth = reference_parse.max_depth = max_depth;
    mpd_dash_snapshot whole;
    mpd_dash_stream_snapshot streamed;
    short_reader reader = {
        .bytes = (const uint8_t *)text, .size = size, .max_return = 1, .fail_at = INT32_MAX
    };
    CHECK(mpd_dash_read_snapshot_utf8((const uint8_t *)text, size, 16, &reference_parse, NULL, &whole) == expected);
    CHECK(read_stream(&reader, &parse, &streamed) == expected);
    return 0;
}

static int check_read_failure(void)
{
    const int32_t size = make_document(false, false);
    CHECK(size > (int32_t)sizeof chunk);
    const mpd_dash_workspace parse = parse_space(&chunk_xml);
    mpd_dash_stream_snapshot streamed;
    short_reader reader = {
        .bytes = document, .size = size, .max_return = 17, .fail_at = size - 7, .failure = 0
    };
    CHECK(read_stream(&reader, &parse, &streamed) < 0);
    reader.failure = -1;
    CHECK(read_stream(&reader, &parse, &streamed) < 0);
    reader.fail_at = INT32_MAX;
    CHECK(read_stream(&reader, &parse, &streamed) == 0);
    reader.fail_at = size / 2;
    const mpd_dash_plan_workspace work = plan_space(&chunk_list);
    mpd_dash_affine_list_plan plan;
    CHECK(mpd_dash_plan_stream_affine_list_track_utf8(&streamed, 0, &full, &work, chunk, sizeof chunk, &plan) < 0);
    return 0;
}

static int check_capacity(void)
{
    const int32_t size = make_document(false, false);
    CHECK(size > (int32_t)sizeof chunk);
    const mpd_dash_workspace parse = parse_space(&chunk_xml);
    short_reader reader = {.bytes = document, .size = size, .max_return = 257, .fail_at = INT32_MAX};
    const mpd_dash_source source = {.read_at = read_short, .context = &reader, .length = size};
    mpd_dash_stream_workspace storage = {
        .input = chunk, .input_capacity = sizeof chunk,
        .xml = projected, .xml_capacity = 8,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
    mpd_dash_stream_snapshot streamed = {.run_count = -1};
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &storage, &parse, &streamed) == MPD_DASH_CAPACITY);
    CHECK(streamed.run_count == -1);
    storage.xml_capacity = sizeof projected;
    storage.run_capacity = 1;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &storage, &parse, &streamed) == MPD_DASH_CAPACITY);
    CHECK(streamed.run_count == -1);
    storage.run_capacity = sizeof runs / sizeof *runs;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &storage, &parse, &streamed) == 0);
    CHECK(streamed.run_count == 2);

    const mpd_dash_workspace reference_parse = parse_space(&whole_xml);
    mpd_dash_snapshot plain;
    CHECK(mpd_dash_read_snapshot_utf8(projected, streamed.snapshot.input_length, 16,
        &reference_parse, &streamed.snapshot, &plain) == 0);
    CHECK(plain.tokens == whole_xml.tokens);
    CHECK(mpd_dash_read_sparse_snapshot_utf8(projected, streamed.snapshot.input_length, 16,
        &reference_parse, &streamed.snapshot, &plain) == 0);
    CHECK(plain.tokens == whole_xml.tokens);
    return 0;
}

static const char comment_header[] = "<MPD><!--";
static const char comment_footer[] = "--><Period><AdaptationSet><Representation id='v'/></AdaptationSet></Period></MPD>";
enum { comment_end = 3 * sizeof chunk - 1, comment_size = comment_end + sizeof comment_footer - 1 };
enum { valid_comment, invalid_comment_dash, invalid_comment_utf8 };

static int32_t read_comment(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    const int32_t mode = *(const int32_t *)context;
    if (offset < 0 || offset > comment_size || capacity < 0 || capacity > (int32_t)sizeof chunk)
        return -1;
    int32_t count = comment_size - offset;
    if (count > capacity)
        count = capacity;
    if (count > 29)
        count = 29;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t position = offset + i;
        uint8_t byte = 'x';
        if (position < (int32_t)sizeof comment_header - 1)
            byte = (uint8_t)comment_header[position];
        else if (position >= comment_end)
            byte = (uint8_t)comment_footer[position - comment_end];
        else if (position == (int32_t)sizeof chunk - 1)
            byte = 0xe2;
        else if (position == (int32_t)sizeof chunk)
            byte = mode == invalid_comment_utf8 ? 'x' : 0x80;
        else if (position == (int32_t)sizeof chunk + 1)
            byte = 0xa6;
        else if (position == (int32_t)sizeof comment_header - 1 || position == 2 * (int32_t)sizeof chunk + 47)
            byte = '-';
        else if (mode == invalid_comment_dash && (position == comment_end - 10 || position == comment_end - 9))
            byte = '-';
        destination[i] = byte;
    }
    return count;
}

static int check_long_comment(void)
{
    const mpd_dash_workspace parse = parse_space(&chunk_xml);
    const mpd_dash_stream_workspace storage = {
        .input = chunk, .input_capacity = sizeof chunk,
        .xml = projected, .xml_capacity = sizeof projected,
        .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
    int32_t mode = valid_comment;
    const mpd_dash_source source = {.read_at = read_comment, .context = &mode, .length = comment_size};
    mpd_dash_stream_snapshot streamed;
    CHECK(source.length > storage.xml_capacity);
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &storage, &parse, &streamed) == 0);
    CHECK(streamed.run_count == 0 && streamed.snapshot.document.track_count == 1);
    CHECK(streamed.snapshot.input_length < (int32_t)sizeof chunk);
    mode = invalid_comment_dash;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &storage, &parse, &streamed) == MPD_DASH_INVALID);
    mode = invalid_comment_utf8;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &storage, &parse, &streamed) == MPD_DASH_INVALID);
    return 0;
}

int main(void)
{
    CHECK(check_ranged() == 0);
    CHECK(check_affine(false) == 0);
    CHECK(check_affine(true) == 0);
    CHECK(check_read_failure() == 0);
    CHECK(check_capacity() == 0);
    CHECK(check_long_comment() == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='bad&bogus;'/>"
        "</SegmentList></Period></MPD>", 16, MPD_DASH_INVALID) == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='a' media='b'/>"
        "</SegmentList></Period></MPD>", 16, MPD_DASH_DUPLICATE_ATTRIBUTE) == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='ok2'/>"
        "</SegmentList></Wrong></MPD>", 16, MPD_DASH_INVALID) == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='ok2'/>"
        "</SegmentList></Period></MPD>", 3, MPD_DASH_DEPTH) == 0);
    puts("DASH stream file parity, ranges, bounded reads, namespace framing and ownership passed");
    return 0;
}
