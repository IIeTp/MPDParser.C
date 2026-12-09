#include "mpd-dash-recipe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    timeline_rows = 256,
    max_inherited_tracks = 129,
    max_padding = 8192,
    url_capacity = 4 * max_padding + 256,
    xml_capacity = 128 * 1024
};

static void check(bool passed, const char *description)
{
    if (!passed) {
        fprintf(stderr, "DASH recipe: %s\n", description);
        exit(EXIT_FAILURE);
    }
}

static void append(char *xml, size_t *written, const char *text)
{
    size_t length = strlen(text);
    check(length < xml_capacity - *written, "fixture fits its buffer");
    memcpy(xml + *written, text, length);
    *written += length;
}

static void append_timeline(char *xml, size_t *written, int32_t changed, const char *padding)
{
    const int32_t length = snprintf(xml + *written, xml_capacity - *written,
        "<SegmentTemplate startNumber='22999' initialization='init/$RepresentationID$.mp4?token=%s&amp;scope=init' "
        "media='%s/$RepresentationID$/$Number%%08X$-$Time$.m4s?token=%s%%2Fb&amp;tail=%%2c#fragment'><SegmentTimeline>",
        padding, padding, padding);
    check(length > 0 && (size_t)length < xml_capacity - *written, "template fits the fixture");
    *written += (size_t)length;
    for (int32_t i = 0; i < timeline_rows; ++i)
        append(xml, written, i == changed ? "<S d='9'/>" : i % 2 == 0 ? "<S d='2'/>" : "<S d='3'/>");
    append(xml, written, "</SegmentTimeline></SegmentTemplate>");
}

static void append_track(char *xml, size_t *written, int32_t track)
{
    char representation[48];
    const int32_t length = snprintf(representation, sizeof representation, "<Representation id='r%d'/>", (int)track);
    check(length > 0 && length < (int32_t)sizeof representation, "representation fits the fixture");
    append(xml, written, representation);
}

static void compare_replay(const mpd_dash_recipe_plan *left, const mpd_dash_recipe_workspace *left_recipe,
    const uint8_t *left_urls, const mpd_dash_recipe_plan *right,
    const mpd_dash_recipe_workspace *right_recipe, const uint8_t *right_urls, int32_t track, const char *padding)
{
    static uint8_t a[url_capacity], b[url_capacity];
    static char expected[url_capacity];
    check(left->run_count == right->run_count && left->track.segment_count == right->track.segment_count,
        "same timing runs and segments as independent planning");
    check(left->max_url_bytes > 0 && left->max_url_bytes <= url_capacity, "URL bound fits the replay buffer");
    const int32_t expected_length = snprintf(expected, sizeof expected,
        "https://example.test/%s/%s/r%d/000059D7-0.m4s?token=%s%%2Fb&tail=%%2c#fragment", padding, padding,
        (int)track, padding);
    check(expected_length > 0 && expected_length < (int32_t)sizeof expected, "expected signed URL fits the fixture");
    for (int32_t i = 0; i < right->track.segment_count; ++i) {
        mpd_dash_plan_segment first, second;
        int32_t a_length = mpd_dash_recipe_segment_utf8(left, left_recipe, left_urls, i, a, left->max_url_bytes, &first);
        int32_t b_length = mpd_dash_recipe_segment_utf8(right, right_recipe, right_urls, i, b, sizeof b, &second);
        check(a_length > 0 && a_length == b_length && memcmp(a, b, (size_t)a_length) == 0 &&
            first.number == second.number && first.time == second.time && first.duration == second.duration,
            "same URLs, numbers and timing as independent planning");
        if (i == 0) {
            check(a_length == expected_length && memcmp(a, expected, (size_t)a_length) == 0,
                "signed suffix and resolved path are complete");
            check(mpd_dash_recipe_segment_utf8(left, left_recipe, left_urls, i, NULL, 0, NULL) == a_length,
                "measure-only replay reports the full URL length");
            a[a_length - 1] = 0x7f;
            check(mpd_dash_recipe_segment_utf8(left, left_recipe, left_urls, i, a, a_length - 1, NULL) ==
                MPD_DASH_CAPACITY && a[a_length - 1] == 0x7f, "short replay buffer fails without overwriting its guard");
        }
    }
}

