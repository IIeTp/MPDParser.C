#include "mpdparser.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { key_count = 11, raw_key = key_count - 1, row_capacity = 32, url_capacity = 1664 };

typedef struct {
    mpd_xml_token tokens[128];
    mpd_xml_resolved names[128];
    mpd_xml_name depth[16];
    mpd_xml_binding bindings[24];
    mpd_dash_track tracks[2];
} xml_storage;

typedef struct {
    int32_t key;
    int64_t first, last;
} list_row;

typedef struct {
    const uint8_t *bytes;
    int32_t size, calls;
} source_state;

static xml_storage whole_xml, streamed_xml;
static mpd_dash_stream_list_run runs[4];
static mpd_dash_list_url whole_rows[row_capacity], streamed_rows[row_capacity];
static mpd_dash_list_range whole_ranges[row_capacity];
static alignas(mpd_dash_list_range) uint8_t narrow_ranges[row_capacity * 8];
static uint32_t hash[2 * row_capacity];
static uint8_t input[row_capacity * url_capacity], chunk[2048], projected[1024];
static uint8_t whole_urls[sizeof input], streamed_urls[sizeof input], scratch[5 * url_capacity];
static uint8_t whole_output[url_capacity], streamed_output[url_capacity];
static char token[url_capacity], expected_output[url_capacity];
static list_row expected[row_capacity];
static int32_t expected_count;
static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static const uint8_t effective_url[] = "https://origin.example.test/dash/manifest.mpd";

static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_capacity, .max_declarations = row_capacity
};
static const mpd_dash_stream_workspace stream = {
    .input = chunk, .input_capacity = sizeof chunk,
    .xml = projected, .xml_capacity = sizeof projected,
    .runs = runs, .run_capacity = sizeof runs / sizeof *runs
};
static const mpd_dash_compact_list_workspace whole_saved = {
    .rows = whole_rows, .ranges = whole_ranges, .row_capacity = row_capacity
};
static const mpd_dash_compact_list_workspace streamed_saved = {
    .rows = streamed_rows, .ranges = (mpd_dash_list_range *)narrow_ranges, .row_capacity = row_capacity
};

