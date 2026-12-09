#include "mpdparser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    small_input = 16 * 1024,
    large_input = 128 * 1024,
    document_capacity = large_input + 2048,
    url_capacity = large_input + 512,
    segment_count = 3
};

static const char *test_name;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: %s\n", test_name, __LINE__, #condition);    \
            return 1;                                                           \
        }                                                                       \
    } while (false)

enum media_fixture { padding, long_url, unsupported, invalid_entity, truncated };

typedef struct {
    int32_t length, row_first, row_last, max_read, fail_at, failure, read_calls;
} dash_fixture;

typedef struct {
    mpd_xml_token tokens[192];
    mpd_xml_resolved names[192];
    mpd_xml_binding namespaces[16];
    mpd_xml_name depth[16];
    mpd_dash_track tracks[2];
} xml_storage;

typedef struct {
    uint8_t urls[url_capacity];
    mpd_dash_list_url rows[segment_count];
    mpd_dash_list_range ranges[segment_count];
} plan_storage;

static xml_storage reference_xml, stream_xml;
static plan_storage reference_plan, stream_plan;
static uint8_t document[document_capacity], projected[document_capacity];
static uint8_t small_block[small_input], large_block[large_input];
static uint8_t scratch[5 * url_capacity], reference_url[url_capacity], stream_url[url_capacity];
static uint32_t hash[8];
static mpd_dash_stream_list_run runs[8];

static int32_t append_literal(int32_t position, const char *text)
{
    const size_t length = strlen(text);
    memcpy(document + position, text, length);
    return position + (int32_t)length;
}

static dash_fixture make_document(int32_t row_bytes, enum media_fixture type)
{
    static const char normal_row[] = "<SegmentURL media='segment.m4s'";
    static const char unsupported_row[] = "<SegmentURL extension='unused' media='segment.m4s'";
    static const char invalid_row[] = "<SegmentURL media='segment.m4s?x=&bad;'";
    static const char url_row[] = "<SegmentURL media='../media/segment.m4s?sig=";
    static const char url_tail[] = "&amp;x=2'";
    static const char range[] = " mediaRange='4294967297-4294967307'/>";
    static const char footer[] = "<SegmentURL media='after.m4s'/></SegmentList></Representation></AdaptationSet></Period></MPD>";

    int32_t first = append_literal(0, "<MPD><Period><AdaptationSet><Representation id='v'><SegmentList>");
    first = append_literal(first, "<Initialization sourceURL='init.m4s'/><SegmentURL media='before.m4s'/>");
    const char *begin = normal_row;
    if (type == long_url)
        begin = url_row;
    else if (type == unsupported)
        begin = unsupported_row;
    else if (type == invalid_entity)
        begin = invalid_row;
    const int32_t from = append_literal(first, begin);
    const int32_t end = first + row_bytes;
    const int32_t tail = type == long_url ? sizeof url_tail - 1 : 0;
    const int32_t pad = end - from - (int32_t)(sizeof range - 1) - tail;
    memset(document + from, type == long_url ? 'a' : ' ', (size_t)pad);
    int32_t position = from + pad;
    if (type == long_url)
        position = append_literal(position, url_tail);
    position = append_literal(position, range);
    const int32_t length = type == truncated ? position - 1 : append_literal(position, footer);
    return (dash_fixture){
        .length = length, .row_first = first, .row_last = end,
        .max_read = 1973, .fail_at = length
    };
}

static int32_t read_fragment(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    dash_fixture *fixture = context;
    ++fixture->read_calls;
    if (offset >= fixture->fail_at)
        return fixture->failure;
    if (offset < 0 || capacity <= 0 || offset > fixture->length)
        return -1;
    int32_t count = fixture->fail_at - offset;
    if (count > capacity)
        count = capacity;
    if (count > fixture->max_read)
        count = fixture->max_read;
    memcpy(destination, document + offset, (size_t)count);
    return count;
}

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
    return (mpd_dash_compact_list_workspace){
        .rows = storage->rows, .ranges = storage->ranges, .row_capacity = segment_count
    };
}

static bool matching_location(const mpd_dash_location *left, const mpd_dash_location *right)
{
    return left->flags == right->flags && left->first_byte == right->first_byte && left->last_byte == right->last_byte;
}

