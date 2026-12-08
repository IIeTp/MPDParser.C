#include "mpdparser.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { row_capacity = 128, hash_capacity = 2 * row_capacity };

typedef struct {
    mpd_xml_token tokens[512];
    mpd_xml_resolved names[512];
    mpd_xml_name depth[16];
    mpd_xml_binding bindings[24];
    mpd_dash_track tracks[4];
} xml_storage;

typedef enum { regular, late_range, late_url, duplicate_range, malformed_range } variation;

typedef struct {
    int32_t count, group;
    uint32_t missing;
    int64_t first, step, width_minus_one, width_step;
    bool constant_url;
    variation change;
} list_shape;

static xml_storage whole_xml, chunk_xml;
static mpd_dash_stream_list_run runs[16];
static mpd_dash_list_url rows[row_capacity];
static mpd_dash_list_range ranges[row_capacity];
static uint32_t hash[hash_capacity];
static uint8_t document[16384], chunk[MPD_DASH_STREAM_MIN_INPUT], projected[4096], scratch[5 * 512];
static uint8_t compact_urls[16384], affine_urls[768];
static uint8_t output[512], expected_output[512];
static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd?token=u%2Fv#position";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_capacity, .max_declarations = row_capacity
};
static const mpd_dash_stream_workspace stream = {
    .input = chunk, .input_capacity = sizeof chunk,
    .xml = projected, .xml_capacity = sizeof projected,
    .runs = runs, .run_capacity = sizeof runs / sizeof *runs
};
static const mpd_dash_compact_list_workspace saved = {
    .rows = rows, .ranges = ranges, .row_capacity = row_capacity
};

