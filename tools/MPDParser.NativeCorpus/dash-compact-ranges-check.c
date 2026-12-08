#include "mpdparser.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { row_capacity = 64, url_limit = 4300, lane_count = 10, input_capacity = row_capacity * url_limit };

typedef struct {
    int32_t lane, variant;
    int64_t first, last;
} expected_row;

typedef enum { small_ranges, wide_start, wide_delta } range_case;

static mpd_xml_token tokens[256];
static mpd_xml_resolved names[256];
static mpd_xml_name depth[16];
static mpd_xml_binding bindings[24];
static mpd_dash_track tracks[2];
static mpd_dash_list_url reference_rows[row_capacity], compact_rows[row_capacity];
static mpd_dash_list_range reference_ranges[row_capacity];
static alignas(mpd_dash_list_range) uint8_t compact_ranges[16 * row_capacity + 16];
static uint32_t hash[2 * row_capacity];
static uint8_t input[input_capacity], reference_urls[input_capacity], compact_urls[input_capacity];
static uint8_t scratch[5 * url_limit], output[url_limit], reference_output[url_limit];
static char lane_component[4097], expected_output[url_limit];
static expected_row expected[row_capacity];
static int32_t expected_count;
static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd";

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = sizeof tokens / sizeof *tokens,
    .nesting = depth, .max_depth = sizeof depth / sizeof *depth,
    .scope = bindings, .scope_capacity = sizeof bindings / sizeof *bindings,
    .tracks = tracks, .track_capacity = sizeof tracks / sizeof *tracks
};
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_capacity, .max_declarations = row_capacity
};
static const mpd_dash_plan_workspace reference_space = {
    .urls = reference_urls, .url_capacity = sizeof reference_urls,
    .scratch = scratch, .scratch_capacity = sizeof scratch
};
static const mpd_dash_plan_workspace compact_space = {
    .urls = compact_urls, .url_capacity = sizeof compact_urls,
    .scratch = scratch, .scratch_capacity = sizeof scratch
};
static const mpd_dash_compact_list_workspace reference_saved = {
    .rows = reference_rows, .ranges = reference_ranges, .row_capacity = row_capacity
};
static const mpd_dash_compact_list_workspace compact_saved = {
    .rows = compact_rows, .ranges = (mpd_dash_list_range *)compact_ranges, .row_capacity = row_capacity
};

