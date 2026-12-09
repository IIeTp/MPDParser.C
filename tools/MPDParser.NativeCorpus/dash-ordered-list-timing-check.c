#include <stdio.h>

#include "mpdparser.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "DASH ordered list timing check failed at %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (false)

#define MANIFEST_OPEN "<MPD><Period duration='PT4S'><AdaptationSet><Representation id='v'>"
#define MANIFEST_CLOSE "</Representation></AdaptationSet></Period></MPD>"
#define URLS_FOUR "<SegmentURL media='a.m4s'/><SegmentURL media='a.m4s'/>" \
    "<SegmentURL media='b.m4s'/><SegmentURL media='c.m4s'/>"

static mpd_xml_token tokens[192];
static mpd_xml_resolved names[192];
static mpd_xml_name depth[16];
static mpd_xml_binding bindings[24];
static mpd_dash_track tracks[2];
static mpd_dash_plan_segment rows[16];
static mpd_dash_timeline_run runs[16];
static uint8_t urls[4096], scratch[5 * 512];

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = 192,
    .nesting = depth, .max_depth = 16, .scope = bindings, .scope_capacity = 24,
    .tracks = tracks, .track_capacity = 2,
};

static const uint8_t effective_url[] = "https://cdn.example.test/path/manifest.mpd";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = 16, .max_declarations = 32,
};

static const mpd_dash_plan_workspace output = {
    .segments = rows, .segment_capacity = 16, .urls = urls, .url_capacity = sizeof urls,
    .scratch = scratch, .scratch_capacity = sizeof scratch, .runs = runs, .run_capacity = 16,
};

static int32_t plan(const uint8_t *xml, int32_t length, const mpd_dash_plan_options *options,
    const mpd_dash_plan_workspace *workspace, mpd_dash_track_plan *result)
{
    mpd_dash_snapshot snapshot;
    int32_t status = mpd_dash_read_snapshot_utf8(xml, length, 32, &parse, NULL, &snapshot);
    return status < 0 ? status : mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 0, options, workspace, result);
}

static int constant(void)
{
    static const uint8_t xml[] = MANIFEST_OPEN
        "<SegmentList timescale='1000' startNumber='7' presentationTimeOffset='13' duration='4'>"
        "<SegmentTimeline><S t='90' d='8' r='3'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    mpd_dash_plan_options slice = full;
    slice.first = 2;
    slice.last = 4;
    mpd_dash_plan_workspace no_runs = output;
    no_runs.runs = NULL;
    no_runs.run_capacity = 0;
    mpd_dash_track_plan result;
    CHECK(plan(xml, sizeof xml - 1, &slice, &no_runs, &result) == 0);
    CHECK(result.segment_count == 3 && result.timescale == 1000 && result.presentation_time_offset == 13);
    for (int32_t i = 0; i < result.segment_count; ++i) {
        CHECK(rows[i].number == 8 + i && rows[i].time == 17 + 4 * i && rows[i].duration == 4);
    }
    return 0;
}