#define CHECK(condition)                                                                      \
    do {                                                                                      \
        if (!(condition)) {                                                                   \
            fprintf(stderr, "DASH affine range check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                         \
        }                                                                                     \
    } while (false)

static int32_t read_short(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    const int32_t size = *(const int32_t *)context;
    if (offset < 0 || offset > size || capacity < 0)
        return -1;
    int32_t count = size - offset;
    if (count > 23)
        count = 23;
    if (count > capacity)
        count = capacity;
    memcpy(destination, document + offset, (size_t)count);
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

static mpd_dash_plan_workspace plan_space(uint8_t *urls, int32_t capacity)
{
    return (mpd_dash_plan_workspace){
        .urls = urls, .url_capacity = capacity, .scratch = scratch, .scratch_capacity = sizeof scratch
    };
}

static bool omitted(const list_shape *shape, int32_t row)
{
    return (shape->missing & (UINT32_C(1) << (row % shape->group))) != 0;
}

static int32_t make_document(const list_shape *shape)
{
    static const char header[] =
        "<?xml version='1.0'?><MPD xmlns='urn:mpeg:dash:schema:mpd:2011'><Period>"
        "<BaseURL>../assets/</BaseURL><SegmentList><Initialization sourceURL='init.m4s' range='0-31'/>";
    static const char footer[] =
        "</SegmentList><AdaptationSet><Representation id='r'/></AdaptationSet></Period></MPD>";
    size_t size = sizeof header - 1;
    memcpy(document, header, size);
    for (int32_t i = 0; i < shape->count; ++i) {
        const bool last = i == shape->count - 1;
        const int group = (int)(i / shape->group);
        const char *path = i & 1 ? "../video/./" : "../video/";
        const char *escape = i & 1 ? "&#38;" : "&amp;";
        char range[80] = {0};
        if (last && shape->change == malformed_range) {
            memcpy(range, " mediaRange='bad'", sizeof " mediaRange='bad'");
        } else if (!omitted(shape, i)) {
            int64_t first = shape->first + i * shape->step;
            if (last && shape->change == late_range)
                ++first;
            if (last && shape->change == duplicate_range)
                first -= shape->step;
            const int printed = snprintf(range, sizeof range, " mediaRange='%" PRId64 "-%" PRId64 "'",
                first, first + shape->width_minus_one + i * shape->width_step);
            if (printed < 0 || (size_t)printed >= sizeof range)
                return -1;
        }
        const char *marker = (last && shape->change == late_url) ? "different" : "track";
        const int wrote = shape->constant_url ?
            snprintf((char *)document + size, sizeof document - size, "%s<SegmentURL media='%sfixed.media'%s/>",
                i == 29 ? "<!-- chunk boundary -->" : "", path, range) :
            snprintf((char *)document + size, sizeof document - size,
                "%s<SegmentURL media='%s%d.m4s?m=%%2F%d%sx=t#%s'%s/>",
                i == 29 ? "<!-- chunk boundary -->" : "", path, group, group, escape, marker, range);
        if (wrote < 0 || (size_t)wrote >= sizeof document - size)
            return -1;
        size += (size_t)wrote;
    }
    if (sizeof footer - 1 > sizeof document - size)
        return -1;
    memcpy(document + size, footer, sizeof footer - 1);
    return (int32_t)(size + sizeof footer - 1);
}

static bool matching_resource(mpd_dash_location a, mpd_dash_location b)
{
    return a.flags == b.flags && a.first_byte == b.first_byte && a.last_byte == b.last_byte;
}

static bool matching_location(mpd_dash_location a, mpd_dash_location b)
{
    return a.length == b.length && matching_resource(a, b) &&
        memcmp(compact_urls + a.offset, affine_urls + b.offset, (size_t)a.length) == 0;
}

static bool matching_segment(mpd_dash_plan_segment a, mpd_dash_plan_segment b)
{
    return a.number == b.number && a.time == b.time && a.duration == b.duration &&
        matching_resource(a.resource, b.resource);
}

static bool matching_row(const mpd_dash_compact_list_plan *reference, int32_t position,
    const mpd_dash_plan_segment *actual, const uint8_t *url, int32_t length)
{
    mpd_dash_plan_segment expected;
    if (mpd_dash_compact_list_segment(reference, &saved, position, &expected) != 0)
        return false;
    const int32_t size = mpd_dash_write_packed_list_url_utf8(&reference->packed, compact_urls,
        &expected.resource, expected_output, sizeof expected_output);
    return size > 0 && length == size && matching_segment(expected, *actual) &&
        memcmp(url, expected_output, (size_t)length) == 0;
}

typedef struct {
    const mpd_dash_compact_list_plan *reference;
    int32_t next, stop;
    bool equal;
} visit_state;

static bool visit(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    visit_state *state = context;
    state->equal &= position == state->next && matching_row(state->reference, position, segment, url, length);
    ++state->next;
    return state->equal && state->next != state->stop;
}

static int opens(int32_t *length, mpd_dash_snapshot *whole, mpd_dash_stream_snapshot *streamed)
{
    const mpd_dash_workspace whole_space = parse_space(&whole_xml), chunk_space = parse_space(&chunk_xml);
    const mpd_dash_source source = {.read_at = read_short, .context = length, .length = *length};
    CHECK(*length > (int32_t)sizeof chunk);
    CHECK(mpd_dash_read_snapshot_utf8(document, *length, 16, &whole_space, NULL, whole) == 0);
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 16, &stream, &chunk_space, streamed) == 0);
    CHECK(streamed->run_count >= 2 && streamed->snapshot.document.track_count == 1);
    return 0;
}

static int positive(const list_shape *shape, bool windowed)
{
    int32_t length = make_document(shape);
    mpd_dash_snapshot whole;
    mpd_dash_stream_snapshot streamed;
    CHECK(opens(&length, &whole, &streamed) == 0);
    const mpd_dash_plan_workspace normal_space = plan_space(compact_urls, sizeof compact_urls);
    const mpd_dash_plan_workspace affine_space = plan_space(affine_urls, sizeof affine_urls);
    mpd_dash_plan_options options = full;
    if (windowed) {
        options.first = 3;
        options.last = shape->count - 4;
    }

    mpd_dash_affine_list_plan plan;
    mpd_dash_compact_list_plan reference;
    const int32_t status = mpd_dash_plan_stream_affine_list_track_utf8(&streamed, 0, &options, &affine_space,
        chunk, sizeof chunk, &plan);
    if (status != 0)
        fprintf(stderr, "Cannot plan affine ranges: %d (group %" PRId32 ", step %" PRId64 ", missing 0x%" PRIx32 ")\n",
            status, shape->group, shape->step, shape->missing);
    CHECK(status == 0);
    CHECK(mpd_dash_plan_affix_list_snapshot_track_utf8(&whole, 0, &options, &normal_space,
        &saved, hash, hash_capacity, &reference) == 0);
    const int32_t first = windowed ? options.first : 1;
    const int32_t last = windowed ? options.last : shape->count;
    const int32_t count = last - first + 1;
    CHECK(plan.first_number == first && reference.first_number == first);
    CHECK(plan.track.segment_count == count && reference.packed.track.segment_count == count);
    CHECK(plan.track.kind == reference.packed.track.kind && plan.track.timescale == reference.packed.track.timescale);
    CHECK(plan.track.presentation_time_offset == reference.packed.track.presentation_time_offset);
    CHECK(matching_location(reference.packed.track.base_url, plan.track.base_url));
    CHECK(matching_location(reference.packed.track.initialization, plan.track.initialization));
    CHECK(matching_location(reference.packed.track.index, plan.track.index));

    memset(document, 0xa5, sizeof document);
    memset(chunk, 0xa5, sizeof chunk);
    memset(projected, 0xa5, sizeof projected);
    memset(scratch, 0xa5, sizeof scratch);
    memset(runs, 0xa5, sizeof runs);
    for (int32_t i = count - 1; i >= 0; --i) {
        mpd_dash_plan_segment actual;
        const int32_t bytes = mpd_dash_affine_list_segment_utf8(&plan, affine_urls, i,
            output, sizeof output, &actual);
        CHECK(bytes > 0 && matching_row(&reference, i, &actual, output, bytes));
        CHECK(mpd_dash_affine_list_segment_utf8(&plan, affine_urls, i, NULL, 0, NULL) == bytes);
        const int32_t original = first - 1 + i;
        CHECK(actual.number == original + 1);
        if (omitted(shape, original)) {
            CHECK(actual.resource.flags == 0 && actual.resource.first_byte == 0 && actual.resource.last_byte == 0);
        } else {
            const int64_t start = shape->first + original * shape->step;
            CHECK(actual.resource.flags == MPD_DASH_LOCATION_RANGE && actual.resource.first_byte == start &&
                actual.resource.last_byte == start + shape->width_minus_one + original * shape->width_step);
        }
    }
    visit_state state = {.reference = &reference, .equal = true};
    CHECK(mpd_dash_visit_affine_list_segments_utf8(&plan, affine_urls, 0, count, output, sizeof output,
        visit, &state) == count && state.equal && state.next == count);
    state = (visit_state){.reference = &reference, .next = 1, .stop = 4, .equal = true};
    CHECK(mpd_dash_visit_affine_list_segments_utf8(&plan, affine_urls, 1, count - 1, output, sizeof output,
        visit, &state) == 3 && state.equal && state.next == 4);
    CHECK(mpd_dash_affine_list_segment_utf8(&plan, affine_urls, count, output, sizeof output, NULL) < 0);
    CHECK(mpd_dash_affine_list_segment_utf8(&plan, affine_urls, 0, output, 1, NULL) < 0);
    return 0;
}

static int rejected(const list_shape *shape, int32_t retained)
{
    int32_t length = make_document(shape);
    mpd_dash_snapshot whole;
    mpd_dash_stream_snapshot streamed;
    CHECK(opens(&length, &whole, &streamed) == 0);
    const mpd_dash_plan_workspace affine_space = plan_space(affine_urls, sizeof affine_urls);
    const mpd_dash_plan_workspace normal_space = plan_space(compact_urls, sizeof compact_urls);
    mpd_dash_affine_list_plan plan;
    mpd_dash_compact_list_plan fallback;

    mpd_dash_plan_options options = full;
    // The rejection is beyond the requested window for the late deviations.
    options.last = 17;
    CHECK(mpd_dash_plan_stream_affine_list_track_utf8(&streamed, 0, &options, &affine_space,
        chunk, sizeof chunk, &plan) == MPD_DASH_COMPACT_UNSUPPORTED);
    CHECK(mpd_dash_plan_stream_compact_list_track_utf8(&streamed, 0, &full, &normal_space,
        &saved, hash, hash_capacity, true, chunk, sizeof chunk, &fallback) == 0);
    CHECK(fallback.packed.track.segment_count == retained);
    return 0;
}

int main(void)
{
    const list_shape first_missing = {
        .count = 63, .group = 3, .missing = 1, .first = 19, .step = 137, .width_minus_one = 58
    };
    const list_shape middle_missing = {
        .count = 63, .group = 7, .missing = UINT32_C(1) << 3,
        .first = 23571, .step = -239, .width_minus_one = 102
    };
    const list_shape maximum = {
        .count = 56, .group = 2, .first = INT64_MAX - 55 * INT64_C(999) - 78,
        .step = 999, .width_minus_one = 78
    };
    const list_shape constant = {
        .count = 63, .group = 7, .first = 0, .step = 55, .width_minus_one = 48, .constant_url = true
    };
    const list_shape changing_end = {
        .count = 67, .group = 5, .missing = UINT32_C(1) << 2,
        .first = 100, .width_minus_one = 77, .width_step = 11
    };
    CHECK(positive(&first_missing, false) == 0);
    CHECK(positive(&middle_missing, true) == 0);
    CHECK(positive(&maximum, false) == 0);
    CHECK(positive(&constant, true) == 0);
    CHECK(positive(&changing_end, false) == 0);

    list_shape unusual = {.count = 64, .group = 4, .missing = 2, .first = 100, .step = 127, .width_minus_one = 42};
    unusual.change = late_range;
    CHECK(rejected(&unusual, unusual.count) == 0);
    unusual.change = late_url;
    CHECK(rejected(&unusual, unusual.count) == 0);
    unusual.change = duplicate_range;
    CHECK(rejected(&unusual, unusual.count - 1) == 0);
    unusual.change = malformed_range;
    CHECK(rejected(&unusual, unusual.count - 1) == 0);
    unusual.change = regular;
    unusual.missing = 3;
    CHECK(rejected(&unusual, unusual.count - unusual.count / unusual.group) == 0);
    puts("DASH affine ranged list parity, ownership, windows and fallback passed");
    return 0;
}
