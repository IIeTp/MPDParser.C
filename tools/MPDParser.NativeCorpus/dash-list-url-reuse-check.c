#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mpdparser.h"

enum { row_count = 257, long_bytes = 8193, token_count = 1200, slots = 1024 };
static uint8_t input[(long_bytes + 100) * (row_count + 1)];
static uint8_t urls[4 * (long_bytes + 128)], scratch[5 * (long_bytes + 128)];
static mpd_xml_token tokens[token_count];
static mpd_xml_resolved names[token_count];
static mpd_xml_name depth[32];
static mpd_xml_binding bindings[16];
static mpd_dash_track track;
static mpd_dash_plan_segment rows[row_count];
static mpd_dash_list_row references[row_count];
static uint32_t hashes[slots];

static int run(const mpd_dash_snapshot *snapshot, unsigned route)
{
    static const char base[] = "https://example.test/a/master.mpd?old=1";
    static const char prefix[] = "https://example.test/a/clip-";
    static const char suffix[] = ".m4s?key=blue&version=2";
    const mpd_dash_plan_options options = {
        .effective_url = (const uint8_t *)base, .effective_url_length = sizeof base - 1,
        .max_references = row_count + 1, .max_declarations = row_count + 1
    };
    const mpd_dash_plan_workspace work = {
        .segments = rows, .segment_capacity = row_count, .urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch
    };
    const mpd_dash_list_plan_workspace list = {
        .references = route ? NULL : references, .reference_capacity = route ? 0 : row_count,
        .hash = hashes, .hash_capacity = slots
    };
    mpd_dash_track_plan plan;
    int status = mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, 0, &options, &work, &list, &plan);
    if (status != 0 || plan.segment_count != row_count ||
        plan.initialization.length != (int32_t)sizeof "https://example.test/a/init.mp4" - 1)
        return 1;

    const int32_t length = sizeof prefix - 1 + long_bytes + sizeof suffix - 1;
    const int32_t expected_bytes = plan.base_url.length + plan.initialization.length + 3 * length;
    if (plan.url_bytes != expected_bytes)
        return 2;
    for (int32_t i = 0; i < row_count; ++i) {
        const mpd_dash_location location = rows[i].resource;
        if (location.offset < 0 || location.length != length || location.offset > plan.url_bytes - length ||
            location.first_byte != i * 16 || location.last_byte != i * 16 + 15 ||
            location.flags != MPD_DASH_LOCATION_RANGE || rows[i].number != i + 1)
            return 3;
        const uint8_t *url = urls + location.offset;
        if (memcmp(url, prefix, sizeof prefix - 1) ||
            memcmp(url + sizeof prefix - 1 + long_bytes, suffix, sizeof suffix - 1))
            return 4;
        for (int32_t j = 0; j < long_bytes; ++j) {
            uint8_t expected = i == 129 && j == long_bytes - 2 ? 'z' : 'a';
            if (url[sizeof prefix - 1 + (size_t)j] != expected)
                return 5;
        }
    }
    return 0;
}

static int check_window(const mpd_dash_snapshot *snapshot, bool in_place)
{
    static const uint8_t base[] = "https://example.test/a/master.mpd";
    mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1,
        .first = 3, .last = 7, .max_references = row_count, .max_declarations = row_count
    };
    const mpd_dash_plan_workspace work = {
        .segments = rows, .segment_capacity = in_place ? 7 : 5, .urls = urls,
        .url_capacity = 2 * (long_bytes + 128), .scratch = scratch, .scratch_capacity = sizeof scratch
    };
    const mpd_dash_list_plan_workspace list = {
        .references = in_place ? NULL : references, .reference_capacity = in_place ? 0 : 7,
        .hash = hashes, .hash_capacity = 16
    };
    mpd_dash_track_plan plan;
    const int32_t status = mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, 0, &options, &work, &list, &plan);
    if (status != 0 || plan.segment_count != 5)
        return 1;

    for (int32_t i = 0; i < plan.segment_count; ++i) {
        const mpd_dash_plan_segment segment = rows[i];
        if (segment.number != i + 3 || segment.resource.first_byte != (i + 2) * 16 ||
            segment.resource.last_byte != (i + 2) * 16 + 15 || segment.resource.offset != rows[0].resource.offset)
            return 2;
    }
    --options.max_declarations;
    return mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, 0, &options, &work, &list, &plan) == MPD_DASH_ITEM_LIMIT ? 0 : 3;
}