static int compare_expanded_source_plans(const mpd_dash_stream_snapshot *snapshot,
    const mpd_dash_snapshot *reference, uint8_t *input, int32_t input_capacity,
    const mpd_dash_plan_options *options)
{
    mpd_dash_plan_segment source_segments[segment_count], reference_segments[segment_count];
    mpd_dash_list_row references[segment_count];
    const mpd_dash_list_plan_workspace list = {.references = references,
        .reference_capacity = segment_count, .hash = hash, .hash_capacity = sizeof hash / sizeof *hash};
    mpd_dash_plan_workspace streamed = plan_space(&stream_plan), buffered = plan_space(&reference_plan);
    streamed.segments = source_segments;
    streamed.segment_capacity = segment_count;
    buffered.segments = reference_segments;
    buffered.segment_capacity = segment_count;
    mpd_dash_track_plan left, right;
    if (snapshot->run_count > 0) {
        CHECK(mpd_dash_plan_source_track_utf8(snapshot, 0, options, &streamed, &list, NULL, 0, &left) ==
            MPD_DASH_INVALID);
    }
    CHECK(mpd_dash_plan_source_track_utf8(snapshot, 0, options, &streamed, &list, input, input_capacity, &left) == 0);
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(reference, 0, options, &buffered, &list, &right) == 0);
    CHECK(left.kind == right.kind && left.timescale == right.timescale &&
        left.presentation_time_offset == right.presentation_time_offset);
    CHECK(left.segment_count == segment_count && right.segment_count == segment_count);
    CHECK(left.url_bytes == right.url_bytes && memcmp(streamed.urls, buffered.urls, (size_t)right.url_bytes) == 0);
    CHECK(matching_location(&left.initialization, &right.initialization) &&
        left.initialization.offset == right.initialization.offset && left.initialization.length == right.initialization.length);
    for (int32_t i = 0; i < segment_count; ++i) {
        const mpd_dash_plan_segment *actual = source_segments + i, *expected = reference_segments + i;
        CHECK(actual->number == expected->number && actual->time == expected->time && actual->duration == expected->duration);
        CHECK(matching_location(&actual->resource, &expected->resource) &&
            actual->resource.offset == expected->resource.offset && actual->resource.length == expected->resource.length);
    }
    return 0;
}

static int compare_plans(const dash_fixture *fixture, const mpd_dash_stream_snapshot *snapshot,
    uint8_t *input, int32_t input_capacity)
{
    const mpd_dash_workspace parse = parse_space(&reference_xml);
    mpd_dash_snapshot reference;
    CHECK(mpd_dash_read_snapshot_utf8(document, fixture->length, 2, &parse, NULL, &reference) == 0);
    CHECK(snapshot->snapshot.document.track_count == 1 && reference.document.track_count == 1);
    static const uint8_t url[] = "https://example.test/a/manifest.mpd";
    const mpd_dash_plan_options full = {
        .effective_url = url, .effective_url_length = sizeof url - 1,
        .max_references = segment_count, .max_declarations = segment_count
    };
    CHECK(compare_expanded_source_plans(snapshot, &reference, input, input_capacity, &full) == 0);
    const mpd_dash_plan_workspace left_work = plan_space(&stream_plan), right_work = plan_space(&reference_plan);
    const mpd_dash_compact_list_workspace left_rows = list_space(&stream_plan), right_rows = list_space(&reference_plan);
    mpd_dash_compact_list_plan left, right;
    CHECK(mpd_dash_plan_affix_list_snapshot_track_utf8(&reference, 0, &full, &right_work, &right_rows, hash, 8, &right) == 0);
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(snapshot, 0, &full, &left_work, &left_rows, hash, 8, true,
        input, input_capacity, &left) == 0);
    CHECK(left.packed.track.kind == right.packed.track.kind && left.packed.track.timescale == right.packed.track.timescale);
    CHECK(left.packed.track.segment_count == segment_count && right.packed.track.segment_count == segment_count);

    const mpd_dash_location *left_init = &left.packed.track.initialization;
    const mpd_dash_location *right_init = &right.packed.track.initialization;
    CHECK(matching_location(left_init, right_init) && left_init->length == right_init->length && left_init->length > 0);
    CHECK(memcmp(stream_plan.urls + left_init->offset, reference_plan.urls + right_init->offset, (size_t)left_init->length) == 0);
    memset(document, '#', sizeof document);
    memset(input, '#', (size_t)input_capacity);
    memset(projected, '#', sizeof projected);
    for (int32_t i = 0; i < segment_count; ++i) {
        mpd_dash_plan_segment actual, expected;
        CHECK(mpd_dash_compact_list_segment(&left, &left_rows, i, &actual) == 0);
        CHECK(mpd_dash_compact_list_segment(&right, &right_rows, i, &expected) == 0);
        CHECK(i != 1 || (expected.resource.flags == MPD_DASH_LOCATION_RANGE &&
            expected.resource.first_byte == INT64_C(4294967297) && expected.resource.last_byte == INT64_C(4294967307)));
        CHECK(actual.number == expected.number && actual.time == expected.time && actual.duration == expected.duration);
        CHECK(matching_location(&actual.resource, &expected.resource));
        const int32_t size = mpd_dash_write_packed_list_url_utf8(&left.packed, stream_plan.urls,
            &actual.resource, stream_url, sizeof stream_url);
        const int32_t expected_size = mpd_dash_write_packed_list_url_utf8(&right.packed, reference_plan.urls,
            &expected.resource, reference_url, sizeof reference_url);
        CHECK(size > 0 && size == expected_size && memcmp(stream_url, reference_url, (size_t)size) == 0);
    }
    return 0;
}

