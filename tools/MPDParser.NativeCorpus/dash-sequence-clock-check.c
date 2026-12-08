#include "mpd-dash-sequence.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"

#define REQUIRE(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

static typeof(&mpd_dash_read_snapshot_utf8) snapshot_read;
static typeof(&mpd_dash_visit_sequence_snapshot_track_utf8) visit;

enum { bytes_capacity = 32768, parser_records = 2048 };
static uint8_t clean[bytes_capacity], urls[bytes_capacity], scratch[bytes_capacity], url[1024];
static mpd_xml_token tokens[parser_records];
static mpd_xml_resolved names[parser_records];
static mpd_xml_name stack[64];
static mpd_xml_binding scope[parser_records];
static mpd_dash_track tracks[32];
static mpd_dash_timeline_run original[64];
static mpd_dash_compact_run parents[64];
static mpd_dash_template_part public_parts[64], recipe_parts[64];
static const mpd_dash_workspace parse_work = {
    .tokens = tokens, .names = names, .token_capacity = parser_records,
    .nesting = stack, .max_depth = 64, .scope = scope, .scope_capacity = parser_records,
    .tracks = tracks, .track_capacity = 32, .clean = clean, .clean_capacity = sizeof clean
};
static const mpd_dash_plan_workspace plan_work = {
    .urls = urls, .url_capacity = sizeof urls, .scratch = scratch, .scratch_capacity = sizeof scratch,
    .parts = public_parts, .part_capacity = 64, .runs = original, .run_capacity = 64
};
static const mpd_dash_sequence_workspace sequence_work = {
    .parents = {.runs = parents, .run_capacity = 64, .parts = recipe_parts, .part_capacity = 64},
    .url = url, .url_capacity = sizeof url
};
static const uint8_t effective[] = "https://example.test/a/b/manifest.mpd?token=t%2Fx#position";

typedef struct {
    const char *base;
    unsigned subnumber;
    int32_t parts;
} live_check;

static bool live_part(void *context, const mpd_dash_sequence_part *part, const uint8_t *actual, int32_t length)
{
    live_check *check = context;
    char expected[256];
    REQUIRE(part->subnumber == check->subnumber + (unsigned)check->parts);
    const int count = snprintf(expected, sizeof expected, "%spart-%u.m4s", check->base, part->subnumber);
    REQUIRE(count == length && memcmp(expected, actual, (size_t)count) == 0);
    ++check->parts;
    return true;
}