#define CHECK(condition)                                                                         \
    do {                                                                                         \
        if (!(condition)) {                                                                      \
            fprintf(stderr, "DASH packed entropy list check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                            \
        }                                                                                        \
    } while (false)

static void fill_token(int32_t key)
{
    const int32_t count = 1536 + key % 4;
    uint32_t state = UINT32_C(0xde384ab2) + (uint32_t)key;
    for (int32_t i = 0; i < count; ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        token[i] = key == raw_key && (i & 1) ? '.' : alphabet[state & 63];
    }
    token[count] = '\0';
}

static bool append_row(size_t *used, list_row row, bool alternate, bool unique)
{
    char range[80] = {0};
    if (row.first >= 0) {
        const int length = snprintf(range, sizeof range, " mediaRange='%" PRId64 "-%" PRId64 "'",
            row.first, row.last);
        if (length < 0 || (size_t)length >= sizeof range)
            return false;
    }
    fill_token(row.key);
    const int wrote = snprintf((char *)input + *used, sizeof input - *used,
        "<SegmentURL media='https://edge-%02" PRId32 ".example.test/media/%s%s.m4s?p=%" PRId32 "%smode=1#seg'%s/>",
        row.key, alternate ? "./" : "", token, row.key, alternate ? "&#38;" : "&amp;", range);
    if (wrote < 0 || (size_t)wrote >= sizeof input - *used)
        return false;
    *used += (size_t)wrote;
    if (unique)
        expected[expected_count++] = row;
    return true;
}

static int32_t make_document(void)
{
    static const char header[] =
        "<?xml version='1.0'?><MPD xmlns='urn:mpeg:dash:schema:mpd:2011'><Period><AdaptationSet>"
        "<SegmentList><Initialization sourceURL='init.m4s' range='0-31'/>";
    static const char footer[] = "</SegmentList><Representation id='r'/></AdaptationSet></Period></MPD>";
    size_t used = sizeof header - 1;
    memcpy(input, header, used);
    expected_count = 0;
    for (int32_t key = 0; key < key_count; ++key) {
        const int64_t first = key == 3 ? -1 : 7 + key * 713;
        const int64_t last = first < 0 ? -1 : first + 98 + 3 * key;
        if (!append_row(&used, (list_row){key, first, last}, false, true))
            return -1;
    }
    if (!append_row(&used, expected[2], true, false) ||
        !append_row(&used, expected[raw_key], true, false) ||
        !append_row(&used, (list_row){2, 1000000, 1000173}, true, true))
        return -1;
    if (sizeof footer - 1 > sizeof input - used)
        return -1;
    memcpy(input + used, footer, sizeof footer - 1);
    return (int32_t)(used + sizeof footer - 1);
}

static int32_t read_short(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    source_state *source = context;
    ++source->calls;
    if (!source->bytes || offset < 0 || offset > source->size || capacity < 0)
        return -1;
    int32_t count = source->size - offset;
    if (count > 67)
        count = 67;
    if (count > capacity)
        count = capacity;
    memcpy(destination, source->bytes + offset, (size_t)count);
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

static mpd_dash_plan_workspace plan_space(uint8_t *urls, int32_t capacity_value)
{
    return (mpd_dash_plan_workspace){
        .urls = urls, .url_capacity = capacity_value, .scratch = scratch, .scratch_capacity = sizeof scratch
    };
}

static bool check_row(const mpd_dash_plan_segment *segment, int32_t number, const uint8_t *url, int32_t length)
{
    const list_row row = expected[number - 1];
    const bool present = row.first >= 0;
    fill_token(row.key);
    const int size = snprintf(expected_output, sizeof expected_output,
        "https://edge-%02" PRId32 ".example.test/media/%s.m4s?p=%" PRId32 "&mode=1#seg", row.key, token, row.key);
    return segment->number == number && segment->time == 0 && segment->duration == 0 &&
        segment->resource.flags == (present ? MPD_DASH_LOCATION_RANGE : 0u) &&
        segment->resource.first_byte == (present ? row.first : 0) &&
        segment->resource.last_byte == (present ? row.last : 0) &&
        size > 1536 && size == length && url && memcmp(url, expected_output, (size_t)length) == 0;
}

typedef struct {
    int32_t next, first_number;
    bool valid;
} visitor_state;

static bool visit(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    visitor_state *state = context;
    state->valid = position == state->next++ && segment->resource.length == length &&
        segment->resource.offset == 0 && segment->resource.reserved == 0 &&
        check_row(segment, state->first_number + position, url, length);
    return state->valid;
}

static int run_case(int32_t first, int32_t last)
{
    const int32_t length = make_document();
    CHECK(length > (int32_t)sizeof chunk);
    source_state state = {.bytes = input, .size = length};
    const mpd_dash_source source = {.read_at = read_short, .context = &state, .length = length};
    const mpd_dash_workspace whole_parse = parse_space(&whole_xml), streamed_parse = parse_space(&streamed_xml);
    mpd_dash_snapshot snapshot;
    mpd_dash_stream_snapshot streamed;
    CHECK(mpd_dash_read_snapshot_utf8(input, length, 16, &whole_parse, NULL, &snapshot) == 0);
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &stream, &streamed_parse, &streamed) == 0);
    CHECK(streamed.run_count == 1 && streamed.runs[0].rows == key_count + 3 && streamed.runs[0].long_prefixes > 9);
    CHECK(streamed.snapshot.document.source_length < (int32_t)sizeof projected);

    mpd_dash_plan_options options = full;
    options.first = first;
    options.last = last;
    const mpd_dash_plan_workspace whole_work = plan_space(whole_urls, sizeof whole_urls);
    mpd_dash_plan_workspace streamed_work = plan_space(streamed_urls, sizeof streamed_urls);
    mpd_dash_compact_list_plan whole, plan;
    CHECK(mpd_dash_plan_affix_list_snapshot_track_utf8(&snapshot, 0, &options, &whole_work,
        &whole_saved, hash, 2 * row_capacity, &whole) == 0);
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&streamed, 0, &options, &streamed_work,
        &streamed_saved, hash, 2 * row_capacity, 8, true, chunk, sizeof chunk, &plan) == 0);
    const int32_t bytes = plan.packed.track.url_bytes;
    CHECK(bytes > 0 && bytes < whole.packed.track.url_bytes);
    CHECK(plan.packed.max_url_bytes == whole.packed.max_url_bytes);
    streamed_work.url_capacity = bytes - 1;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&streamed, 0, &options, &streamed_work,
        &streamed_saved, hash, 2 * row_capacity, 8, true, chunk, sizeof chunk, &plan) == MPD_DASH_CAPACITY);
    streamed_work.url_capacity = sizeof streamed_urls;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&streamed, 0, &options, &streamed_work,
        &streamed_saved, hash, 2 * row_capacity, 8, true, chunk, sizeof chunk, &plan) == 0);

    const int32_t from = first ? first : 1, to = last ? last : expected_count;
    const int32_t count = to - from + 1;
    CHECK(whole.first_number == from && plan.first_number == from);
    CHECK(whole.packed.track.segment_count == count && plan.packed.track.segment_count == count);
    const int32_t calls = state.calls;
    state.bytes = NULL;
    memset(input, 0xa5, (size_t)length);
    memset(chunk, 0xa5, sizeof chunk);
    memset(projected, 0xa5, sizeof projected);
    memset(scratch, 0xa5, sizeof scratch);
    memset(runs, 0xa5, sizeof runs);
    memset(hash, 0xa5, sizeof hash);

    for (int32_t i = count - 1; i >= 0; --i) {
        mpd_dash_plan_segment normal, actual;
        CHECK(mpd_dash_compact_list_segment(&whole, &whole_saved, i, &normal) == 0);
        CHECK(mpd_dash_compact_list_segment(&plan, &streamed_saved, i, &actual) == 0);
        const int32_t normal_bytes = mpd_dash_write_packed_list_url_utf8(&whole.packed, whole_urls,
            &normal.resource, whole_output, sizeof whole_output);
        const int32_t expanded = mpd_dash_write_packed_list_url_utf8(&plan.packed, streamed_urls,
            &actual.resource, NULL, 0);
        CHECK(normal_bytes == expanded && check_row(&normal, from + i, whole_output, normal_bytes));
        CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, streamed_urls, &actual.resource, streamed_output,
            expanded - 1) == MPD_DASH_CAPACITY);
        CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, streamed_urls, &actual.resource, streamed_output,
            expanded) == expanded && check_row(&actual, from + i, streamed_output, expanded));
        if (expected[from + i - 1].key == raw_key)
            CHECK(actual.resource.length == expanded && actual.resource.reserved == 0);
        else
            CHECK(actual.resource.length < expanded);
    }

    visitor_state reader = {.next = 0, .first_number = from, .valid = true};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&plan, &streamed_saved, streamed_urls, 0, count, streamed_output,
        sizeof streamed_output, visit, &reader) == count && reader.valid && reader.next == count);
    reader = (visitor_state){.next = count - 2, .first_number = from, .valid = true};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&plan, &streamed_saved, streamed_urls, count - 2, 2, streamed_output,
        sizeof streamed_output, visit, &reader) == 2 && reader.valid && reader.next == count);
    CHECK(state.calls == calls);

    mpd_dash_plan_segment broken;
    CHECK(mpd_dash_compact_list_segment(&plan, &streamed_saved, 0, &broken) == 0);
    const int32_t invalid_prefix = -1;
    memcpy(streamed_urls + broken.resource.offset, &invalid_prefix, sizeof invalid_prefix);
    CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, streamed_urls, &broken.resource, NULL, 0) == MPD_DASH_INVALID);
    reader = (visitor_state){.next = 0, .first_number = from, .valid = true};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&plan, &streamed_saved, streamed_urls, 0, 1, streamed_output,
        sizeof streamed_output, visit, &reader) == MPD_DASH_INVALID && reader.next == 0);
    return 0;
}

