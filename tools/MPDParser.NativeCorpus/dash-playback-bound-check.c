#include "mpd-dash-recipe.h"
#include <stdio.h>
#include <string.h>

static const char sliced[] =
    "<MPD mediaPresentationDuration='PT30S'><Period><AdaptationSet>"
    "<SegmentTemplate media='seg-$Time$.m4s'><SegmentTimeline>"
    "<S t='9223372036854775806' d='9' r='-1'/><S d='2'/><S t='5' d='1' r='2'/>"
    "<S d='2' r='-1'/><S t='14' d='5' r='1'/><S t='30' d='5'/>"
    "</SegmentTimeline></SegmentTemplate><Representation id='v'/>"
    "</AdaptationSet></Period></MPD>";

static const char repeated[] =
    "<MPD><Period><AdaptationSet><SegmentTemplate media='seg-$Time$.m4s'><SegmentTimeline>"
    "<S t='9223372036854775804' d='1' r='3'/>"
    "</SegmentTimeline></SegmentTemplate><Representation id='v'/></AdaptationSet></Period></MPD>";

typedef struct {
    const mpd_dash_plan_segment *expected;
    int32_t count;
    bool parity;
} visit_state;

static bool visit(void *context, int32_t position, const mpd_dash_plan_segment *row, const uint8_t *url, int32_t length)
{
    visit_state *state = context;
    state->parity &= position == state->count && url && length == row->resource.length;
    if (state->expected) {
        const mpd_dash_plan_segment *expected = state->expected + position;
        state->parity &= row->number == expected->number && row->time == expected->time &&
            row->duration == expected->duration;
    }
    ++state->count;
    return true;
}

static int check(const char *text, bool sparse, bool explicit_runs, int32_t first, int32_t last,
    int32_t expected_status, int32_t expected_count, int64_t expected_time, int32_t expected_visits)
{
    static const uint8_t url[] = "https://example.test/manifest.mpd";
    mpd_xml_token tokens[96];
    mpd_xml_resolved names[96];
    mpd_xml_name depth[16];
    mpd_xml_binding namespaces[16];
    mpd_dash_track tracks[1];
    mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 96, .nesting = depth, .max_depth = 16,
        .scope = namespaces, .scope_capacity = 16, .tracks = tracks, .track_capacity = 1
    };
    mpd_dash_snapshot snapshot;
    int32_t status = sparse
        ? mpd_dash_read_sparse_snapshot_utf8((const uint8_t *)text, (int32_t)strlen(text), 96, &parse, NULL, &snapshot)
        : mpd_dash_read_snapshot_utf8((const uint8_t *)text, (int32_t)strlen(text), 96, &parse, NULL, &snapshot);
    if (status || snapshot.document.track_count != 1)
        return 2;

    mpd_dash_plan_segment expanded_rows[16];
    uint8_t urls[4096], scratch[4096];
    mpd_dash_timeline_run source_runs[16], runs[16];
    mpd_dash_template_part compiled[16], persist[16];
    mpd_dash_compact_run compact_runs[16];
    int32_t ends[16];
    mpd_dash_plan_options options = {
        .effective_url = url, .effective_url_length = sizeof(url) - 1, .first = first, .last = last,
        .max_references = 16, .max_declarations = 96
    };
    mpd_dash_plan_workspace work = {
        .segments = expanded_rows, .segment_capacity = 16, .urls = urls, .url_capacity = sizeof(urls),
        .scratch = scratch, .scratch_capacity = sizeof(scratch), .parts = compiled, .part_capacity = 16,
        .source_runs = explicit_runs ? source_runs : NULL, .runs = runs, .run_capacity = 16
    };
    mpd_dash_compact_workspace compact_work = {.url_ends = ends, .url_end_capacity = 16,
        .runs = compact_runs, .run_capacity = 16};
    mpd_dash_recipe_workspace recipe_work = {.runs = compact_runs, .run_capacity = 16,
        .parts = persist, .part_capacity = 16};
    mpd_dash_track_plan expanded;
    status = mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &expanded);
    if (status != expected_status || (!status && (expanded.segment_count != expected_count ||
        expanded_rows[0].number != (first ? first : 1) || expanded_rows[0].time != expected_time))) {
        fprintf(stderr, "expanded sparse=%d explicit=%d selection=[%d,%d], status %d (expected %d)\n",
            sparse, explicit_runs, first, last, status, expected_status);
        return 3;
    }

    uint8_t output[128];
    mpd_dash_track_plan visited;
    visit_state state = {.expected = status == 0 ? expanded_rows : NULL, .parity = true};
    status = mpd_dash_visit_template_snapshot_track_utf8(&snapshot, 0, &options, &work,
        output, sizeof output, visit, &state, &visited);
    if (status != (expected_status ? expected_status : expected_count) ||
        state.count != expected_visits || !state.parity)
        return 6;

    mpd_dash_compact_plan compact;
    status = mpd_dash_plan_compact_snapshot_track_utf8(&snapshot, 0, &options, &work, &compact_work, &compact);
    if (status != expected_status || (!status && (compact.track.segment_count != expected_count ||
        compact.first_number != (first ? first : 1) || compact_runs[0].time != expected_time)))
        return 4;

    mpd_dash_recipe_plan recipe;
    status = mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &work, &recipe_work,
        NULL, 0, NULL, &recipe);
    if (status != expected_status || (!status && (recipe.track.segment_count != expected_count ||
        recipe.first_number != (first ? first : 1) || compact_runs[0].time != expected_time)))
        return 5;
    return 0;
}

int main(void)
{
    for (int32_t sparse = 0; sparse <= 1; ++sparse) {
        for (int32_t explicit_runs = 0; explicit_runs <= 1; ++explicit_runs) {
            int32_t status = check(sliced, sparse, explicit_runs, 0, 0, MPD_DASH_ITEM_LIMIT, 0, 0, 0);
            if (!status)
                status = check(sliced, sparse, explicit_runs, 2, 8, 0, 7, 5, 7);
            if (!status)
                status = check(repeated, sparse, explicit_runs, 1, 3, 0, 3, INT64_MAX - 3, 3);
            if (!status)
                status = check(repeated, sparse, explicit_runs, 2, 3, 0, 2, INT64_MAX - 2, 2);
            if (!status)
                status = check(repeated, sparse, explicit_runs, 0, 0, MPD_DASH_ITEM_LIMIT, 0, 0, 3);
            if (status)
                return status;
        }
    }
    puts("DASH playback rejects selected timeline ends past INT64_MAX and retains safe slices");
    return 0;
}