static_assert(MPD_DASH_STREAM_INITIAL_INPUT == small_input && MPD_DASH_STREAM_MAX_INPUT == large_input);

typedef struct {
    bool deny, invalid_request;
    int32_t calls;
} growth;

typedef struct {
    const char *name;
    int32_t row_bytes;
    enum media_fixture type;
    int32_t expected_status, expected_growth;
    int32_t read_failure, relative_failure_offset;
    bool deny_growth, doctype, verify_collapsed_run;
} test_case;

static uint8_t *grow_buffer(void *context, uint8_t *input, int32_t capacity)
{
    growth *state = context;
    ++state->calls;
    if (state->calls != 1 || input != small_block || capacity != large_input) {
        state->invalid_request = true;
        return NULL;
    }
    if (state->deny)
        return NULL;
    memcpy(large_block, input, sizeof small_block);
    memset(input, '#', sizeof small_block);
    return large_block;
}

static mpd_dash_stream_workspace stream_space(void)
{
    return (mpd_dash_stream_workspace){
        .input = small_block, .input_capacity = sizeof small_block, .xml = projected,
        .xml_capacity = sizeof projected, .runs = runs, .run_capacity = sizeof runs / sizeof *runs
    };
}

static void prepend_doctype(dash_fixture *fixture)
{
    static const char declaration[] = "<!DOCTYPE MPD>";
    const int32_t bytes = sizeof declaration - 1;
    memmove(document + bytes, document, (size_t)fixture->length);
    memcpy(document, declaration, (size_t)bytes);
    fixture->length += bytes;
    fixture->row_first += bytes;
    fixture->row_last += bytes;
    fixture->fail_at += bytes;
}

static int run_case(const test_case *test)
{
    test_name = test->name;
    dash_fixture fixture = make_document(test->row_bytes, test->type);
    if (test->doctype)
        prepend_doctype(&fixture);
    if (test->relative_failure_offset != 0) {
        fixture.fail_at = fixture.row_first + test->relative_failure_offset;
        fixture.failure = test->read_failure;
    }
    const mpd_dash_source source = {.read_at = read_fragment, .context = &fixture, .length = fixture.length};
    mpd_dash_stream_workspace stream = stream_space();
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    growth state = {.deny = test->deny_growth};
    mpd_dash_stream_snapshot snapshot;
    uint8_t sentinel[sizeof snapshot];
    memset(sentinel, 0xa5, sizeof sentinel);
    memcpy(&snapshot, sentinel, sizeof snapshot);
    const int32_t status = mpd_dash_read_adaptive_stream_snapshot_utf8(&source, 2, &stream, &parse,
        grow_buffer, &state, &snapshot);
    if (status != test->expected_status)
        fprintf(stderr, "%s: expected status %d, received %d\n", test_name, test->expected_status, status);
    CHECK(status == test->expected_status);
    CHECK(state.calls == test->expected_growth && !state.invalid_request);
    const bool grew = state.calls != 0 && !test->deny_growth;
    CHECK(stream.input == (grew ? large_block : small_block) && stream.input_capacity == (grew ? large_input : small_input));
    if (status < 0) {
        CHECK(memcmp(&snapshot, sentinel, sizeof snapshot) == 0);
        return 0;
    }
    if (test->verify_collapsed_run) {
        CHECK(snapshot.run_count == 1 && snapshot.runs[0].rows == segment_count && snapshot.runs[0].has_range);
        CHECK(snapshot.runs[0].source_first < fixture.row_first && snapshot.runs[0].source_last > fixture.row_last);
        CHECK(snapshot.snapshot.input_length < 512);
        if (test->type == padding)
            CHECK(snapshot.runs[0].longest_value_bytes < 64);
        if (test->type == long_url)
            CHECK(snapshot.runs[0].longest_value_bytes > small_input);
    }
    return compare_plans(&fixture, &snapshot, stream.input, stream.input_capacity);
}

