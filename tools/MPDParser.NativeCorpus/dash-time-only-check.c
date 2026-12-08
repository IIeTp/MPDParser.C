#include "mpd-dash-recipe.h"
#include <assert.h>
#include <string.h>

static const uint8_t first_media[] = "https://e.test/s-000.m4s";

static void check_media(const uint8_t *url, int32_t length, int32_t position)
{
    uint8_t expected[sizeof(first_media)];
    memcpy(expected, first_media, sizeof(expected));
    expected[sizeof(expected) - sizeof(".m4s") - 1] = (uint8_t)('0' + position);
    assert(length == sizeof(expected) - 1);
    assert(!memcmp(expected, url, (size_t)length));
}

static bool check_visit(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    int *visited = context;
    assert(position == (*visited)++ && segment->time == position);
    check_media(url, length, position);
    return true;
}

int main(void)
{
    static const uint8_t input[] =
        "<MPD mediaPresentationDuration='PT5S'><Period><AdaptationSet><Representation>"
        "<SegmentTemplate duration='1' initialization='i.mp4' media='s-$Time%03d$.m4s'/>"
        "</Representation></AdaptationSet></Period></MPD>";
    static const uint8_t manifest[] = "https://e.test/m.mpd";
    static const uint8_t initialization[] = "https://e.test/i.mp4";
    mpd_xml_token tokens[64];
    mpd_xml_resolved names[64];
    mpd_xml_binding scope[32];
    mpd_xml_name depth[16];
    mpd_dash_track tracks[1];
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 64, .scope = scope, .scope_capacity = 32,
        .nesting = depth, .max_depth = 16, .tracks = tracks, .track_capacity = 1
    };
    mpd_dash_snapshot snapshot;
    assert(mpd_dash_read_snapshot_utf8(input, sizeof(input) - 1, 16, &parse, NULL, &snapshot) == 0);

    uint8_t urls[sizeof(manifest) + sizeof(initialization) - 2 + 5 * (sizeof(first_media) - 1)];
    uint8_t scratch[512];
    mpd_dash_template_part parts[16];
    mpd_dash_plan_segment rows[5];
    mpd_dash_compact_run timing[1];
    const mpd_dash_plan_options options = {
        .effective_url = manifest, .effective_url_length = sizeof(manifest) - 1,
        .max_references = 5, .max_declarations = 16
    };
    mpd_dash_plan_workspace work = {
        .segments = rows, .segment_capacity = 5, .urls = urls, .url_capacity = sizeof(urls),
        .scratch = scratch, .scratch_capacity = sizeof(scratch), .parts = parts, .part_capacity = 16
    };
    mpd_dash_track_plan expanded;
    assert(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &expanded) == 0);
    assert(expanded.segment_count == 5 && expanded.url_bytes == sizeof(urls));
    assert(expanded.initialization.length == sizeof(initialization) - 1);
    assert(memcmp(urls + expanded.initialization.offset, initialization, sizeof(initialization) - 1) == 0);
    for (int i = 0; i < 5; ++i) {
        assert(rows[i].number == i + 1 && rows[i].time == i && rows[i].duration == 1);
        check_media(urls + rows[i].resource.offset, rows[i].resource.length, i);
    }

    int32_t ends[5];
    const mpd_dash_compact_workspace compact_work = {
        .url_ends = ends, .url_end_capacity = 5, .runs = timing, .run_capacity = 1};
    mpd_dash_compact_plan compact;
    assert(mpd_dash_plan_compact_snapshot_track_utf8(&snapshot, 0, &options, &work, &compact_work, &compact) == 0);
    assert(compact.track.segment_count == 5 && compact.track.url_bytes == sizeof(urls));
    assert(compact.run_count == 1 && compact.constant_url.length == 0);
    for (int32_t i = 0; i < 5; ++i) {
        mpd_dash_plan_segment row;
        assert(mpd_dash_compact_segment(&compact, &compact_work, i, &row) == 0);
        check_media(urls + row.resource.offset, row.resource.length, i);
    }

    mpd_dash_template_part saved_parts[16];
    const mpd_dash_recipe_workspace recipe_work = {
        .runs = timing, .run_capacity = 1, .parts = saved_parts, .part_capacity = 16};
    mpd_dash_recipe_plan recipe;
    assert(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &work,
        &recipe_work, NULL, 0, NULL, &recipe) == 0);
    assert(recipe.track.segment_count == 5);
    assert(recipe.run_count == 1 && recipe.part_count > 0 && recipe.constant_url.length == 0);
    uint8_t rendered[sizeof(first_media) - 1];
    uint8_t bind[128];
    for (int32_t i = 0; i < 5; ++i) {
        const int32_t length = mpd_dash_recipe_segment_utf8(&recipe, &recipe_work, urls, i,
            rendered, sizeof(rendered), NULL);
        check_media(rendered, length, i);
    }
    int visited = 0;
    assert(mpd_dash_visit_recipe_segments_utf8(&recipe, &recipe_work, urls, 0, 5,
        rendered, sizeof(rendered), bind, sizeof(bind), check_visit, &visited) == 5 && visited == 5);

    --work.url_capacity;
    assert(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &expanded) ==
        MPD_DASH_CAPACITY);
    return 0;
}