static void check_live_synthetic(void)
{
    static const uint8_t xml[] =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' type='dynamic' availabilityStartTime='2024-01-01T00:00:00Z'"
        " availabilityEndTime='2024-01-01T00:00:10Z' timeShiftBufferDepth='PT1S'>"
        "<BaseURL availabilityTimeOffset='0.1' availabilityTimeComplete='false'>primary/</BaseURL>"
        "<BaseURL availabilityTimeOffset='0.3'>secondary/</BaseURL>"
        "<Period start='PT3S'><BaseURL availabilityTimeOffset='0.03'>p/</BaseURL><AdaptationSet>"
        "<SegmentTemplate media='part-$SubNumber$.m4s' presentationTimeOffset='10' timescale='10'"
        " availabilityTimeOffset='0.02' timeShiftBufferDepth='PT2S'>"
        "<SegmentTimeline><S t='10' d='8' k='4'/></SegmentTimeline></SegmentTemplate>"
        "<Representation id='one' bandwidth='1'><SegmentTemplate availabilityTimeOffset='0.04'/></Representation>"
        "</AdaptationSet></Period></MPD>";
    mpd_dash_snapshot snap;
    REQUIRE(snapshot_read(xml, sizeof xml - 1, 8192, &parse_work, NULL, &snap) == 0);
    const int64_t epoch = INT64_C(638396640000000000);
    mpd_dash_sequence_options options = {
        .plan = {.effective_url = effective, .effective_url_length = sizeof effective - 1,
            .max_references = 8192, .max_declarations = 8192},
        .max_parts = 4
    };
    const mpd_dash_sequence_callbacks live_callbacks = {.part = live_part};
    mpd_dash_sequence_plan result;
    static const char *bases[] = {"https://example.test/a/b/primary/p/", "https://example.test/a/b/secondary/p/"};
    const struct { int32_t alt, since_epoch, subnumber, parts; } cases[] = {
        {0, 30299999, 1, 0}, // 3.2s - (0.10s + 0.03s + 0.04s) - 100ns.
        {0, 30300000, 1, 1},
        {1, 28299999, 1, 0}, // Same template, different selected MPD BaseURL ATO.
        {1, 28300000, 1, 1},
        {0, 54000000, 1, 4}, // First part expires at 3.2s + 0.2s + 2s, inclusive.
        {0, 54000001, 2, 3},
        {1, 100000001, 1, 0}
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        live_check check = {.base = bases[cases[i].alt], .subnumber = (unsigned)cases[i].subnumber};
        options.plan.alternative = cases[i].alt;
        options.plan.now_utc_ticks = epoch + cases[i].since_epoch;
        int32_t status = visit(&snap, 0, &options, &plan_work, &sequence_work, &live_callbacks, &check, &result);
        if (status || result.parts != cases[i].parts)
            fprintf(stderr, "offset case %zu status %d parts %d (expected %d)\n", i, status, result.parts, cases[i].parts);
        REQUIRE(status == 0 && result.parts == cases[i].parts && result.parts == check.parts);
        const uint32_t flags = MPD_DASH_SEQUENCE_CLOCK_FILTERED |
            (cases[i].alt == 0 ? MPD_DASH_SEQUENCE_MAY_BE_INCOMPLETE : 0);
        REQUIRE(result.flags == flags);
    }

    static const uint8_t thirds[] =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' type='dynamic' availabilityStartTime='2024-01-01T00:00:00Z'>"
        "<Period start='PT0S'><AdaptationSet>"
        "<SegmentTemplate media='part-$SubNumber$.m4s' timescale='3' availabilityTimeComplete='false'>"
        "<SegmentTimeline><S t='0' d='3' k='3'/></SegmentTimeline></SegmentTemplate>"
        "<Representation id='one' bandwidth='1'/></AdaptationSet></Period></MPD>";
    REQUIRE(snapshot_read(thirds, sizeof thirds - 1, 8192, &parse_work, NULL, &snap) == 0);
    options.plan.alternative = 0;
    options.plan.now_utc_ticks = epoch + 3333333;
    live_check check = {.base = "https://example.test/a/b/", .subnumber = 1};
    REQUIRE(visit(&snap, 0, &options, &plan_work, &sequence_work, &live_callbacks, &check, &result) == 0);
    REQUIRE(result.parts == 0 && result.flags == MPD_DASH_SEQUENCE_CLOCK_FILTERED);
    ++options.plan.now_utc_ticks;
    REQUIRE(visit(&snap, 0, &options, &plan_work, &sequence_work, &live_callbacks, &check, &result) == 0);
    REQUIRE(result.parts == 1 && result.flags == MPD_DASH_SEQUENCE_CLOCK_FILTERED && check.parts == 1);

    static const uint8_t unknown[] =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' type='dynamic'>"
        "<Period start='PT0S'><AdaptationSet><SegmentTemplate media='part-$SubNumber$.m4s'>"
        "<SegmentTimeline><S t='0' d='3' k='3'/></SegmentTimeline></SegmentTemplate>"
        "<Representation id='one' bandwidth='1'/></AdaptationSet></Period></MPD>";
    REQUIRE(snapshot_read(unknown, sizeof unknown - 1, 8192, &parse_work, NULL, &snap) == 0);
    REQUIRE(visit(&snap, 0, &options, &plan_work, &sequence_work, &live_callbacks, &check, &result) ==
        MPD_DASH_UNSUPPORTED_DECLARATION);
    REQUIRE(check.parts == 1);
    puts("ATO sum/inheritance and alternative, ATC flag, local depth, rational boundary and missing anchor passed");
}

