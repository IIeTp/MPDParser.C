#include "mpd-dash-recipe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(bool passed, const char *description)
{
    if (!passed) {
        fprintf(stderr, "DASH number limit: %s\n", description);
        exit(EXIT_FAILURE);
    }
}

static void check_row(const mpd_dash_plan_segment *row, const uint8_t *urls, int32_t position)
{
    char expected[64];
    const int32_t length = snprintf(expected, sizeof expected, "https://example.test/dash/s-%d.m4s", position + 2);
    check(length > 0 && length < (int32_t)sizeof expected && row->number == position + 2 &&
        row->time == (position + 2) * 5 && row->duration == 5 && row->resource.length == length &&
        memcmp(urls + row->resource.offset, expected, (size_t)length) == 0, "selected row has the expected timing and URL");
}

int main(void)
{
    // The entity-decoded value exceeds the address selector's local buffer.
#define SPACES "&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;"
    static const uint8_t source[] = "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011'><Period><AdaptationSet>"
        "<SupplementalProperty schemeIdUri='http://dashif.org/guidelines/last-segment-number' value='"
        SPACES SPACES SPACES SPACES "9223372036854775807'/>"
        "<SegmentTemplate duration='5' startNumber='0' media='s-$Number$.m4s'/>"
        "<Representation id='v'/></AdaptationSet></Period></MPD>";
#undef SPACES
    mpd_xml_token tokens[64];
    mpd_xml_resolved names[64];
    mpd_xml_binding scope[12];
    mpd_xml_name depth[12];
    mpd_dash_track tracks[1];
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 64, .scope = scope, .scope_capacity = 12,
        .nesting = depth, .max_depth = 12, .tracks = tracks, .track_capacity = 1
    };
    mpd_dash_snapshot snapshot;
    check(mpd_dash_read_snapshot_utf8(source, sizeof source - 1, 64, &parse, NULL, &snapshot) == 0 &&
        snapshot.document.track_count == 1, "fixture parses as a single track");
    mpd_dash_addressing address;
    check(mpd_dash_select_addressing_utf8(source, sizeof source - 1, tokens, names, snapshot.document.token_count,
        tracks[0].period, tracks[0].adaptation, tracks[0].representation, &address) == 0 &&
        address.last_segment_element > 0, "descriptor uses the workspace-backed decoding path");

    static const uint8_t base[] = "https://example.test/dash/manifest.mpd";
    const mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1, .first = 3, .last = 5,
        .max_references = 8, .max_declarations = 16
    };
    uint8_t scratch[5 * 128], urls[512];
    mpd_dash_template_part parts[16];
    mpd_dash_plan_segment segments[3];
    const mpd_dash_plan_workspace work = {
        .segments = segments, .segment_capacity = 3, .urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch, .parts = parts, .part_capacity = 16
    };

    mpd_dash_track_plan expanded;
    check(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &expanded) == 0 &&
        expanded.segment_count == 3, "expanded plan retains all three requested rows");
    for (int32_t i = 0; i < 3; ++i)
        check_row(segments + i, urls, i);

    int32_t ends[3];
    mpd_dash_compact_run runs[3];
    const mpd_dash_compact_workspace compact_work = {ends, 3, runs, 3};
    mpd_dash_compact_plan compact;
    check(mpd_dash_plan_compact_snapshot_track_utf8(&snapshot, 0, &options, &work, &compact_work, &compact) == 0 &&
        compact.track.segment_count == 3, "compact plan retains all three requested rows");
    for (int32_t i = 0; i < 3; ++i) {
        mpd_dash_plan_segment row;
        check(mpd_dash_compact_segment(&compact, &compact_work, i, &row) == 0, "compact row is readable");
        check_row(&row, urls, i);
    }

    mpd_dash_template_part saved_parts[16];
    const mpd_dash_recipe_workspace recipe_work = {runs, 3, saved_parts, 16};
    mpd_dash_recipe_plan recipe;
    check(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot, 0, &options, &work, &recipe_work,
        NULL, 0, NULL, &recipe) == 0 && recipe.track.segment_count == 3, "recipe retains all three requested rows");
    for (int32_t i = 0; i < 3; ++i) {
        uint8_t url[128];
        mpd_dash_plan_segment row;
        check(mpd_dash_recipe_segment_utf8(&recipe, &recipe_work, urls, i, url, sizeof url, &row) > 0,
            "recipe row is readable");
        check_row(&row, url, i);
    }
    puts("DASH maximum last segment number retained across all three plans");
    return EXIT_SUCCESS;
}