static void run_matrix_case(int32_t inherited_tracks, int32_t padding_length)
{
    const int32_t track_count = inherited_tracks + 2;
    static char xml[xml_capacity], padding[max_padding + 1];
    memset(padding, 'q', (size_t)padding_length);
    padding[padding_length] = '\0';
    size_t size = 0;
    append(xml, &size, "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011'><Period><AdaptationSet>");
    append_timeline(xml, &size, -1, padding);
    for (int32_t track = 0; track < inherited_tracks; ++track)
        append_track(xml, &size, track);
    append(xml, &size, "</AdaptationSet><AdaptationSet>");
    append_timeline(xml, &size, 0, padding);
    append_track(xml, &size, inherited_tracks);
    append(xml, &size, "</AdaptationSet><AdaptationSet>");
    append_timeline(xml, &size, timeline_rows - 1, padding);
    append_track(xml, &size, inherited_tracks + 1);
    append(xml, &size, "</AdaptationSet></Period></MPD>");

    mpd_xml_token tokens[6 * timeline_rows + 2 * max_inherited_tracks + 64];
    mpd_xml_resolved names[sizeof tokens / sizeof *tokens];
    mpd_xml_binding scope[32];
    mpd_xml_name depth[16];
    mpd_dash_track tracks[max_inherited_tracks + 2];
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = (int32_t)(sizeof tokens / sizeof *tokens),
        .scope = scope, .scope_capacity = 32, .nesting = depth, .max_depth = 16,
        .tracks = tracks, .track_capacity = track_count
    };
    mpd_dash_snapshot snapshot;
    check(mpd_dash_read_snapshot_utf8((const uint8_t *)xml, (int32_t)size, 1024, &parse, NULL, &snapshot) == 0 &&
        snapshot.document.track_count == track_count, "fixture parsed with all tracks");

    static uint8_t scratch[5 * url_capacity], source_urls[2 * url_capacity];
    static uint8_t expected_urls[2 * url_capacity], reused_urls[2 * url_capacity];
    mpd_dash_template_part parts[16], source_parts[16], expected_parts[16], reused_parts[16];
    mpd_dash_timeline_run work_runs[timeline_rows];
    mpd_dash_compact_run source_runs[timeline_rows], expected_runs[timeline_rows], reused_runs[timeline_rows];
    mpd_dash_plan_workspace work = {
        .urls = source_urls, .url_capacity = sizeof source_urls, .scratch = scratch, .scratch_capacity = sizeof scratch,
        .parts = parts, .part_capacity = 16, .runs = work_runs, .run_capacity = timeline_rows
    };
    const mpd_dash_recipe_workspace source_recipe = {source_runs, timeline_rows, source_parts, 16};
    const mpd_dash_recipe_workspace expected_recipe = {expected_runs, timeline_rows, expected_parts, 16};
    mpd_dash_recipe_workspace actual_recipe = {.parts = reused_parts, .part_capacity = 16};
    static char base[url_capacity];
    const int32_t base_length = snprintf(base, sizeof base, "https://example.test/%s/manifest.mpd?signature=%s%%2F#source",
        padding, padding);
    check(base_length > 0 && base_length < (int32_t)sizeof base, "effective URL fits the fixture");
    mpd_dash_plan_options options = {
        .effective_url = (const uint8_t *)base, .effective_url_length = base_length,
        .max_references = 1024, .max_declarations = 1024
    };
    mpd_dash_recipe_plan source;
    check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &work, &source_recipe, NULL, 0, NULL, &source) == 0 &&
        source.run_count == timeline_rows && source.track.segment_count == timeline_rows, "original timing retained");

    void *shared_runs = malloc((size_t)(source.run_count + 1) * sizeof(*source_recipe.runs));
    check(shared_runs != NULL, "untyped recipe run storage allocated");
    const mpd_dash_compact_run sentinel = {INT64_MAX, INT64_MAX, INT32_MAX};
    mpd_dash_plan_workspace shared_work = work;
    shared_work.urls = reused_urls;
    shared_work.scratch_capacity = 3 * source.source_length;
    shared_work.runs = shared_runs;
    shared_work.run_capacity = source.run_count;
    mpd_dash_recipe_workspace shared_recipe = {shared_runs, source.run_count, reused_parts, 16};
    mpd_dash_recipe_plan shared;
    uint8_t *guard = (uint8_t *)shared_runs + (size_t)shared_recipe.run_capacity * sizeof sentinel;
    memcpy(guard, &sentinel, sizeof sentinel);
    scratch[shared_work.scratch_capacity] = 0x7f;
    check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &shared_work, &shared_recipe,
        NULL, 0, NULL, &shared) == 0 && shared.run_count == source.run_count &&
        shared.track.segment_count == source.track.segment_count && memcmp(guard, &sentinel, sizeof sentinel) == 0 &&
        scratch[shared_work.scratch_capacity] == 0x7f,
        "three working spans and shared run storage fit the exact capacity and preserve both guards");
    compare_replay(&shared, &shared_recipe, reused_urls, &source, &source_recipe, source_urls, 0, padding);

    --shared_work.scratch_capacity;
    scratch[shared_work.scratch_capacity] = 0x7f;
    check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &shared_work, &shared_recipe,
        NULL, 0, NULL, &shared) == MPD_DASH_CAPACITY && shared.run_count == 0 &&
        scratch[shared_work.scratch_capacity] == 0x7f,
        "one-short scratch reports capacity and preserves the guard");
    ++shared_work.scratch_capacity;

    // This fixture borrows the effective URL, leaving the first two spans
    // available for the URL arena under the five-span layout.
    mpd_dash_plan_workspace overlapped = shared_work;
    overlapped.scratch_capacity = sizeof scratch;
    overlapped.urls = scratch;
    check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &overlapped, &shared_recipe,
        NULL, 0, NULL, &shared) == 0, "recipe preserves overlapping scratch and URL storage");
    compare_replay(&shared, &shared_recipe, scratch, &source, &source_recipe, source_urls, 0, padding);

    --shared_recipe.run_capacity;
    --shared_work.run_capacity;
    guard -= sizeof sentinel;
    memcpy(guard, &sentinel, sizeof sentinel);
    check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &shared_work, &shared_recipe,
        NULL, 0, NULL, &shared) == MPD_DASH_CAPACITY && shared.run_count == 0 &&
        memcmp(guard, &sentinel, sizeof sentinel) == 0,
        "one-short shared run storage reports capacity and preserves the guard");
    free(shared_runs);

    for (int32_t ordinal = 1; ordinal <= track_count; ++ordinal) {
        // The extra iteration discards the last segment, leaving an exact but shorter prefix.
        int32_t track = ordinal < track_count ? ordinal : 0;
        options.last = ordinal == track_count ? timeline_rows - 1 : 0;
        mpd_dash_recipe_plan expected, actual;
        work.urls = expected_urls;
        check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, track, &options, &work, &expected_recipe,
            NULL, 0, NULL, &expected) == 0, "independent planning succeeded");

        work.urls = reused_urls;
        actual_recipe.runs = NULL;
        actual_recipe.run_capacity = 0;
        bool reused = true;
        int32_t status = mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, track, &options, &work,
            &actual_recipe, source_runs, source.run_count, &reused, &actual);
        if (ordinal < inherited_tracks) {
            check(status == 0 && reused, "identical inherited timing uses zero destination capacity");
            actual_recipe.runs = source_runs;
        } else {
            check(status == MPD_DASH_CAPACITY && !reused, "different timing needs destination capacity");
            actual_recipe.runs = reused_runs;
            actual_recipe.run_capacity = expected.run_count;
            check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, track, &options, &work,
                &actual_recipe, source_runs, source.run_count, &reused, &actual) == 0 && !reused,
                "different timing is stored with its shared prefix");
        }
        actual_recipe.run_capacity = actual.run_count;
        compare_replay(&actual, &actual_recipe, reused_urls, &expected, &expected_recipe, expected_urls, track, padding);
    }
}

int main(void)
{
    const int32_t inherited_tracks[] = {1, 4, 33, max_inherited_tracks};
    const int32_t padding_lengths[] = {1, 128, 4096, max_padding};
    for (size_t i = 0; i < sizeof inherited_tracks / sizeof *inherited_tracks; ++i) {
        for (size_t j = 0; j < sizeof padding_lengths / sizeof *padding_lengths; ++j)
            run_matrix_case(inherited_tracks[i], padding_lengths[j]);
    }
    puts("DASH recipe timing reuse passed for 16 track-count and signed URL combinations");
    return EXIT_SUCCESS;
}