static int check_period_references(void)
{
    enum { length = 81, ranges = 2 };
    uint8_t text[2 * length];
    memset(text, 'x', sizeof text);
    const mpd_dash_reference_row references_by_period[] = {
        {.start = 2, .end = 3, .length = length, .flags = ranges},
        {.start = 4, .end = 5, .length = length, .flags = ranges},
        {.start = 2, .end = 3, .offset = length, .length = length, .flags = ranges},
        {.start = 6, .end = 7, .offset = length, .length = length, .flags = ranges},
        {.start = 4, .end = 5, .length = length, .flags = ranges},
        {.offset = length, .length = length}
    };
    const int32_t offsets[] = {0, 3, 6}, expected[] = {0, 1, 3, 5};
    int32_t output[6], written_offsets[3];
    mpd_dash_reference_slot slots[16];
    const int32_t count = mpd_select_dash_references_utf8(text, sizeof text, references_by_period, 6,
        offsets, 2, -1, -1, 4097, slots, 16, output, 6, written_offsets, 3);
    return count != 4 || memcmp(output, expected, sizeof expected) || written_offsets[0] != 0 ||
        written_offsets[1] != 2 || written_offsets[2] != 4;
}

static int check_reclaimed_url_offset(const mpd_dash_workspace *parse)
{
    static const uint8_t input[] = "<MPD><Period><AdaptationSet><SegmentList>"
        "<SegmentURL media='aa'/><SegmentURL media='./aa'/><SegmentURL media='bb'/>"
        "<SegmentURL media='cc'/><SegmentURL media='bb'/>"
        "</SegmentList><Representation id='v'/></AdaptationSet></Period></MPD>";
    static const uint8_t base[] = "https://example.test/a/master.mpd";
    mpd_dash_snapshot snapshot;
    if (mpd_dash_read_snapshot_utf8(input, sizeof input - 1, 32, parse, NULL, &snapshot) != 0)
        return 1;

    const mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1,
        .first = 1, .last = 4, .max_references = 16, .max_declarations = 16
    };
    const mpd_dash_plan_workspace work = {
        .segments = rows, .segment_capacity = 4, .urls = urls,
        .url_capacity = sizeof urls, .scratch = scratch, .scratch_capacity = sizeof scratch
    };
    const mpd_dash_list_plan_workspace list = {.hash = hashes, .hash_capacity = 8};
    mpd_dash_track_plan plan;
    if (mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &options, &work, &list, &plan) != 0 ||
        plan.segment_count != 3)
        return 2;
    const char expected[] = "abc";
    for (int32_t i = 0; i < plan.segment_count; ++i) {
        mpd_dash_location resource = rows[i].resource;
        if (resource.length < 2 || urls[resource.offset + resource.length - 1] != (uint8_t)expected[i])
            return 3;
    }
    return 0;
}

int main(void)
{
    static const char open[] = "<MPD><Period><AdaptationSet mimeType=\"video/mp4\"><Representation id=\"r\">"
        "<SegmentList><Initialization sourceURL=\"init.mp4\"/>";
    static const char close[] = "</SegmentList></Representation></AdaptationSet></Period></MPD>";
    char media[long_bytes + 1];
    memset(media, 'a', long_bytes);
    media[long_bytes] = 0;
    size_t used = sizeof open - 1;
    memcpy(input, open, used);
    for (int i = 0; i < row_count; ++i) {
        media[long_bytes - 2] = i == 129 ? 'z' : 'a';
        int written = snprintf((char *)input + used, sizeof input - used,
            "<SegmentURL media=\"clip-%s.m4s?key=blue&amp;version=2\" mediaRange=\"%d-%d\"/>",
            media, i * 16, i * 16 + 15);
        if (written <= 0 || (size_t)written >= sizeof input - used)
            return 1;
        used += (size_t)written;
    }
    memcpy(input + used, close, sizeof close - 1);
    used += sizeof close - 1;

    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = token_count, .nesting = depth, .max_depth = 32,
        .scope = bindings, .scope_capacity = 16, .tracks = &track, .track_capacity = 1
    };
    mpd_dash_snapshot snapshot;
    if (mpd_dash_read_snapshot_utf8(input, (int32_t)used, 32, &parse, NULL, &snapshot) != 0 ||
        snapshot.document.track_count != 1)
        return 2;
    for (unsigned route = 0; route < 2; ++route) {
        int failure = run(&snapshot, route);
        if (failure) {
            fprintf(stderr, "DASH SegmentList URL reuse: route %u, check %d\n", route, failure);
            return 3;
        }
        failure = check_window(&snapshot, route != 0);
        if (failure) {
            fprintf(stderr, "DASH SegmentList bounded window: route %u, check %d\n", route, failure);
            return 4;
        }
    }
    if (check_period_references()) {
        fputs("DASH cross-period references differ.\n", stderr);
        return 5;
    }
    if (check_reclaimed_url_offset(&parse)) {
        fputs("DASH reclaimed URL offset reused a stale hash.\n", stderr);
        return 6;
    }
    puts("DASH SegmentList long URLs, bounded windows and cross-period references passed");
    return 0;
}
