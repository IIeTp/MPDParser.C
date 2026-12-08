#include <stdio.h>
#include <string.h>

#include "mpdparser.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "DASH ordered list check failed at %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (false)

static mpd_xml_token tokens[256];
static mpd_xml_resolved names[256];
static mpd_xml_name depth[16];
static mpd_xml_binding bindings[24];
static mpd_dash_track tracks[4];
static mpd_dash_plan_segment rows[16];
static uint8_t urls[4096], scratch[5 * 512];

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = 256,
    .nesting = depth, .max_depth = 16, .scope = bindings, .scope_capacity = 24,
    .tracks = tracks, .track_capacity = sizeof tracks / sizeof *tracks,
};

static const uint8_t effective_url[] = "https://CDN.example.test/path/manifest.mpd?token=x%2Fy";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = 16, .max_declarations = 32,
};

static const mpd_dash_plan_workspace output = {
    .segments = rows, .segment_capacity = 16, .urls = urls, .url_capacity = sizeof urls,
    .scratch = scratch, .scratch_capacity = sizeof scratch,
};

typedef struct {
    const char *url;
    int64_t first, last;
} expected_row;

static bool matches(mpd_dash_location resource, int32_t url_bytes, expected_row expected)
{
    if (resource.length != (int32_t)strlen(expected.url) || resource.offset < 0 ||
        resource.length > url_bytes || resource.offset > url_bytes - resource.length ||
        memcmp(urls + resource.offset, expected.url, (size_t)resource.length) != 0)
        return false;
    if (expected.first < 0)
        return resource.flags == 0;
    return resource.flags == MPD_DASH_LOCATION_RANGE &&
        resource.first_byte == expected.first && resource.last_byte == expected.last;
}

static int run(void)
{
    static const uint8_t manifest[] =
        "<MPD><Period><AdaptationSet mimeType='video/mp4'><SegmentList startNumber='7' timescale='1000'"
        " presentationTimeOffset='14'><Initialization sourceURL='INIT.mp4'/>"
        "<SegmentURL media='a.m4s?auth=q&amp;policy=%2Fa#part' mediaRange='10-19'/>"
        "<SegmentURL media='init.MP4' mediaRange='30-39'/>"
        "<SegmentURL media='./a.m4s?auth=q&#38;policy=%2Fa#part' mediaRange='10-19'/>"
        "<SegmentURL media='INIT.mp4'/>"
        "<SegmentURL media='INIT.mp4' mediaRange='30-39'/>"
        "<SegmentURL mediaRange='0-0'/>"
        "<SegmentURL media=''/><SegmentURL/>"
        "</SegmentList><Representation id='v'><BaseURL>stream.mp4</BaseURL></Representation></AdaptationSet>"
        "<AdaptationSet><Representation id='single'><BaseURL>file.mp4</BaseURL></Representation></AdaptationSet>"
        "</Period></MPD>";
    static const expected_row expected[] = {
        {"https://cdn.example.test/path/a.m4s?auth=q&policy=%2Fa#part", 10, 19},
        {"https://cdn.example.test/path/init.MP4", 30, 39},
        {"https://cdn.example.test/path/a.m4s?auth=q&policy=%2Fa#part", 10, 19},
        {"https://cdn.example.test/path/INIT.mp4", -1, -1},
        {"https://cdn.example.test/path/INIT.mp4", 30, 39},
        {"https://cdn.example.test/path/stream.mp4", 0, 0},
        {"https://cdn.example.test/path/stream.mp4", -1, -1},
        {"https://cdn.example.test/path/stream.mp4", -1, -1},
    };
    const int32_t expected_count = sizeof expected / sizeof *expected;
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(manifest, sizeof manifest - 1, 32, &parse, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 2);

    mpd_dash_track_plan plan;
    CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 0, &full, &output, &plan) == 0);
    CHECK(plan.kind == MPD_DASH_ADDRESS_LIST && plan.segment_count == expected_count);
    CHECK(plan.timescale == 1000 && plan.presentation_time_offset == 14);
    CHECK(matches(plan.initialization, plan.url_bytes, (expected_row){"https://cdn.example.test/path/INIT.mp4", -1, -1}));
    for (int32_t index = 0; index < plan.segment_count; ++index) {
        CHECK(rows[index].number == 7 + index && rows[index].time == 0 && rows[index].duration == 0);
        CHECK(matches(rows[index].resource, plan.url_bytes, expected[index]));
    }

    mpd_dash_plan_options slice = full;
    slice.first = 3;
    slice.last = 5;
    mpd_dash_plan_workspace window = output;
    window.segment_capacity = 3;
    memset(rows + 3, 0x5a, sizeof rows[3]);
    CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 0, &slice, &window, &plan) == 0);
    CHECK(plan.segment_count == 3 && rows[3].duration == INT64_C(0x5a5a5a5a5a5a5a5a));
    for (int32_t index = 0; index < plan.segment_count; ++index) {
        CHECK(rows[index].number == 9 + index && matches(rows[index].resource, plan.url_bytes, expected[2 + index]));
    }
    --window.segment_capacity;
    CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 0, &slice, &window, &plan) == MPD_DASH_CAPACITY);
    CHECK(plan.segment_count == 0 && plan.url_bytes == 0);

    slice.max_references = 2;
    CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 0, &slice, &output, &plan) == MPD_DASH_ITEM_LIMIT);
    slice.max_references = 16;
    slice.max_declarations = 7;
    CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 0, &slice, &output, &plan) == MPD_DASH_ITEM_LIMIT);
    slice.max_declarations = 32;
    slice.first = 9;
    slice.last = 10;
    CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 0, &slice, &output, &plan) == 0);
    CHECK(plan.segment_count == 0 && plan.initialization.length > 0);
    CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, 1, &full, &output, &plan) == MPD_DASH_COMPACT_UNSUPPORTED);
    return 0;
}

