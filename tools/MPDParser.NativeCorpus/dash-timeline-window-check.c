#include "mpd-dash-recipe.h"
#include "mpd-dash-stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { timeline_rows = 32768, window_size = 7, full_capacity = timeline_rows + 2 };

#ifdef DASH_BATCH_COUNT_DIAGNOSTIC
void mpd_dash_reset_timeline_probe(void);
int32_t mpd_dash_timeline_probe(bool rows);
#endif

static void check(bool passed, const char *description)
{
    if (!passed) {
        fprintf(stderr, "DASH timeline window: %s\n", description);
        exit(EXIT_FAILURE);
    }
}

static bool same_segment(const mpd_dash_plan_segment *left, const uint8_t *left_urls,
    const mpd_dash_plan_segment *right, const uint8_t *right_urls)
{
    return left->number == right->number && left->time == right->time && left->duration == right->duration &&
        left->resource.length == right->resource.length &&
        memcmp(left_urls + left->resource.offset, right_urls + right->resource.offset, (size_t)left->resource.length) == 0;
}

static void check_batch(void)
{
    uint8_t xml[] =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' type='dynamic' mediaPresentationDuration='PT30S' "
        "availabilityStartTime='1970-01-01T00:00:00Z' timeShiftBufferDepth='PT4S'>"
        "<Period><AdaptationSet>"
        "<SupplementalProperty schemeIdUri='http://dashif.org/guidelines/last-segment-number' value='3'/>"
        "<SegmentTemplate media='p-$RepresentationID$-$Number$-$Time$.m4s'><SegmentTimeline>"
        "<S t='2' d='2' r='-1'/><S t='6' d='3'/><S t='9' d='3'/><S d='4'/>"
        "</SegmentTimeline></SegmentTemplate>"
        "<Representation id='a'/><Representation id='b'/><Representation id='c'/>"
        "<Representation id='d'><SegmentTemplate timescale='2' presentationTimeOffset='2' "
        "availabilityTimeOffset='1.5'/></Representation></AdaptationSet></Period></MPD>";
    mpd_xml_token tokens[160];
    mpd_xml_resolved names[160];
    mpd_xml_binding scope[32];
    mpd_xml_name depth[16];
    mpd_dash_track tracks[4];
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 160, .scope = scope, .scope_capacity = 32,
        .nesting = depth, .max_depth = 16, .tracks = tracks, .track_capacity = 4
    };
    mpd_dash_snapshot snapshot;
    check(mpd_dash_read_snapshot_utf8(xml, sizeof xml - 1, 16, &parse, NULL, &snapshot) == 0 &&
        snapshot.document.track_count == 4, "shared batch fixture parsed");

    uint8_t scratch[2560], urls[5][512];
    mpd_dash_template_part parts[16], recipe_parts[16], reused_parts[16];
    mpd_dash_timeline_run selected[2], dense[4];
    mpd_dash_plan_segment output[5][3];
    mpd_dash_plan_workspace work[5];
    const uint8_t base[] = "https://example.test/manifest.mpd";
    mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1,
        .max_references = 3, .max_declarations = 4
    };
    int32_t ends[3];
    mpd_dash_compact_run compact_runs[3], recipe_runs[3];
    const mpd_dash_compact_workspace compact_work = {ends, 3, compact_runs, 3};
    const mpd_dash_recipe_workspace recipe_work = {recipe_runs, 3, recipe_parts, 16};
    const mpd_dash_recipe_workspace reused_work = {.parts = reused_parts, .part_capacity = 16};
    mpd_dash_compact_plan compact;
    mpd_dash_recipe_plan recipe, reused_recipe;
    mpd_dash_track_plan expanded, different;
    bool reused;

    for (int i = 0; i < 5; ++i) {
        work[i] = (mpd_dash_plan_workspace){
            .segments = output[i], .segment_capacity = 3,
            .urls = urls[i], .url_capacity = sizeof urls[i], .scratch = scratch, .scratch_capacity = sizeof scratch,
            .parts = parts, .part_capacity = 16
        };
    }

    mpd_dash_track_plan_request requests[] = {
        {.ordinal = 0, .mode = MPD_DASH_PLAN_EXPANDED, .options = &options, .workspace = work,
            .expanded_result = &expanded},
        {.ordinal = 1, .mode = MPD_DASH_PLAN_COMPACT, .options = &options, .workspace = work + 1,
            .compact = &compact_work, .compact_result = &compact},
        {.ordinal = 2, .mode = MPD_DASH_PLAN_RECIPE, .options = &options, .workspace = work + 2,
            .recipe = &recipe_work, .recipe_result = &recipe},
        {.ordinal = 0, .mode = MPD_DASH_PLAN_RECIPE, .options = &options, .workspace = work + 3,
            .recipe = &reused_work, .previous_runs = recipe_runs, .previous_run_count = 2,
            .reused_runs = &reused, .recipe_result = &reused_recipe},
        {.ordinal = 3, .mode = MPD_DASH_PLAN_EXPANDED, .options = &options, .workspace = work + 4,
            .expanded_result = &different}
    };

    for (int clocked = 0; clocked <= 1; ++clocked) {
        options.now_utc_ticks = clocked ? INT64_C(621355968090000000) : 0;
        int32_t completed;
#ifdef DASH_BATCH_COUNT_DIAGNOSTIC
        mpd_dash_reset_timeline_probe();
#endif
        check(mpd_dash_plan_snapshot_tracks_utf8(&snapshot, requests, 5, selected, 2, &completed) == 0 &&
            completed == 5 && reused && recipe.run_count == 2 && reused_recipe.run_count == 2,
            "batch shares adjacent timelines and existing recipe run storage");
#ifdef DASH_BATCH_COUNT_DIAGNOSTIC
        check(mpd_dash_timeline_probe(false) == 2 && mpd_dash_timeline_probe(true) == 8,
            "five requests scan the two timing keys and four declarations each");
#endif

        memset(selected, 0xFF, sizeof selected);
        const mpd_dash_recipe_workspace replay_work = {.runs = recipe_runs, .run_capacity = 3,
            .parts = reused_parts, .part_capacity = 16};
        for (int i = 0; i < 5; ++i) {
            uint8_t expected_urls[512], url[128];
            mpd_dash_plan_segment reference[3];
            mpd_dash_plan_workspace explicit_workspace = work[i];
            explicit_workspace.segments = reference;
            explicit_workspace.urls = expected_urls;
            explicit_workspace.runs = explicit_workspace.source_runs = dense;
            explicit_workspace.run_capacity = 4;
            mpd_dash_track_plan expected;
            check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, requests[i].ordinal, &options,
                &explicit_workspace, NULL, &expected) == 0, "explicit reference arrays remain supported");
            const mpd_dash_track_plan *got[] = {
                &expanded, &compact.track, &recipe.track, &reused_recipe.track, &different
            };
            check(got[i]->segment_count == expected.segment_count && got[i]->timescale == expected.timescale &&
                got[i]->presentation_time_offset == expected.presentation_time_offset,
                "batch respects exact timing and live window per track");
            for (int32_t ordinal = 0; ordinal < expected.segment_count; ++ordinal) {
                mpd_dash_plan_segment row;
                const uint8_t *actual_urls = urls[i];
                if (i == 1) {
                    check(mpd_dash_compact_segment(&compact, &compact_work, ordinal, &row) == 0, "read compact output");
                } else if (i == 2 || i == 3) {
                    check(mpd_dash_recipe_segment_utf8(i == 2 ? &recipe : &reused_recipe,
                        i == 2 ? &recipe_work : &replay_work, actual_urls, ordinal, url, sizeof url, &row) > 0,
                        "read recipe output independently of shared scratch");
                    actual_urls = url;
                } else {
                    row = output[i][ordinal];
                }
                check(same_segment(&row, actual_urls, reference + ordinal, expected_urls),
                    "batch preserves URLs, order and timing across all plan kinds");
            }
        }
    }

    options.now_utc_ticks = 0;
    int32_t completed;
    check(mpd_dash_plan_snapshot_tracks_utf8(&snapshot, NULL, 0, NULL, 0, &completed) == 0 && completed == 0,
        "an empty request has no outputs");
    check(mpd_dash_plan_snapshot_tracks_utf8(&snapshot, requests, 5, selected, 1, &completed) ==
        MPD_DASH_CAPACITY && completed == 0, "one short selected run slot fails before output");
    work[1].source_runs = dense;
    work[1].runs = dense;
    work[1].run_capacity = 3;
    check(mpd_dash_plan_snapshot_tracks_utf8(&snapshot, requests, 5, selected, 2, &completed) ==
        MPD_DASH_CAPACITY && completed == 1, "an explicit short raw array still fails at its request");
    check(mpd_dash_plan_snapshot_tracks_utf8(&snapshot, requests, 1, selected, 2, NULL) == MPD_DASH_INVALID,
        "the completed count is required");

    uint8_t *last = (uint8_t *)strstr((const char *)xml, "d='4'");
    last[3] = 'x';
    check(mpd_dash_read_snapshot_utf8(xml, sizeof xml - 1, 16, &parse, NULL, &snapshot) == 0,
        "bad tail retains valid XML");
    options.max_declarations = 1;
    check(mpd_dash_plan_snapshot_tracks_utf8(&snapshot, requests, 1, NULL, 0, &completed) ==
        MPD_DASH_UNSUPPORTED_DECLARATION && completed == 0,
        "an invalid unselected tail wins over both limits on the full static route");
}