static int check_reuse_after_capacity(void)
{
    test_name = "reuse promoted input on XML capacity retry";
    dash_fixture fixture = make_document(small_input + 1, long_url);
    const mpd_dash_source source = {.read_at = read_fragment, .context = &fixture, .length = fixture.length};
    mpd_dash_stream_workspace stream = stream_space();
    stream.xml_capacity = fixture.row_first;
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    growth state = {0};
    mpd_dash_stream_snapshot snapshot;
    CHECK(mpd_dash_read_adaptive_stream_snapshot_utf8(&source, 2, &stream, &parse, grow_buffer, &state,
        &snapshot) == MPD_DASH_CAPACITY);
    CHECK(state.calls == 1 && !state.invalid_request && stream.input == large_block && stream.input_capacity == large_input);
    stream.xml_capacity = sizeof projected;
    CHECK(mpd_dash_read_adaptive_stream_snapshot_utf8(&source, 2, &stream, &parse, grow_buffer, &state, &snapshot) == 0);
    CHECK(state.calls == 1 && !state.invalid_request && snapshot.run_count == 1 && snapshot.runs[0].rows == segment_count);
    return compare_plans(&fixture, &snapshot, stream.input, stream.input_capacity);
}

static int check_fixed_input(void)
{
    test_name = "legacy fixed-input reader copies a wide row into projected XML";
    dash_fixture fixture = make_document(small_input + 1, padding);
    const mpd_dash_source source = {.read_at = read_fragment, .context = &fixture, .length = fixture.length};
    const mpd_dash_stream_workspace stream = stream_space();
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    mpd_dash_stream_snapshot snapshot;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 2, &stream, &parse, &snapshot) == 0);
    CHECK(snapshot.snapshot.input_length >= small_input);
    return compare_plans(&fixture, &snapshot, stream.input, stream.input_capacity);
}

typedef struct {
    int32_t count, sizes[3];
} source_reservations;

static uint8_t *reserve_source(void *context, uint8_t *input, int32_t capacity)
{
    source_reservations *reservations = context;
    if (reservations->count == sizeof reservations->sizes / sizeof reservations->sizes[0])
        return NULL;
    reservations->sizes[reservations->count++] = capacity;
    return realloc(input, (size_t)capacity);
}

static int check_source_reader(const char *name, int32_t row_bytes, int32_t projection_size,
    bool buffered, bool retry, int32_t allocations)
{
    test_name = name;
    dash_fixture fixture = make_document(row_bytes, padding);
    const mpd_dash_source source = {.read_at = read_fragment, .context = &fixture, .length = fixture.length};
    mpd_dash_source_workspace storage = {
        .stream = {.xml = projected, .xml_capacity = projection_size, .runs = runs, .run_capacity = sizeof runs / sizeof *runs}
    };
    const mpd_dash_workspace parse = parse_space(&stream_xml);
    source_reservations reservations = {0};
    mpd_dash_stream_snapshot snapshot;
    int32_t reads = 0;
    if (retry) {
        mpd_dash_workspace tight = parse;
        tight.token_capacity = 1;
        CHECK(mpd_dash_read_source_snapshot_utf8(&source, 2, &storage, &tight, reserve_source, &reservations,
            &snapshot) == MPD_DASH_CAPACITY);
        reads = fixture.read_calls;
    }
    CHECK(mpd_dash_read_source_snapshot_utf8(&source, 2, &storage, &parse, reserve_source, &reservations,
        &snapshot) == 0);
    CHECK(!retry || fixture.read_calls == reads);
    CHECK(storage.buffered == buffered && reservations.count == allocations);
    CHECK(reservations.sizes[0] == (fixture.length <= large_input ? fixture.length : small_input));
    if (allocations == 3 || !buffered)
        CHECK(reservations.sizes[1] == large_input);
    if (buffered) {
        CHECK(!snapshot.source.read_at && snapshot.run_count == 0 && storage.buffered_length == fixture.length &&
            snapshot.snapshot.input == storage.stream.input);
        if (allocations > 1)
            CHECK(reservations.sizes[allocations - 1] == fixture.length);
    } else {
        CHECK(snapshot.source.read_at == read_fragment && snapshot.run_count == 1 &&
            snapshot.runs[0].rows == segment_count && snapshot.snapshot.input == projected);
    }

    mpd_dash_snapshot reference;
    const mpd_dash_workspace reference_parse = parse_space(&reference_xml);
    CHECK(mpd_dash_read_snapshot_utf8(document, fixture.length, 2, &reference_parse, NULL, &reference) == 0);
    static const uint8_t url[] = "https://example.test/a/manifest.mpd";
    const mpd_dash_plan_options full = {
        .effective_url = url, .effective_url_length = sizeof url - 1,
        .max_references = segment_count, .max_declarations = segment_count
    };
    CHECK(compare_expanded_source_plans(&snapshot, &reference,
        storage.stream.input, storage.stream.input_capacity, &full) == 0);
    if (!buffered) {
        const int32_t needed_allocations = allocations + (fixture.length > storage.stream.input_capacity);
        storage.buffered = true;
        storage.stream.xml = NULL;
        storage.stream.xml_capacity = 0;
        storage.stream.runs = NULL;
        storage.stream.run_capacity = 0;
        CHECK(mpd_dash_read_source_snapshot_utf8(&source, 2, &storage, &parse, reserve_source, &reservations,
            &snapshot) == 0);
        CHECK(!snapshot.source.read_at && snapshot.run_count == 0 && reservations.count == needed_allocations);
        CHECK(compare_expanded_source_plans(&snapshot, &reference,
            storage.stream.input, storage.stream.input_capacity, &full) == 0);
    }
    free(storage.stream.input);
    return 0;
}