#define CHECK(condition)                                                                        \
    do {                                                                                        \
        if (!(condition)) {                                                                     \
            fprintf(stderr, "DASH compact range check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                           \
        }                                                                                       \
    } while (false)

static void fill_lane(int32_t lane)
{
    memset(lane_component, 'a' + lane, sizeof lane_component - 1);
}

static bool append_row(size_t *used, expected_row row, const char *malformed, bool alternate, bool unique)
{
    char range[80] = {0};
    if (malformed || row.first >= 0) {
        const int length = malformed ?
            snprintf(range, sizeof range, " mediaRange='%s'", malformed) :
            snprintf(range, sizeof range, " mediaRange='%" PRId64 "-%" PRId64 "'", row.first, row.last);
        if (length < 0 || (size_t)length >= sizeof range)
            return false;
    }

    fill_lane(row.lane);
    const int wrote = snprintf((char *)input + *used, sizeof input - *used,
        "<SegmentURL media='../lane-%" PRId32 "/%s%s/clip-%" PRId32 ".m4s?auth=q%%2F%" PRId32 "%skind=video#part'%s/>",
        row.lane, alternate ? "./" : "", lane_component, row.variant, row.lane, alternate ? "&#38;" : "&amp;", range);
    if (wrote < 0 || (size_t)wrote >= sizeof input - *used)
        return false;
    *used += (size_t)wrote;
    if (unique)
        expected[expected_count++] = row;
    return true;
}

static int32_t make_document(range_case test)
{
    static const char header[] =
        "<MPD><Period><AdaptationSet><SegmentList><Initialization sourceURL='init.m4s' range='0-31'/>";
    static const char footer[] = "</SegmentList><Representation id='r'/></AdaptationSet></Period></MPD>";
    size_t used = sizeof header - 1;
    memcpy(input, header, used);
    expected_count = 0;
    for (int32_t lane = 0; lane < lane_count; ++lane) {
        const int64_t first = 41 + lane * 173;
        const expected_row low = {lane, 0, first, first + lane * 19 + 103};
        const expected_row high = lane == 4 ?
            (expected_row){lane, 1, UINT32_MAX, (int64_t)UINT32_MAX + 83} :
            (expected_row){lane, 1, -1, -1};
        if (!append_row(&used, low, NULL, false, true) ||
            !append_row(&used, high, lane == 1 ? "350-349" : NULL, false, true))
            return -1;
    }

    // Both an old anchor and a literal lane past the anchor budget recur.
    // The alternate XML spelling resolves to byte-identical media URLs.
    if (!append_row(&used, expected[0], NULL, true, false) ||
        !append_row(&used, expected[3], NULL, true, false) ||
        !append_row(&used, expected[18], NULL, true, false) ||
        !append_row(&used, (expected_row){1, 0, 1000000, 1000173}, NULL, true, true))
        return -1;
    if (test == wide_start &&
        !append_row(&used, (expected_row){2, 0, (int64_t)UINT32_MAX + 1, (int64_t)UINT32_MAX + 512},
            NULL, true, true))
        return -1;
    if (test == wide_delta &&
        !append_row(&used, (expected_row){2, 1, 7, (int64_t)UINT32_MAX + 7}, NULL, true, true))
        return -1;
    if (sizeof footer - 1 > sizeof input - used)
        return -1;
    memcpy(input + used, footer, sizeof footer - 1);
    return (int32_t)(used + sizeof footer - 1);
}

static bool check_row(const mpd_dash_plan_segment *segment, int32_t number, const uint8_t *url, int32_t length)
{
    const expected_row record = expected[number - 1];
    const bool present = record.first >= 0;
    fill_lane(record.lane);
    const int size = snprintf(expected_output, sizeof expected_output,
        "https://example.test/a/lane-%" PRId32 "/%s/clip-%" PRId32 ".m4s?auth=q%%2F%" PRId32 "&kind=video#part",
        record.lane, lane_component, record.variant, record.lane);
    return segment->number == number && segment->time == 0 && segment->duration == 0 &&
        segment->resource.flags == (present ? MPD_DASH_LOCATION_RANGE : 0u) &&
        segment->resource.first_byte == (present ? record.first : 0) &&
        segment->resource.last_byte == (present ? record.last : 0) &&
        size > 4096 && size == length && url && memcmp(url, expected_output, (size_t)length) == 0;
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

static bool canary_intact(int32_t stride)
{
    for (size_t i = (size_t)stride * row_capacity; i < sizeof compact_ranges; ++i) {
        if (compact_ranges[i] != 0x5c)
            return false;
    }
    return true;
}

static int run_case(range_case test, int32_t stride, int32_t first, int32_t last, int32_t expected_status)
{
    const int32_t length = make_document(test);
    CHECK(length > 0);
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(input, length, 16, &parse, NULL, &snapshot) == 0);
    mpd_dash_plan_options options = full;
    options.first = first;
    options.last = last;
    mpd_dash_compact_list_plan reference, candidate;
    CHECK(mpd_dash_plan_affix_list_snapshot_track_utf8(&snapshot, 0, &options, &reference_space,
        &reference_saved, hash, 2 * row_capacity, &reference) == 0);
    memset(compact_ranges, 0x5c, sizeof compact_ranges);
    const int32_t status = mpd_dash_plan_compact_ranges_snapshot_track_utf8(&snapshot, 0, &options, &compact_space,
        &compact_saved, hash, 2 * row_capacity, stride, true, &candidate);
    if (expected_status != status)
        fprintf(stderr, "Compact range case %d, stride %" PRId32 ": expected %" PRId32 ", got %" PRId32 "\n",
            (int)test, stride, expected_status, status);
    CHECK(status == expected_status && canary_intact(stride));
    if (status != 0)
        return 0;

    const int32_t from = first ? first : 1;
    const int32_t to = !last || last > expected_count ? expected_count : last;
    const int32_t count = to - from + 1;
    CHECK(reference.first_number == from && candidate.first_number == from);
    CHECK(reference.packed.track.segment_count == count && candidate.packed.track.segment_count == count);
    CHECK(reference.packed.max_url_bytes == candidate.packed.max_url_bytes);
    if (test == small_ranges && !first && !last)
        CHECK(candidate.packed.track.url_bytes < reference.packed.track.url_bytes);
    memset(input, 0xa5, (size_t)length);
    memset(scratch, 0xa5, sizeof scratch);
    memset(hash, 0xa5, sizeof hash);

    for (int32_t i = count - 1; i >= 0; --i) {
        mpd_dash_plan_segment normal, actual;
        CHECK(mpd_dash_compact_list_segment(&reference, &reference_saved, i, &normal) == 0);
        CHECK(mpd_dash_compact_list_segment(&candidate, &compact_saved, i, &actual) == 0);
        const int32_t normal_bytes = mpd_dash_write_packed_list_url_utf8(&reference.packed, reference_urls,
            &normal.resource, reference_output, sizeof reference_output);
        const int32_t candidate_bytes = mpd_dash_write_packed_list_url_utf8(&candidate.packed, compact_urls,
            &actual.resource, output, sizeof output);
        CHECK(normal_bytes == candidate_bytes && check_row(&normal, from + i, reference_output, normal_bytes));
        CHECK(check_row(&actual, from + i, output, candidate_bytes));
        CHECK(mpd_dash_write_packed_list_url_utf8(&candidate.packed, compact_urls, &actual.resource, NULL, 0) ==
            candidate_bytes);
    }

    visitor_state state = {.next = 0, .first_number = from, .valid = true};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&reference, &reference_saved, reference_urls, 0, count, output,
        sizeof output, visit, &state) == count && state.valid && state.next == count);
    state = (visitor_state){.next = 0, .first_number = from, .valid = true};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&candidate, &compact_saved, compact_urls, 0, count, output,
        sizeof output, visit, &state) == count && state.valid && state.next == count);
    state = (visitor_state){.next = count - 2, .first_number = from, .valid = true};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&candidate, &compact_saved, compact_urls, count - 2, 2, output,
        sizeof output, visit, &state) == 2 && state.valid && state.next == count);
    return 0;
}

int main(void)
{
    CHECK(run_case(small_ranges, 8, 0, 0, 0) == 0);
    CHECK(run_case(small_ranges, 8, 5, 21, 0) == 0);
    CHECK(run_case(wide_start, 8, 0, 0, MPD_DASH_RANGE_STORAGE_UNSUPPORTED) == 0);
    CHECK(run_case(wide_start, 8, 2, 21, 0) == 0);
    CHECK(run_case(wide_start, 12, 0, 0, 0) == 0);
    CHECK(run_case(wide_delta, 8, 0, 0, MPD_DASH_RANGE_STORAGE_UNSUPPORTED) == 0);
    CHECK(run_case(wide_delta, 12, 0, 0, MPD_DASH_RANGE_STORAGE_UNSUPPORTED) == 0);
    CHECK(run_case(wide_delta, 16, 5, 0, 0) == 0);
    puts("DASH compact range layouts, URL anchors, dedup and windows passed");
    return 0;
}