typedef struct {
    const mpd_dash_plan_segment *reference;
    const uint8_t *urls;
    int32_t count, stop_after;
} template_visit;

static bool compare_template_row(void *context, int32_t position, const mpd_dash_plan_segment *row,
    const uint8_t *url, int32_t length)
{
    template_visit *visit = context;
    check(position == visit->count && position < visit->stop_after, "visitor order and stop are exact");
    check(url && length == row->resource.length &&
        same_segment(row, url, visit->reference + position, visit->urls), "callback URL and timing match");
    return ++visit->count < visit->stop_after;
}

static int32_t read_template_source(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    const mpd_dash_document *document = context;
    if (offset < 0 || offset >= document->source_length || capacity <= 0 ||
        capacity > document->source_length - offset)
        return -1;
    const int32_t bytes = capacity > 97 ? 97 : capacity;
    memcpy(output, document->source + offset, (size_t)bytes);
    return bytes;
}

static void check_window(const mpd_dash_snapshot *snapshot, mpd_dash_plan_options options,
    mpd_dash_plan_workspace small, bool empty)
{
    static mpd_dash_timeline_run full_runs[full_capacity];
    uint8_t full_urls[1024], compact_urls[1024], recipe_urls[1024];
    mpd_dash_plan_segment full_segments[window_size];
    mpd_dash_plan_workspace full = small;
    full.urls = full_urls;
    full.url_capacity = sizeof full_urls;
    full.segments = full_segments;
    // Both names point at the same arena in the existing dense array path.
    full.source_runs = full.runs = full_runs;
    full.run_capacity = full_capacity;
    mpd_dash_track_plan reference, selected;
    check(mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, 0, &options, &full, NULL, &reference) == 0,
        "dense reference succeeded");
    if (empty) {
        small.runs = NULL;
        small.run_capacity = 0;
    }
    check(mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, 0, &options, &small, NULL, &selected) == 0 &&
        selected.segment_count == reference.segment_count && selected.segment_count == (empty ? 0 : window_size),
        "explicit window needs only space for its selected runs");

    mpd_dash_plan_workspace streamed = small;
    streamed.segments = NULL;
    streamed.segment_capacity = 0;
    streamed.runs = NULL;
    streamed.run_capacity = 0;
    uint8_t output_url[128];
    mpd_dash_track_plan visited;
    template_visit visit = {.reference = full_segments, .urls = full_urls, .stop_after = reference.segment_count};
    check(mpd_dash_visit_template_snapshot_track_utf8(snapshot, 0, &options, &streamed, output_url,
        sizeof output_url, compare_template_row, &visit, &visited) == reference.segment_count &&
        visit.count == reference.segment_count && visited.segment_count == reference.segment_count &&
        visited.timescale == reference.timescale && visited.presentation_time_offset == reference.presentation_time_offset,
        "visitor needs neither run nor segment storage");
    mpd_dash_document document = snapshot->document;
    const mpd_dash_source source = {.read_at = read_template_source, .context = &document,
        .length = document.source_length};
    uint8_t chunk[MPD_DASH_STREAM_MIN_INPUT], projected[768];
    mpd_dash_stream_list_run span;
    const mpd_dash_stream_workspace stream = {.input = chunk, .input_capacity = sizeof chunk,
        .xml = projected, .xml_capacity = sizeof projected, .runs = &span, .run_capacity = 1};
    mpd_xml_token tokens[48];
    mpd_xml_resolved names[48];
    mpd_xml_binding scope[32];
    mpd_xml_name depth[16];
    mpd_dash_track track;
    const mpd_dash_workspace parse = {.tokens = tokens, .names = names, .token_capacity = 48,
        .scope = scope, .scope_capacity = 32, .nesting = depth, .max_depth = 16,
        .tracks = &track, .track_capacity = 1};
    visit.count = 0;
    check(mpd_dash_visit_source_template_track_utf8(&source, 32, &stream, &parse, 0, &options, &streamed, output_url,
        sizeof output_url, compare_template_row, &visit, &visited) == reference.segment_count &&
        visit.count == reference.segment_count && visited.segment_count == reference.segment_count &&
        visited.timescale == reference.timescale && visited.presentation_time_offset == reference.presentation_time_offset,
        "seekable visitor does not retain XML timeline rows");
    if (!empty) {
        visit.count = 0;
        visit.stop_after = 2;
        check(mpd_dash_visit_template_snapshot_track_utf8(snapshot, 0, &options, &streamed, output_url,
            sizeof output_url, compare_template_row, &visit, &visited) == 2 &&
            visit.count == 2 && visited.segment_count == reference.segment_count, "visitor stops within a run");
        visit.count = 0;
        check(mpd_dash_visit_template_snapshot_track_utf8(snapshot, 0, &options, &streamed, output_url, 1,
            compare_template_row, &visit, &visited) == MPD_DASH_CAPACITY && visit.count == 0,
            "visitor enforces the reusable URL capacity");
    }

    int32_t ends[window_size];
    mpd_dash_compact_run compact_runs[window_size], recipe_runs[window_size];
    mpd_dash_template_part recipe_parts[16];
    const mpd_dash_compact_workspace compact_work = {ends, window_size, compact_runs, window_size};
    const mpd_dash_recipe_workspace recipe_work = {recipe_runs, window_size, recipe_parts, 16};
    mpd_dash_plan_workspace packed = small;
    packed.segments = NULL;
    packed.segment_capacity = 0;
    packed.urls = compact_urls;
    packed.url_capacity = sizeof compact_urls;
    mpd_dash_compact_plan compact;
    check(mpd_dash_plan_compact_snapshot_track_utf8(snapshot, 0, &options, &packed, &compact_work, &compact) == 0 &&
        compact.track.segment_count == selected.segment_count, "compact selection succeeds");
    packed.urls = recipe_urls;
    packed.url_capacity = sizeof recipe_urls;
    mpd_dash_recipe_plan recipe;
    check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(snapshot, 0, &options, &packed, &recipe_work, NULL, 0, NULL, &recipe) == 0 &&
        recipe.track.segment_count == selected.segment_count, "recipe selection succeeds");

    for (int32_t i = 0; i < selected.segment_count; ++i) {
        uint8_t url[128];
        mpd_dash_plan_segment from_compact, from_recipe;
        const mpd_dash_plan_segment *expected = full_segments + i;
        check(expected->number == (options.now_utc_ticks ? timeline_rows - window_size + 4 : options.first) + (int64_t)i &&
            same_segment(small.segments + i, small.urls, expected, full_urls), "expanded segment matches dense planning");
        check(mpd_dash_compact_segment(&compact, &compact_work, i, &from_compact) == 0 &&
            same_segment(&from_compact, compact_urls, expected, full_urls), "compact segment matches dense planning");
        check(mpd_dash_recipe_segment_utf8(&recipe, &recipe_work, recipe_urls, i, url, sizeof url, &from_recipe) > 0 &&
            same_segment(&from_recipe, url, expected, full_urls), "recipe replay matches dense planning");
    }
}

