#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { row_count = 8, hash_count = 2 * row_count, url_capacity = 512 };
static_assert(sizeof(mpd_dash_list_url) == 12);

static uint8_t input[] =
    "<MPD><Period><AdaptationSet><SegmentList>"
    "<Initialization sourceURL='init.m4s' range='0-1'/>"
    "<SegmentURL media='../video/0.m4s?auth=a%2F0&amp;exp=123#track' mediaRange='1-4'/>"
    "<SegmentURL media='../video/1.m4s?auth=a%2F1&amp;exp=123#track'/>"
    "<SegmentURL media='../video/./0.m4s?auth=a%2F0&#38;exp=123#track' mediaRange='1-4'/>"
    "<SegmentURL media='../video/0.m4s?auth=a%2F0&amp;exp=123#track' mediaRange='9-12'/>"
    "<SegmentURL media='../video/0.m4s?auth=a%2F0&amp;exp=123#track' mediaRange='9-12'/>"
    "<SegmentURL media='../video/2.m4s?auth=a%2F2&amp;exp=123#track' mediaRange='0-0'/>"
    "<SegmentURL media='../video/3.m4s?auth=a%2F3&amp;exp=123#track'/>"
    "</SegmentList><Representation id='ranged'/></AdaptationSet>"
    "<AdaptationSet><SegmentList>"
    "<SegmentURL media='one.m4s'/>"
    "<SegmentURL media='two.m4s?auth=b%2Fx&amp;exp=123' mediaRange='invalid'/>"
    "<SegmentURL media='./one.m4s'/>"
    "</SegmentList><Representation id='range-free'/></AdaptationSet>"
    "<AdaptationSet><Representation id='single'/></AdaptationSet></Period></MPD>";

static mpd_xml_token tokens[96];
static mpd_xml_resolved names[96];
static mpd_xml_name depth[16];
static mpd_xml_binding bindings[12];
static mpd_dash_track tracks[3];
static uint8_t expanded_urls[url_capacity], packed_urls[url_capacity], compact_urls[url_capacity];
static uint8_t scratch[5 * url_capacity], output[url_capacity];
static mpd_dash_plan_segment expanded_rows[row_count], packed_rows[row_count];
static mpd_dash_list_url compact_rows[row_count];
static mpd_dash_list_range ranges[row_count];
static uint32_t hash[hash_count];

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = sizeof tokens / sizeof *tokens,
    .nesting = depth, .max_depth = sizeof depth / sizeof *depth,
    .scope = bindings, .scope_capacity = sizeof bindings / sizeof *bindings,
    .tracks = tracks, .track_capacity = sizeof tracks / sizeof *tracks
};

static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd?token=u%2Fv#position";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_count, .max_declarations = row_count
};
static const mpd_dash_plan_workspace build = {
    .urls = compact_urls, .url_capacity = sizeof compact_urls,
    .scratch = scratch, .scratch_capacity = sizeof scratch
};
static const mpd_dash_compact_list_workspace compact = {
    .rows = compact_rows, .ranges = ranges, .row_capacity = row_count
};

#define CHECK(condition)                                                                         \
    do {                                                                                         \
        if (!(condition)) {                                                                      \
            fprintf(stderr, "DASH compact list check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                            \
        }                                                                                        \
    } while (false)

typedef struct {
    int32_t next, stop_at;
    bool invalid;
} list_visit;

static bool matching_row(const mpd_dash_plan_segment *saved, const mpd_dash_plan_segment *expected,
    const uint8_t *url, int32_t length)
{
    return saved->number == expected->number && saved->time == expected->time &&
        saved->duration == expected->duration && length == expected->resource.length &&
        saved->resource.flags == expected->resource.flags &&
        saved->resource.first_byte == expected->resource.first_byte &&
        saved->resource.last_byte == expected->resource.last_byte &&
        (length == 0 || (url && memcmp(url, expanded_urls + expected->resource.offset, (size_t)length) == 0));
}

static bool visit(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    list_visit *state = context;
    state->invalid = position != state->next++ || segment->resource.length != length ||
        segment->resource.reserved != 0 || !matching_row(segment, expanded_rows + position, url, length);
    return !state->invalid && position != state->stop_at;
}

static int build_reference(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, mpd_dash_track_plan *reference)
{
    mpd_dash_plan_workspace work = build;
    work.segments = expanded_rows;
    work.segment_capacity = row_count;
    work.urls = expanded_urls;
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = hash_count};
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, ordinal, options, &work, &list, reference) == 0);

    work.segments = packed_rows;
    work.urls = packed_urls;
    mpd_dash_packed_list_plan packed;
    CHECK(mpd_dash_plan_packed_list_snapshot_track_utf8(snapshot, ordinal, options, &work, hash, hash_count, &packed) == 0);
    CHECK(packed.track.segment_count == reference->segment_count);
    for (int32_t i = 0; i < reference->segment_count; ++i) {
        int32_t length = mpd_dash_write_packed_list_url_utf8(&packed, packed_urls, &packed_rows[i].resource,
            output, sizeof output);
        CHECK(length >= 0 && matching_row(packed_rows + i, expanded_rows + i, output, length));
    }
    return 0;
}

