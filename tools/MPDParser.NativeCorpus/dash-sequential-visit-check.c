#include "mpd-dash-recipe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"

typedef bool (*callback)(void *, int32_t, const mpd_dash_plan_segment *, const uint8_t *, int32_t);
static int32_t (*compact)(const mpd_dash_compact_plan *, const mpd_dash_compact_workspace *, const uint8_t *,
    int32_t, int32_t, callback, void *);
static int32_t (*recipe)(const mpd_dash_recipe_plan *, const mpd_dash_recipe_workspace *, const uint8_t *,
    int32_t, int32_t, uint8_t *, int32_t, uint8_t *, int32_t, callback, void *);
static typeof(&mpd_dash_compact_segment) compact_at;
static typeof(&mpd_dash_recipe_segment_utf8) recipe_at;
static typeof(&mpd_compile_dash_template_utf8) compile;

static void check(bool result, const char *description)
{
    if (!result) {
        fputs(description, stderr);
        fputc('\n', stderr);
        exit(EXIT_FAILURE);
    }
}

typedef struct {
    const mpd_dash_recipe_plan *recipe;
    const mpd_dash_recipe_workspace *recipe_saved;
    const mpd_dash_compact_plan *compact;
    const mpd_dash_compact_workspace *compact_saved;
    const uint8_t *arena;
    int32_t next, stop;
    bool measure;
} comparison;

static bool compare(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    comparison *state = context;
    mpd_dash_plan_segment point = {0};
    uint8_t bytes[128];
    check(position == state->next++, "sequential position differs");
    if (state->recipe) {
        int32_t expected = recipe_at(state->recipe, state->recipe_saved, state->arena,
            position, bytes, sizeof bytes, &point);
        check(expected >= 0 && length == expected && (state->measure ? !url :
            url && memcmp(url, bytes, (size_t)length) == 0), "recipe URL differs from point lookup");
    } else {
        check(compact_at(state->compact, state->compact_saved, position, &point) == 0 &&
            length == point.resource.length && url == state->arena + point.resource.offset,
            "compact URL does not borrow the expected arena slice");
    }
    check(segment->time == point.time && segment->number == point.number && segment->duration == point.duration &&
        segment->resource.offset == point.resource.offset && segment->resource.length == point.resource.length,
        "sequential fields differ from point lookup");
    return position != state->stop;
}

static void check_recipe(const char *source, bool timeline)
{
    uint8_t arena[128];
    const int32_t length = (int32_t)strlen(source);
    memcpy(arena, source, (size_t)length);
    arena[length] = 'v';
    mpd_dash_template_part parts[16];
    mpd_dash_template_info info;
    const int32_t count = compile(arena, length, 1, parts, 16, &info);
    check(count > 0 && count <= 16, "compile fixture");
    mpd_dash_compact_run runs[] = {{-20, 2, 10}, {400, 3, 32}};
    mpd_dash_recipe_workspace saved = {runs, 2, parts, 16};
    const mpd_dash_recipe_plan plan = {
        .track = {.segment_count = 32, .url_bytes = length + 1}, .first_number = 22999,
        .run_count = 2, .source_length = length, .representation_offset = length, .representation_length = 1,
        .part_count = count, .flags = timeline ? MPD_DASH_RECIPE_TIMELINE : 0
    };
    uint8_t buffer[128], scratch[128];
    comparison state = {.recipe = &plan, .recipe_saved = &saved, .arena = arena, .next = 4, .stop = -1};
    check(recipe(&plan, &saved, arena, 4, 28, buffer, sizeof buffer, scratch, sizeof scratch, compare, &state) == 28 &&
        state.next == 32, "scratch-backed recipe visit traverses both runs");
    state.next = 4;
    check(recipe(&plan, &saved, arena, 4, 28, buffer, sizeof buffer, NULL, 0, compare, &state) == 28 &&
        state.next == 32, "generic recipe visit traverses both runs");
    state.next = 4;
    check(recipe(&plan, &saved, arena, 4, 28, buffer, sizeof buffer, scratch, 1, compare, &state) == 28 &&
        state.next == 32, "insufficient binding scratch does not limit URL output");
    state.next = 4;
    state.measure = true;
    check(recipe(&plan, &saved, arena, 4, 28, NULL, 0, scratch, sizeof scratch, compare, &state) == 28 &&
        state.next == 32, "measure-only visit returns lengths");
    state.next = 4;
    state.stop = 10;
    state.measure = false;
    check(recipe(&plan, &saved, arena, 4, 28, buffer, sizeof buffer, scratch, sizeof scratch, compare, &state) == 7 &&
        state.next == 11, "recipe stopping callback is counted");
    state.next = 4;
    buffer[5] = 0xff;
    check(recipe(&plan, &saved, arena, 4, 28, buffer, 5, scratch, sizeof scratch, compare, &state) == MPD_DASH_CAPACITY &&
        state.next == 4 && buffer[5] == 0xff, "recipe capacity fails before callback and respects guard");

    mpd_dash_recipe_plan fixed = plan;
    fixed.part_count = 0;
    fixed.constant_url = (mpd_dash_location){.length = length};
    state.recipe = &fixed;
    state.stop = -1;
    check(recipe(&fixed, &saved, arena, 4, 28, buffer, sizeof buffer, scratch, sizeof scratch, compare, &state) == 28 &&
        state.next == 32, "constant recipe URL shared across callbacks");
}