int main(void)
{
    const test_case cases[] = {
        {.name = "16 KiB minus one", .row_bytes = small_input - 1, .verify_collapsed_run = true},
        {.name = "exact 16 KiB", .row_bytes = small_input, .verify_collapsed_run = true},
        {.name = "one byte over 16 KiB with small URL", .row_bytes = small_input + 1, .expected_growth = 1, .verify_collapsed_run = true},
        {.name = "launch growth with signed long URL", .type = long_url, .row_bytes = small_input + 256,
         .expected_growth = 1, .verify_collapsed_run = true},
        {.name = "128 KiB minus one", .row_bytes = large_input - 1, .expected_growth = 1, .verify_collapsed_run = true},
        {.name = "exact 128 KiB of XML whitespace and attributes", .row_bytes = large_input,
         .expected_growth = 1, .verify_collapsed_run = true},
        {.name = "one byte over 128 KiB", .row_bytes = large_input + 1,
         .expected_status = MPD_DASH_COMPACT_UNSUPPORTED, .expected_growth = 1},
        {.name = "allocator declines new block", .row_bytes = small_input + 1, .expected_growth = 1, .deny_growth = true,
         .expected_status = MPD_DASH_COMPACT_UNSUPPORTED},
        {.name = "unsupported attribute at the start of a wide row", .type = unsupported, .row_bytes = small_input + 1},
        {.name = "doctype stays on existing fallback", .row_bytes = small_input + 1, .doctype = true,
         .expected_status = MPD_DASH_COMPACT_UNSUPPORTED},
        {.name = "malformed entity visible within the first block", .type = invalid_entity, .row_bytes = small_input + 1,
         .expected_status = MPD_DASH_INVALID},
        {.name = "truncated input has no further row bytes", .type = truncated, .row_bytes = small_input,
         .expected_status = MPD_DASH_INVALID},
        {.name = "zero-length read before promotion", .row_bytes = large_input, .relative_failure_offset = 1024,
         .expected_status = MPD_DASH_INVALID},
        {.name = "negative read after promotion", .row_bytes = large_input, .relative_failure_offset = small_input + 300,
         .read_failure = -1, .expected_status = MPD_DASH_INVALID, .expected_growth = 1}
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i)
        if (run_case(cases + i) != 0)
            return 1;
    if (check_source_reader("small source and token retry", 1024, 0, true, true, 1) != 0 ||
        check_source_reader("source fits one 128 KiB block", small_input + 1, 0, true, false, 1) != 0 ||
        check_source_reader("ordinary streamed source grows and reuses the projection", large_input - 1,
            sizeof projected, false, true, 2) != 0 ||
        check_source_reader("ordinary source over stream limit", large_input + 1, sizeof projected, true, false, 3) != 0 ||
        check_source_reader("ordinary source with limited projection space", large_input - 1, 16, true, false, 2) != 0 ||
        check_reuse_after_capacity() != 0 || check_fixed_input() != 0)
        return 1;
    puts("DASH ordinary source path, adaptive boundaries, fallback, retries and expanded URL parity passed");
    return 0;
}