int main(void)
{
    check_batch();
    const mpd_dash_timeline_run fill[] = {{10, 4, 3}, {30, 2, 1}};
    const int64_t expected_times[] = {10, 14, 18, 30}, expected_durations[] = {4, 4, 4, 2};
    int64_t times[4], durations[4];
    check(mpd_fill_dash_timeline(fill, 2, times, NULL, 4) == 4 &&
        !memcmp(times, expected_times, sizeof times), "time-only fill uses the shared entry point");
    check(mpd_fill_dash_timeline(fill, 2, times, durations, 4) == 4 &&
        !memcmp(times, expected_times, sizeof times) &&
        !memcmp(durations, expected_durations, sizeof durations), "fill returns both times and durations");
    check(mpd_fill_dash_timeline(fill, 2, times, NULL, 3) == MPD_DASH_CAPACITY,
        "time-only fill rejects a short destination");

    static uint8_t xml[(timeline_rows + 8) * 16];
    const char opening[] = "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' mediaPresentationDuration='PT30H' type='dynamic' "
        "availabilityStartTime='1970-01-01T00:00:00Z' timeShiftBufferDepth='PT16S'><Period><AdaptationSet>"
        "<SegmentTemplate media='s-$Number$-$Time$.m4s'><SegmentTimeline><S t='10' d='2' r='-1'/>";
    const char closing[] = "<S d='5' r='-1'/></SegmentTimeline></SegmentTemplate><Representation id='v'/>"
        "</AdaptationSet></Period></MPD>";
    memcpy(xml, opening, sizeof opening - 1);
    size_t written = sizeof opening - 1;
    for (int32_t i = 0; i < timeline_rows; ++i) {
        const char *row = i == 0 ? "<S t='16' d='3'/>" : (i % 2 == 0 ? "<S d='2'/>" : "<S d='3'/>");
        const size_t length = strlen(row);
        memcpy(xml + written, row, length);
        written += length;
    }
    const size_t final_duration = written + sizeof "<S d='" - 1;
    memcpy(xml + written, closing, sizeof closing - 1);
    written += sizeof closing - 1;

    static mpd_xml_token tokens[2 * timeline_rows + 64];
    static mpd_xml_resolved names[sizeof tokens / sizeof *tokens];
    mpd_xml_binding scope[32];
    mpd_xml_name depth[16];
    mpd_dash_track track;
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = (int32_t)(sizeof tokens / sizeof *tokens),
        .scope = scope, .scope_capacity = 32, .nesting = depth, .max_depth = 16, .tracks = &track, .track_capacity = 1
    };
    mpd_dash_snapshot snapshot;
    check(mpd_dash_read_snapshot_utf8(xml, (int32_t)written, 32, &parse, NULL, &snapshot) == 0,
        "large fixture parsed");

    uint8_t scratch[2560], urls[1024];
    mpd_dash_template_part parts[16];
    mpd_dash_timeline_run window_runs[window_size];
    mpd_dash_plan_segment segments[window_size];
    const mpd_dash_plan_workspace work = {
        .urls = urls, .url_capacity = sizeof urls, .scratch = scratch, .scratch_capacity = sizeof scratch,
        .parts = parts, .part_capacity = 16, .runs = window_runs, .run_capacity = window_size,
        .segments = segments, .segment_capacity = window_size
    };
    const uint8_t base[] = "https://example.test/manifest.mpd";
    mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1,
        .first = 2, .last = 2 + window_size - 1, .max_references = window_size, .max_declarations = full_capacity
    };
    check_window(&snapshot, options, work, false);
    options.first = timeline_rows - window_size;
    options.last = options.first + window_size - 1;
    check_window(&snapshot, options, work, false);
    options.first = timeline_rows + 2;
    options.last = options.first + window_size - 1;
    check_window(&snapshot, options, work, false);
    options.first = 1000000;
    options.last = options.first + window_size - 1;
    check_window(&snapshot, options, work, true);

    const int64_t epoch = INT64_C(621355968000000000);
    const int64_t latest = epoch + INT64_C(81937) * INT64_C(10000000);
    options.first = options.last = 0;
    options.now_utc_ticks = latest;
    check_window(&snapshot, options, work, false);
    options.now_utc_ticks = epoch;
    check_window(&snapshot, options, work, true);

    mpd_dash_plan_workspace raw_short = work;
    raw_short.source_runs = raw_short.runs;
    mpd_dash_track_plan unused;
    options.now_utc_ticks = latest;
    check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &raw_short, NULL, &unused) == MPD_DASH_CAPACITY,
        "an explicitly supplied raw run buffer still needs space for all declarations");
    options.now_utc_ticks = 0;
    options.first = 2;
    options.last = 2 + window_size - 1;
    options.max_references = window_size - 1;
    check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &unused) == MPD_DASH_ITEM_LIMIT,
        "reference limit enforced before using selected runs");
    options.max_references = window_size;
    mpd_dash_plan_workspace short_work = work;
    short_work.run_capacity = 1;
    check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &short_work, NULL, &unused) == MPD_DASH_CAPACITY,
        "too few selected run slots are detected");
    options.max_declarations = 16;
    check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &unused) == MPD_DASH_ITEM_LIMIT,
        "full declaration limit enforced after clipping");
    xml[final_duration] = 'x';
    check(mpd_dash_read_snapshot_utf8(xml, (int32_t)written, 32, &parse, NULL, &snapshot) == 0,
        "invalid timing still has well-formed XML");
    check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &unused) == MPD_DASH_UNSUPPORTED_DECLARATION,
        "invalid unselected timing wins over the declaration limit");
    options.first = options.last = 0;
    options.now_utc_ticks = latest;
    check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &unused) == MPD_DASH_UNSUPPORTED_DECLARATION,
        "clocked selection still validates malformed future rows before declaration errors");

    puts("DASH timeline window parity passed");
    return EXIT_SUCCESS;
}