static void check_compact(void)
{
    static const uint8_t arena[] = "xxyyyzzzzwwwww";
    int32_t ends[] = {2, 5, 9, 14};
    mpd_dash_compact_run runs[] = {{0, 4, 2}, {40, 6, 4}};
    mpd_dash_compact_workspace saved = {ends, 4, runs, 2};
    mpd_dash_compact_plan plan = {
        .track = {.segment_count = 4, .url_bytes = sizeof arena - 1}, .first_number = 17,
        .run_count = 2, .flags = MPD_DASH_COMPACT_VARIABLE_URLS
    };
    comparison state = {.compact = &plan, .compact_saved = &saved, .arena = arena, .next = 1, .stop = -1};
    check(compact(&plan, &saved, arena, 1, 3, compare, &state) == 3 && state.next == 4, "compact slice across runs");
    check(compact(&plan, &saved, arena, 4, 0, compare, &state) == 0 && state.next == 4, "empty terminal slice");
    check(compact(&plan, &saved, arena, 3, 2, compare, &state) == MPD_DASH_INVALID, "inconsistent slice bounds");
    state.next = 1;
    state.stop = 2;
    check(compact(&plan, &saved, arena, 1, 3, compare, &state) == 2 && state.next == 3,
        "compact stopping callback is counted");
    state.next = 0;
    state.stop = -1;
    plan.first_number = INT64_MAX;
    check(compact(&plan, &saved, arena, 0, 2, compare, &state) == MPD_DASH_INVALID && state.next == 1,
        "number overflow after a valid first callback");
    state.next = 0;
    plan.first_number = 0;
    runs[0].time = INT64_MAX;
    check(compact(&plan, &saved, arena, 0, 2, compare, &state) == MPD_DASH_INVALID && state.next == 1,
        "time overflow after a valid first callback");
    state.next = 1;
    runs[0].time = 10;
    plan.flags = 0;
    plan.constant_url = (mpd_dash_location){.offset = 2, .length = 3};
    check(compact(&plan, &saved, arena, 1, 3, compare, &state) == 3 && state.next == 4, "compact constant URL");
}

int test_main(int argc, test_path_char **argv)
{
    check(argc == 2, "Usage: dash-sequential-visit-check candidate-library");
    test_library library = test_library_open(argv[1]);
    check(library != NULL, "load native parser");
    compact = (typeof(compact))test_library_symbol(library, "mpd_dash_visit_compact_segments_utf8");
    recipe = (typeof(recipe))test_library_symbol(library, "mpd_dash_visit_recipe_segments_utf8");
    compact_at = (typeof(compact_at))test_library_symbol(library, "mpd_dash_compact_segment");
    recipe_at = (typeof(recipe_at))test_library_symbol(library, "mpd_dash_recipe_segment_utf8");
    compile = (typeof(compile))test_library_symbol(library, "mpd_compile_dash_template_utf8");
    check(compact && recipe, "DASH sequential visitor exports missing");
    check(compact_at && recipe_at && compile, "DASH point or compile exports missing");
    check_compact();
    check_recipe("https://example.test/$RepresentationID$/$Number%08X$.m4s?x=%2F", false);
    check_recipe("https://example.test/$RepresentationID$/$Time%04d$.m4s?x=%2F", true);
    check_recipe("https://example.test/$RepresentationID$/$Number%08x$-$Time$.m4s?x=%2F", true);
    puts("DASH sequential lookup and URL parity passed");
    test_library_close(library);
    return EXIT_SUCCESS;
}