static int timeline(void)
{
    static const uint8_t xml[] = MANIFEST_OPEN
        "<SegmentList timescale='2' startNumber='15' presentationTimeOffset='3'>"
        "<SegmentTimeline><S t='3' d='2' r='2'/><S t='10' d='3'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    mpd_dash_plan_options slice = full;
    slice.first = 2;
    slice.last = 4;
    mpd_dash_track_plan result;
    CHECK(plan(xml, sizeof xml - 1, &slice, &output, &result) == 0);
    CHECK(result.segment_count == 3 && result.timescale == 2 && result.presentation_time_offset == 3);
    CHECK(rows[0].number == 16 && rows[0].time == 5 && rows[0].duration == 2);
    CHECK(rows[1].number == 17 && rows[1].time == 7 && rows[1].duration == 2);
    CHECK(rows[2].number == 18 && rows[2].time == 10 && rows[2].duration == 3);
    mpd_dash_plan_workspace direct = output;
    direct.runs = NULL;
    direct.run_capacity = 0;
    direct.segment_capacity = 3;
    rows[3].number = INT64_MAX;
    CHECK(plan(xml, sizeof xml - 1, &slice, &direct, &result) == 0);
    CHECK(result.segment_count == 3 && result.timescale == 2 && result.presentation_time_offset == 3);
    CHECK(rows[0].number == 16 && rows[0].time == 5 && rows[0].duration == 2);
    CHECK(rows[1].number == 17 && rows[1].time == 7 && rows[1].duration == 2);
    CHECK(rows[2].number == 18 && rows[2].time == 10 && rows[2].duration == 3);
    CHECK(rows[3].number == INT64_MAX);
    --direct.segment_capacity;
    rows[2].number = INT64_MAX;
    CHECK(plan(xml, sizeof xml - 1, &slice, &direct, &result) == MPD_DASH_CAPACITY);
    CHECK(result.segment_count == 0 && rows[2].number == INT64_MAX);
    ++direct.segment_capacity;
    direct.run_capacity = 1;
    CHECK(plan(xml, sizeof xml - 1, &slice, &direct, &result) == MPD_DASH_INVALID);
    direct.run_capacity = 0;

    static const uint8_t pattern[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><Pattern id='1'><P d='2'/><P d='3'/></Pattern>"
        "<S p='1' t='3' r='3'/></SegmentTimeline>" URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    CHECK(plan(pattern, sizeof pattern - 1, &slice, &direct, &result) == 0);
    CHECK(result.segment_count == 3);
    CHECK(rows[0].time == 5 && rows[0].duration == 3);
    CHECK(rows[1].time == 8 && rows[1].duration == 2);
    CHECK(rows[2].time == 10 && rows[2].duration == 3);

    mpd_dash_plan_workspace one_run = output;
    one_run.run_capacity = 1;
    CHECK(plan(xml, sizeof xml - 1, &slice, &one_run, &result) == MPD_DASH_CAPACITY);
    CHECK(result.segment_count == 0);

    static const uint8_t open_repeat[] = MANIFEST_OPEN
        "<SegmentList timescale='2' presentationTimeOffset='3'><SegmentTimeline>"
        "<S t='3' d='2' r='-1'/></SegmentTimeline>" URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    CHECK(plan(open_repeat, sizeof open_repeat - 1, &slice, &one_run, &result) == 0);
    CHECK(result.segment_count == 3);
    for (int32_t i = 0; i < result.segment_count; ++i) {
        CHECK(rows[i].number == 2 + i && rows[i].time == 5 + 2 * i && rows[i].duration == 2);
    }
    return 0;
}

static int errors(void)
{
    static const uint8_t short_timeline[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><S d='1' r='1'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t zero_duration[] = MANIFEST_OPEN
        "<SegmentList duration='0'>" URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t zero_run[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><S d='0' r='3'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t long_duration[] = MANIFEST_OPEN
        "<SegmentList presentationTimeOffset='1' duration='9223372036854775807'>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t long_run[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><S t='9223372036854775805' d='3' r='3'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t malformed_tail[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><S t='9223372036854775805' d='3' r='3'/><S d='?'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t partial_tail[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><S t='5' d='10'/><S t='20' d='2'/><S t='24' d='3' r='1'/>"
        "<S d='?'/></SegmentTimeline>" URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t short_overflow[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><S t='9223372036854775805' d='3' r='1'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    static const uint8_t excess_tail[] = MANIFEST_OPEN
        "<SegmentList><SegmentTimeline><S d='0'/><S d='1'/><S d='1'/><S d='1'/><S d='1'/></SegmentTimeline>"
        URLS_FOUR "</SegmentList>" MANIFEST_CLOSE;
    mpd_dash_plan_workspace direct = output;
    direct.runs = NULL;
    direct.run_capacity = 0;
    mpd_dash_track_plan result;
    CHECK(plan(short_timeline, sizeof short_timeline - 1, &full, &output, &result) == MPD_DASH_INVALID);
    CHECK(plan(zero_duration, sizeof zero_duration - 1, &full, &output, &result) == MPD_DASH_INVALID);
    CHECK(plan(zero_run, sizeof zero_run - 1, &full, &output, &result) == MPD_DASH_INVALID);
    CHECK(plan(long_duration, sizeof long_duration - 1, &full, &output, &result) == MPD_DASH_ITEM_LIMIT);
    CHECK(plan(long_run, sizeof long_run - 1, &full, &output, &result) == MPD_DASH_ITEM_LIMIT);
    CHECK(plan(long_run, sizeof long_run - 1, &full, &direct, &result) == MPD_DASH_ITEM_LIMIT);
    CHECK(plan(malformed_tail, sizeof malformed_tail - 1, &full, &output, &result) == MPD_DASH_UNSUPPORTED_DECLARATION);
    CHECK(plan(malformed_tail, sizeof malformed_tail - 1, &full, &direct, &result) == MPD_DASH_UNSUPPORTED_DECLARATION);
    rows[4].number = INT64_MAX;
    CHECK(plan(partial_tail, sizeof partial_tail - 1, &full, &output, &result) == MPD_DASH_UNSUPPORTED_DECLARATION);
    CHECK(result.segment_count == 0 && result.url_bytes == 0 && rows[0].duration == 0);
    CHECK(plan(partial_tail, sizeof partial_tail - 1, &full, &direct, &result) == MPD_DASH_UNSUPPORTED_DECLARATION);
    CHECK(result.segment_count == 0 && result.url_bytes == 0 && rows[0].time == 5 && rows[0].duration == 10);
    CHECK(rows[1].duration == 0 && rows[4].number == INT64_MAX);
    CHECK(plan(short_overflow, sizeof short_overflow - 1, &full, &output, &result) == MPD_DASH_INVALID);
    CHECK(plan(short_overflow, sizeof short_overflow - 1, &full, &direct, &result) == MPD_DASH_INVALID);
    CHECK(plan(zero_run, sizeof zero_run - 1, &full, &direct, &result) == MPD_DASH_INVALID);
    mpd_dash_plan_options limited = full;
    limited.max_declarations = 4;
    CHECK(plan(excess_tail, sizeof excess_tail - 1, &limited, &output, &result) == MPD_DASH_ITEM_LIMIT);
    CHECK(plan(excess_tail, sizeof excess_tail - 1, &limited, &direct, &result) == MPD_DASH_ITEM_LIMIT);
    return 0;
}

int main(void)
{
    if (constant() != 0 || timeline() != 0 || errors() != 0)
        return 1;
    puts("DASH ordered SegmentList duration, timeline, window, and overflow checks passed");
    return 0;
}