static int check_borrowed_entropy(const char *prefix, bool canonical)
{
    fill_token(0);
    const int32_t length = snprintf((char *)input, sizeof input,
        "<MPD><Period><AdaptationSet><SegmentList>"
        "<SegmentURL media=\"%s/%s.m4s?p=0&amp;mode=1#seg\" mediaRange=\"10-20\"/>"
        "</SegmentList><Representation id=\"video\"/></AdaptationSet></Period></MPD>", prefix, token);
    CHECK(length > 0 && (size_t)length < sizeof input);
    source_state state = {.bytes = input, .size = length};
    const mpd_dash_source source = {read_short, &state, length};
    const mpd_dash_workspace parse = parse_space(&streamed_xml);
    mpd_dash_stream_snapshot snapshot;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 1, &stream, &parse, &snapshot) == 0);
    CHECK(snapshot.run_count == 1 && snapshot.runs[0].rows == 1);
    mpd_dash_plan_workspace work = plan_space(streamed_urls, sizeof streamed_urls);
    work.scratch_capacity = 5 * 400;
    mpd_dash_compact_list_plan plan;
    if (!canonical) {
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &full, &work,
            &streamed_saved, hash, 2 * row_capacity, 8, true, chunk, sizeof chunk, &plan) == MPD_DASH_CAPACITY);
        work.scratch_capacity = sizeof scratch;
    }
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &full, &work,
        &streamed_saved, hash, 2 * row_capacity, 8, true, chunk, sizeof chunk, &plan) == 0);
    CHECK(plan.packed.track.segment_count == 1);
    work.url_capacity = plan.packed.track.url_bytes - 1;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &full, &work,
        &streamed_saved, hash, 2 * row_capacity, 8, true, chunk, sizeof chunk, &plan) == MPD_DASH_CAPACITY);
    ++work.url_capacity;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &full, &work,
        &streamed_saved, hash, 2 * row_capacity, 8, true, chunk, sizeof chunk, &plan) == 0);

    memset(input, 0xa5, (size_t)length);
    memset(chunk, 0xa5, sizeof chunk);
    memset(scratch, 0xa5, sizeof scratch);
    mpd_dash_plan_segment segment;
    CHECK(mpd_dash_compact_list_segment(&plan, &streamed_saved, 0, &segment) == 0);
    const int32_t expanded = mpd_dash_write_packed_list_url_utf8(&plan.packed, streamed_urls,
        &segment.resource, streamed_output, sizeof streamed_output);
    expected[0] = (list_row){.key = 0, .first = 10, .last = 20};
    CHECK(expanded > segment.resource.length && check_row(&segment, 1, streamed_output, expanded));
    return 0;
}

int main(void)
{
    CHECK(run_case(0, 0) == 0);
    CHECK(run_case(3, 12) == 0);
    CHECK(check_borrowed_entropy("https://edge-00.example.test/media", true) == 0);
    CHECK(check_borrowed_entropy("https://edge-00.example.test:443/media", false) == 0);
    CHECK(check_borrowed_entropy("https://edge-00.example.test/temp/../media", false) == 0);
    puts("DASH packed alphabet URLs, raw fallback, ranges and ownership passed");
    return 0;
}
