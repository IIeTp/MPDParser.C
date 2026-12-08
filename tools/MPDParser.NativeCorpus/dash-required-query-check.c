#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

static mpd_xml_token tokens[256];
static mpd_xml_resolved names[256];
static mpd_xml_name nesting[32];
static mpd_xml_binding scope[256];
static mpd_dash_track tracks[8];
static mpd_dash_plan_segment segments[8];
static mpd_dash_timeline_run runs[8];
static mpd_dash_compact_run compact_runs[8];
static int32_t url_ends[8];
static mpd_dash_template_part parts[16], recipe_parts[16];
static uint8_t urls[2048], scratch[2048];

#define CHECK(expression) do { \
    if (!(expression)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expression); return 1; } \
} while (0)

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = 256,
    .nesting = nesting, .max_depth = 32, .scope = scope, .scope_capacity = 256,
    .tracks = tracks, .track_capacity = 8,
};
static const uint8_t effective[] = "https://example.test/manifest.mpd?token=original%2Bquery";
static const mpd_dash_plan_options options = {
    .effective_url = effective, .effective_url_length = sizeof effective - 1,
    .max_references = 8, .max_declarations = 32,
};
static const mpd_dash_plan_workspace work = {
    .segments = segments, .segment_capacity = 8, .urls = urls, .url_capacity = sizeof urls,
    .scratch = scratch, .scratch_capacity = sizeof scratch, .parts = parts, .part_capacity = 16,
    .runs = runs, .run_capacity = 8,
};
static const mpd_dash_compact_workspace compact_work = {url_ends, 8, compact_runs, 8};
static const mpd_dash_recipe_workspace recipe_work = {compact_runs, 8, recipe_parts, 16};

static int check_blocked(const mpd_dash_snapshot *snapshot, int32_t track)
{
    mpd_dash_track_plan expanded;
    mpd_dash_compact_plan compact;
    mpd_dash_recipe_plan recipe;
    mpd_dash_location auxiliary;
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, track, &options, &work, NULL, &expanded) ==
        MPD_DASH_UNSUPPORTED_DECLARATION);
    CHECK(expanded.segment_count == 0 && expanded.url_bytes == 0);
    CHECK(mpd_dash_plan_compact_snapshot_track_utf8(snapshot, track, &options, &work, &compact_work, &compact) ==
        MPD_DASH_UNSUPPORTED_DECLARATION);
    CHECK(mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(snapshot, track, &options, &work,
        &recipe_work, NULL, 0, NULL, &recipe) == MPD_DASH_UNSUPPORTED_DECLARATION);
    CHECK(mpd_dash_read_auxiliary_snapshot_track_utf8(snapshot, track, &options, &work, MPD_DASH_AUX_INDEX, NULL,
        &auxiliary) == 0);
    static const char index_url[] = "https://example.test/index.mp4";
    CHECK(auxiliary.length == sizeof index_url - 1 &&
        memcmp(urls + auxiliary.offset, index_url, sizeof index_url - 1) == 0);
    return 0;
}

int main(void)
{
    static const uint8_t source[] =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' xmlns:x='http://www.w3.org/1999/xlink'"
        " xmlns:up='urn:mpeg:dash:schema:urlparam:2014' mediaPresentationDuration='PT4S'>"
        "<Period><SegmentTemplate duration='2' media='part-$Number$.m4s' index='index.mp4'/>"
        "<AdaptationSet><EssentialProperty schemeIdUri='urn:mpeg:dash:urlparam:2014'>"
        "<up:UrlQueryInfo x:href='properties.xml' x:actuate='onRequest'/></EssentialProperty>"
        "<Representation id='remote'/></AdaptationSet>"
        "<AdaptationSet><SupplementalProperty schemeIdUri='urn:mpeg:dash:urlparam:2014'/>"
        "<EssentialProperty schemeIdUri='urn:example:abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz'/>"
        "<Representation id='ordinary'/><Representation id='inline'>"
        "<EssentialProperty schemeIdUri=' urn:mpeg:dash:urlparam:201&#52; '>"
        "<up:UrlQueryInfo queryTemplate='$querypart$' useMPDUrlQuery='true'/></EssentialProperty>"
        "</Representation></AdaptationSet></Period></MPD>";
    for (int sparse = 0; sparse <= 1; ++sparse) {
        mpd_dash_snapshot snapshot;
        const int32_t status = (sparse ? mpd_dash_read_sparse_snapshot_utf8 : mpd_dash_read_snapshot_utf8)(
            source, sizeof source - 1, 16, &parse, NULL, &snapshot);
        CHECK(status == 0 && snapshot.document.track_count == 3);
        mpd_dash_xlink reference;
        CHECK(mpd_dash_next_xlink_utf8(&snapshot, 0, &reference) == 1 && reference.kind == MPD_DASH_OTHER);
        CHECK(check_blocked(&snapshot, 0) == 0);
        CHECK(check_blocked(&snapshot, 2) == 0);
        mpd_dash_snapshot reused;
        const int32_t reuse_status = (sparse ? mpd_dash_read_sparse_snapshot_utf8 : mpd_dash_read_snapshot_utf8)(
            source, sizeof source - 1, 16, &parse, &snapshot, &reused);
        CHECK(reuse_status == MPD_DASH_SNAPSHOT_REUSED && check_blocked(&reused, 0) == 0);
        mpd_dash_track_plan ordinary;
        CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 1, &options, &work, NULL, &ordinary) == 0);
        static const char url[] = "https://example.test/part-1.m4s";
        CHECK(ordinary.segment_count == 2 && segments[0].resource.length == sizeof url - 1);
        CHECK(memcmp(urls + segments[0].resource.offset, url, sizeof url - 1) == 0);
    }

#define XML_SPACES_16 "&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;&#32;"
    static const uint8_t root_dependency[] =
        "<MPD xmlns:up='urn:mpeg:dash:schema:urlparam:2014' mediaPresentationDuration='PT4S'>"
        "<EssentialProperty schemeIdUri='urn:mpeg:dash:urlparam:2014"
        XML_SPACES_16 XML_SPACES_16 XML_SPACES_16 XML_SPACES_16
        XML_SPACES_16 XML_SPACES_16 XML_SPACES_16 XML_SPACES_16 "'>"
        "<up:UrlQueryInfo queryTemplate='$querypart$' useMPDUrlQuery='true'/></EssentialProperty>"
        "<Period><AdaptationSet><SegmentTemplate duration='2' media='part-$Number$.m4s' index='index.mp4'/>"
        "<Representation id='one'/></AdaptationSet></Period></MPD>";
#undef XML_SPACES_16
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(root_dependency, sizeof root_dependency - 1, 16, &parse, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 1 && check_blocked(&snapshot, 0) == 0);
    return 0;
}
