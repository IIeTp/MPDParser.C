#include "mpd-dash-recipe.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t input[] =
    "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' xmlns:xlink='http://www.w3.org/1999/xlink' xmlns:x='urn:other'>"
    "<x:BaseURL>foreign/</x:BaseURL><BaseURL xlink:href='urn:mpeg:dash:resolve-to-zero:2013'>skip/</BaseURL>"
    "<BaseURL>root0/</BaseURL><BaseURL>root1/</BaseURL><Period duration='PT4S'>"
    "<BaseURL>period0/</BaseURL><BaseURL>period1/</BaseURL>"
    "<AdaptationSet><SegmentTemplate timescale='1' duration='1' startNumber='7' media='parent-$Number$.m4s'/>"
    "<xc:SegmentTemplate xmlns:xc='urn:other' media='wrong-$Number$.m4s'/>"
    "<SupplementalProperty xlink:href='urn:mpeg:dash:resolve-to-zero:2013' "
    "schemeIdUri='http://dashif.org/guidelines/last-segment-number' value='7'/>"
    "<SupplementalProperty schemeIdUri='http://dashif.org/guidelines/last-segment-number' value='9'/>"
    "<BaseURL>set0/</BaseURL><BaseURL>set1/</BaseURL><x:Representation id='foreign'/>"
    "<Representation id='hidden' xlink:href='urn:mpeg:dash:resolve-to-zero:2013'/>"
    "<Representation id='r'><SegmentTemplate xlink:href='urn:mpeg:dash:resolve-to-zero:2013' media='skip.m4s'/>"
    "<SegmentTemplate media='rep-$Number$.m4s'/><BaseURL>rep0/</BaseURL><BaseURL>rep1/</BaseURL>"
    "</Representation></AdaptationSet></Period></MPD>";

static void check_alternatives(void)
{
    static const uint8_t base[] = "https://cdn.test/index.mpd";
    mpd_xml_token tokens[128];
    mpd_xml_resolved names[128];
    mpd_xml_name depth[16];
    mpd_xml_binding bindings[16];
    mpd_dash_track track;
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 128,
        .nesting = depth, .max_depth = 16, .scope = bindings, .scope_capacity = 16,
        .tracks = &track, .track_capacity = 1
    };
    mpd_dash_snapshot snapshot;
    assert(mpd_dash_read_snapshot_utf8(input, sizeof input - 1, 16, &parse, NULL, &snapshot) == 0);
    assert(snapshot.document.track_count == 1);

    const int32_t scopes[4] = {snapshot.document.root, track.period, track.adaptation, track.representation};
    mpd_dash_addressing addressing;
    assert(mpd_dash_select_addressing_utf8(input, sizeof input - 1, tokens, names, snapshot.document.token_count,
        track.period, track.adaptation, track.representation, &addressing) == 0);
    assert(addressing.kind == MPD_DASH_ADDRESS_TEMPLATE && addressing.element > 0 && addressing.related > 0 &&
        addressing.last_segment_number == 9);

    mpd_dash_plan_segment rows[4];
    mpd_dash_template_part parts[8];
    mpd_dash_timeline_run runs[4];
    uint8_t urls[512], scratch[5 * 128];
    const mpd_dash_plan_workspace work = {
        .segments = rows, .segment_capacity = 4, .urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch,
        .parts = parts, .part_capacity = 8, .runs = runs, .run_capacity = 4
    };
    mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1, .max_references = 16, .max_declarations = 16
    };
    for (unsigned alternative = 0; alternative < 16; ++alternative) {
        int32_t choices[4];
        assert(mpd_dash_select_base_urls_utf8(input, sizeof input - 1, tokens, names, snapshot.document.token_count,
            scopes, 4, alternative, choices) == 4);
        for (int32_t scope = 0; scope < 4; ++scope)
            assert(names[choices[scope]].kind == MPD_DASH_BASEURL);

        char expected[128];
        const int expected_length = snprintf(expected, sizeof expected,
            "https://cdn.test/root%u/period%u/set%u/rep%u/rep-7.m4s",
            alternative & 1, (alternative >> 1) & 1, (alternative >> 2) & 1, (alternative >> 3) & 1);
        assert(expected_length > 0 && expected_length < (int)sizeof expected);
        options.alternative = alternative;
        mpd_dash_track_plan plan;
        assert(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &plan) == 0);
        assert(plan.kind == MPD_DASH_ADDRESS_TEMPLATE && plan.segment_count == 3);
        assert(rows[0].number == 7 && rows[0].resource.length == expected_length);
        assert(memcmp(urls + rows[0].resource.offset, expected, (size_t)expected_length) == 0);
    }
    options.alternative = 16;
    mpd_dash_track_plan plan;
    assert(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, NULL, &plan) == -4);
}

static void check_workspace_capacity(void)
{
    static const uint8_t xml[] = "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' xmlns:x='urn:other'>"
        "<Period><AdaptationSet><Representation id='r'/></AdaptationSet></Period></MPD>";
    enum { length = sizeof xml - 1, token_count = 10, scope_count = 5 };
    mpd_xml_token tokens[token_count];
    mpd_xml_resolved names[token_count];
    mpd_xml_name depth[scope_count];
    mpd_xml_binding bindings[scope_count];
    mpd_dash_track track;
    const mpd_dash_workspace exact = {
        .tokens = tokens, .names = names, .token_capacity = token_count,
        .nesting = depth, .max_depth = scope_count, .scope = bindings, .scope_capacity = scope_count,
        .tracks = &track, .track_capacity = 1
    };
    mpd_dash_workspace short_space = exact;
    --short_space.scope_capacity;
    mpd_dash_document document;
    assert(mpd_dash_read_utf8(xml, length, 2, &short_space, &document) == MPD_DASH_CAPACITY);
    assert(document.token_count == token_count && document.track_count == 0 && !document.source);

    mpd_dash_snapshot snapshot;
    uint8_t sentinel[sizeof snapshot];
    memset(sentinel, 0xa5, sizeof sentinel);
    memcpy(&snapshot, sentinel, sizeof snapshot);
    assert(mpd_dash_read_snapshot_utf8(xml, length, 2, &short_space, NULL, &snapshot) == MPD_DASH_CAPACITY);
    assert(memcmp(&snapshot, sentinel, sizeof snapshot) == 0);

    short_space = exact;
    short_space.track_capacity = 0;
    assert(mpd_dash_read_utf8(xml, length, 2, &short_space, &document) == MPD_DASH_CAPACITY);
    assert(document.token_count == token_count && document.track_count == 1 && !document.source);
    assert(mpd_dash_read_snapshot_utf8(xml, length, 2, &short_space, NULL, &snapshot) == MPD_DASH_CAPACITY);
    assert(memcmp(&snapshot, sentinel, sizeof snapshot) == 0);

    short_space = exact;
    --short_space.token_capacity;
    assert(mpd_dash_read_utf8(xml, length, 2, &short_space, &document) == MPD_DASH_CAPACITY);
    assert(document.token_count == 0 && document.track_count == 0 && !document.source);

    assert(mpd_dash_read_snapshot_utf8(xml, length, 2, &exact, NULL, &snapshot) == 0);
    assert(snapshot.document.token_count == token_count && snapshot.document.track_count == 1);
}

int main(void)
{
    check_alternatives();
    check_workspace_capacity();
    puts("DASH XML selection, XLink, mixed-radix BaseURL and workspace capacity passed");
    return 0;
}