static int check_result(const mpd_dash_compact_list_plan *plan, const mpd_dash_compact_list_workspace *saved,
    const mpd_dash_track_plan *reference)
{
    const mpd_dash_track_plan *track = &plan->packed.track;
    CHECK(track->segment_count == reference->segment_count && track->kind == reference->kind &&
        track->timescale == reference->timescale && track->presentation_time_offset == reference->presentation_time_offset);
    CHECK(track->initialization.flags == reference->initialization.flags &&
        track->initialization.first_byte == reference->initialization.first_byte &&
        track->initialization.last_byte == reference->initialization.last_byte &&
        track->initialization.length == reference->initialization.length &&
        memcmp(compact_urls + track->initialization.offset, expanded_urls + reference->initialization.offset,
            (size_t)track->initialization.length) == 0);

    mpd_dash_plan_segment segment;
    for (int32_t i = 0; i < track->segment_count; ++i) {
        CHECK(mpd_dash_compact_list_segment(plan, saved, i, &segment) == 0);
        int32_t length = mpd_dash_write_packed_list_url_utf8(&plan->packed, compact_urls, &segment.resource,
            output, sizeof output);
        CHECK(length >= 0 && matching_row(&segment, expanded_rows + i, output, length));
    }
    CHECK(mpd_dash_compact_list_segment(plan, saved, -1, &segment) == MPD_DASH_INVALID);
    CHECK(mpd_dash_compact_list_segment(plan, saved, track->segment_count, &segment) == MPD_DASH_INVALID);

    list_visit state = {.stop_at = -1};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(plan, saved, compact_urls, 0, track->segment_count,
        output, sizeof output, visit, &state) == track->segment_count);
    CHECK(!state.invalid && state.next == track->segment_count);
    state = (list_visit){.next = 1, .stop_at = 1};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(plan, saved, compact_urls, 1, track->segment_count - 1,
        output, sizeof output, visit, &state) == 1);
    CHECK(!state.invalid && state.next == 2);
    CHECK(mpd_dash_visit_compact_list_segments_utf8(plan, saved, compact_urls, track->segment_count, 0,
        NULL, 0, visit, &state) == 0);
    return 0;
}

int main(void)
{
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(input, sizeof input - 1, 16, &parse, NULL, &snapshot) == 0);
    mpd_dash_track_plan reference;
    mpd_dash_compact_list_plan plan;

    mpd_dash_compact_list_workspace range_free = compact;
    range_free.ranges = NULL;
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 0, &full, &build, &range_free, hash,
        hash_count, &plan) == MPD_DASH_CAPACITY);
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 2, &full, &build, &range_free, hash,
        hash_count, &plan) == MPD_DASH_COMPACT_UNSUPPORTED);
    CHECK(build_reference(&snapshot, 1, &full, &reference) == 0);
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 1, &full, &build, &range_free, hash,
        hash_count, &plan) == 0);
    CHECK(plan.first_number == 1 && plan.packed.track.segment_count == 2);
    CHECK(check_result(&plan, &range_free, &reference) == 0);

    CHECK(build_reference(&snapshot, 0, &full, &reference) == 0);
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 0, &full, &build, &compact, hash,
        hash_count, &plan) == 0);
    CHECK(plan.packed.track.segment_count == 5 && check_result(&plan, &compact, &reference) == 0);
    CHECK(ranges[0].first == 1 && ranges[2].first == 9 && ranges[3].first == 0 && ranges[3].last == 0);

    mpd_dash_plan_options window = full;
    window.first = 2;
    window.last = 4;
    CHECK(build_reference(&snapshot, 0, &window, &reference) == 0);
    mpd_dash_compact_list_workspace tight = compact;
    tight.row_capacity = 3;
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 0, &window, &build, &tight, hash,
        8, &plan) == MPD_DASH_CAPACITY);
    tight.row_capacity = 4;
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 0, &window, &build, &tight, hash,
        4, &plan) == MPD_DASH_CAPACITY);
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 0, &window, &build, &tight, hash,
        8, &plan) == 0);
    CHECK(plan.first_number == 2 && plan.packed.track.segment_count == 3);

    memset(input, 0x5c, sizeof input);
    memset(tokens, 0x5c, sizeof tokens);
    memset(names, 0x5c, sizeof names);
    memset(scratch, 0x5c, sizeof scratch);
    memset(hash, 0x5c, sizeof hash);
    CHECK(check_result(&plan, &tight, &reference) == 0);
    const int32_t length = expanded_rows[0].resource.length;
    list_visit state = {.stop_at = -1};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&plan, &tight, compact_urls, 0, 1,
        output, length - 1, visit, &state) == MPD_DASH_CAPACITY);
    CHECK(state.next == 0);
    CHECK(mpd_dash_visit_compact_list_segments_utf8(&plan, &tight, compact_urls, 0, 1,
        output, length, visit, &state) == 1);
    CHECK(!state.invalid && state.next == 1);
    puts("DASH compact list checks passed");
    return 0;
}