static void check_clock_overrides(void)
{
    const int64_t epoch = INT64_C(638396640000000000);
    static const char *template =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' type='dynamic' availabilityStartTime='2024-01-01T00:00:00Z'"
        " timeShiftBufferDepth='PT5S'>%s<Period start='PT0S'><AdaptationSet>"
        "<SegmentTemplate media='part-$SubNumber$.m4s' %s>"
        "<SegmentTimeline><S t='0' d='2' k='2'/></SegmentTimeline></SegmentTemplate>"
        "<Representation id='one' bandwidth='1'/></AdaptationSet></Period></MPD>";
    static const char *base =
        "<BaseURL availabilityTimeOffset='1' availabilityTimeComplete='false' timeShiftBufferDepth='PT1S'>cdn/</BaseURL>";
    static const char *leap =
        "<LeapSecondInformation availabilityStartLeapOffset='0' nextAvailabilityStartLeapOffset='1'"
        " nextLeapChangeTime='2024-01-01T00:00:01Z'/>";
    const struct {
        const char *top, *segment, *base;
        int32_t now, status, first, parts;
    } cases[] = {
        {base, "availabilityTimeComplete='true'", "https://example.test/a/b/cdn/", 5000000, 0, 1, 1},
        {base, "availabilityTimeComplete='true'", "https://example.test/a/b/cdn/", 30000000, 0, 1, 2},
        {base, "availabilityTimeComplete='true'", "https://example.test/a/b/cdn/", 30000001, 0, 2, 1},
        {leap, "", "https://example.test/a/b/", 9999999, 0, 1, 0},
        {leap, "", "https://example.test/a/b/", 10000000, 0, 1, 2},
        {"", "availabilityTimeOffset='100e-9'", "https://example.test/a/b/", 9999999, 0, 1, 1},
        {"", "availabilityTimeOffset='10e-9'", "https://example.test/a/b/", 10000000,
            MPD_DASH_UNSUPPORTED_DECLARATION, 1, 0},
        {"", "availabilityTimeOffset='INF'", "https://example.test/a/b/", 0, 0, 1, 2},
        {"", "availabilityTimeOffset='-INF'", "https://example.test/a/b/", 20000000, 0, 1, 0}
    };
    const mpd_dash_sequence_callbacks live_callbacks = {.part = live_part};
    mpd_dash_sequence_options options = {
        .plan = {.effective_url = effective, .effective_url_length = sizeof effective - 1,
            .max_references = 8192, .max_declarations = 8192},
        .max_parts = 2
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        uint8_t xml[2048];
        int32_t length = snprintf((char *)xml, sizeof xml, template, cases[i].top, cases[i].segment);
        REQUIRE(length > 0 && length < (int32_t)sizeof xml);
        mpd_dash_snapshot snap;
        REQUIRE(snapshot_read(xml, length, 8192, &parse_work, NULL, &snap) == 0);
        options.plan.now_utc_ticks = epoch + cases[i].now;
        live_check check = {.base = cases[i].base, .subnumber = (unsigned)cases[i].first};
        mpd_dash_sequence_plan result = {.parts = 77};
        int32_t status = visit(&snap, 0, &options, &plan_work, &sequence_work, &live_callbacks, &check, &result);
        if (status != cases[i].status || (status == 0 && result.parts != cases[i].parts))
            fprintf(stderr, "clock override %zu status %d parts %d (expected %d, %d)\n",
                i, status, result.parts, cases[i].status, cases[i].parts);
        REQUIRE(status == cases[i].status && check.parts == cases[i].parts);
        if (status == 0) {
            REQUIRE(result.parts == cases[i].parts && result.flags == MPD_DASH_SEQUENCE_CLOCK_FILTERED);
        } else {
            REQUIRE(result.parts == 77);
        }
    }
    puts("BaseURL depth, template ATC precedence, leap offset equality, ATO precision and infinities passed");
}

int test_main(int argc, test_path_char **argv)
{
    REQUIRE(argc == 2);
    test_library library = test_library_open(argv[1]);
    REQUIRE(library != NULL);
    snapshot_read = (typeof(snapshot_read))test_library_symbol(library, "mpd_dash_read_snapshot_utf8");
    visit = (typeof(visit))test_library_symbol(library, "mpd_dash_visit_sequence_snapshot_track_utf8");
    REQUIRE(snapshot_read && visit);
    check_live_synthetic();
    check_clock_overrides();
    return 0;
}