static int check_inherited_initialization(void)
{
    static const uint8_t manifest[] =
        "<MPD xmlns:xlink='http://www.w3.org/1999/xlink'><Period>"
        "<AdaptationSet><SegmentList><Initialization sourceURL='adapt.mp4' range='5-8'/></SegmentList>"
        "<Representation id='a'><SegmentList duration='3'><SegmentURL media='a.m4s'/></SegmentList></Representation>"
        "<Representation id='b'><SegmentList duration='3'><Initialization sourceURL='own.mp4' range='9-12'/>"
        "<SegmentURL media='b.m4s'/></SegmentList></Representation>"
        "<Representation id='c'><SegmentList duration='3'><Initialization/>"
        "<SegmentURL media='c.m4s'/></SegmentList></Representation></AdaptationSet>"
        "<AdaptationSet><SegmentList xlink:href='urn:mpeg:dash:resolve-to-zero:2013'>"
        "<Initialization sourceURL='skipped.mp4'/></SegmentList>"
        "<Representation id='d'><BaseURL>nested/</BaseURL><SegmentList duration='3'>"
        "<SegmentURL media='d.m4s'/></SegmentList></Representation></AdaptationSet>"
        "<SegmentList><Initialization sourceURL='period.mp4' range='1-4'/></SegmentList>"
        "</Period></MPD>";
    static const expected_row expected[] = {
        {"https://cdn.example.test/path/adapt.mp4", 5, 8},
        {"https://cdn.example.test/path/own.mp4", 9, 12},
        {"", -1, -1},
        {"https://cdn.example.test/path/nested/period.mp4", 1, 4},
    };

    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(manifest, sizeof manifest - 1, 32, &parse, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 4);
    uint32_t hash[8];
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = sizeof hash / sizeof *hash};
    mpd_dash_track_plan plan;
    for (int32_t ordinal = 0; ordinal < snapshot.document.track_count; ++ordinal) {
        CHECK(mpd_dash_plan_ordered_list_snapshot_track_utf8(&snapshot, ordinal, &full, &output, &plan) == 0);
        CHECK(plan.segment_count == 1 && rows[0].duration == 3);
        CHECK(matches(plan.initialization, plan.url_bytes, expected[ordinal]));
        CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, ordinal, &full, &output, &list, &plan) == 0);
        CHECK(plan.segment_count == 1 && matches(plan.initialization, plan.url_bytes, expected[ordinal]));
    }
    return 0;
}

int main(void)
{
    if (run() != 0 || check_inherited_initialization() != 0)
        return 1;

    puts("DASH ordered SegmentList duplicate, range, inheritance, and window checks passed");
    return 0;
}
