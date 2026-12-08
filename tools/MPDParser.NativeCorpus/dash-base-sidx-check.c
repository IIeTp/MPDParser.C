#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "mpdparser.h"
#include "media-c/mpd_media.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "DASH SegmentBase index check failed at %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (false)

static mpd_xml_token tokens[1024];
static mpd_xml_resolved names[1024];
static mpd_xml_name depth[32];
static mpd_xml_binding bindings[40];
static mpd_dash_track tracks[32];
static mpd_dash_plan_segment rows[4];
static mpd_sidx_entry entries[4];
static uint8_t input[32768], urls[4096], scratch[5 * 1024];

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = 1024,
    .nesting = depth, .max_depth = 32, .scope = bindings, .scope_capacity = 40,
    .tracks = tracks, .track_capacity = 32,
};

static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = 3, .max_declarations = 16,
};

static const mpd_dash_plan_workspace output = {
    .urls = urls, .url_capacity = sizeof urls, .scratch = scratch, .scratch_capacity = sizeof scratch,
};

static bool url_is(mpd_dash_location location, const char *expected)
{
    const int32_t length = (int32_t)strlen(expected);
    return length == location.length && location.offset >= 0 && location.offset <= (int32_t)sizeof urls - length &&
        memcmp(urls + location.offset, expected, (size_t)length) == 0;
}

static void put32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)(value >> 16);
    bytes[2] = (uint8_t)(value >> 8);
    bytes[3] = (uint8_t)value;
}

static int32_t write_index(uint8_t *sidx, bool version1)
{
    const int32_t header_bytes = version1 ? 40 : 32;
    const int32_t box_size = header_bytes + 3 * 12;
    memset(sidx, 0, (size_t)box_size);
    put32(sidx, (uint32_t)box_size);
    memcpy(sidx + 4, "sidx", 4);
    sidx[8] = version1;
    put32(sidx + 16, 90);
    put32(sidx + (version1 ? 24 : 20), 9);
    put32(sidx + (version1 ? 32 : 24), 13);
    sidx[header_bytes - 1] = 3;
    for (int32_t i = 0; i < 3; ++i) {
        put32(sidx + header_bytes + 12 * i, 10 * (uint32_t)(i + 1));
        put32(sidx + header_bytes + 12 * i + 4, i == 0 ? 99 : 100 * (uint32_t)(i + 1));
    }
    return box_size;
}

static int check_synthetic(void)
{
    static const uint8_t manifest[] =
        "<MPD><Period><SegmentBase timescale='1000' indexRange='100-175'><Initialization range='0-99'/></SegmentBase>"
        "<AdaptationSet><SegmentBase presentationTimeOffset='75'/>"
        "<Representation id='video'><BaseURL>video.mp4</BaseURL><SegmentBase/></Representation>"
        "<Representation id='external'><BaseURL>video.mp4</BaseURL><SegmentBase indexRange='4-9'>"
        "<RepresentationIndex sourceURL='external.sidx' range='25-99'/></SegmentBase></Representation>"
        "</AdaptationSet></Period></MPD>";
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(manifest, sizeof manifest - 1, 128, &parse, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 2);
    mpd_dash_track_plan base;
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &full, &output, NULL, &base) == 0);
    CHECK(base.kind == MPD_DASH_ADDRESS_BASE && base.segment_count == 0);
    CHECK(base.timescale == 1000 && base.presentation_time_offset == 75);
    CHECK(url_is(base.media, "https://example.test/a/b/video.mp4"));
    CHECK(url_is(base.index, "https://example.test/a/b/video.mp4") && base.index.first_byte == 100 && base.index.last_byte == 175);
    CHECK(url_is(base.initialization, "https://example.test/a/b/video.mp4") && base.initialization.first_byte == 0 &&
        base.initialization.last_byte == 99 && base.initialization.flags == MPD_DASH_LOCATION_RANGE);

    // The full response starts earlier and contains a separate valid SIDX.
    // The declared range begins after it, with a free box before its own SIDX.
    uint8_t bytes[192] = {0};
    CHECK(write_index(bytes, false) == 68);
    put32(bytes + 68, 8);
    memcpy(bytes + 72, "free", 4);
    CHECK(write_index(bytes + 76, false) == 68);
    mpd_dash_track_plan result;
    mpd_dash_plan_options window = full;
    window.first = 2;
    window.last = 3;
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes, 144, 32, &window,
        entries, 4, rows, 4, &result) == MPD_INDEX_SUCCESS);
    CHECK(result.kind == MPD_DASH_ADDRESS_BASE && result.segment_count == 2);
    CHECK(result.timescale == 9000 && result.presentation_time_offset == 675);
    CHECK(result.url_bytes == base.url_bytes && result.initialization.offset == base.initialization.offset &&
        result.initialization.first_byte == 0 && result.initialization.last_byte == 99 && result.index.first_byte == 100);
    CHECK(rows[0].number == 2 && rows[0].time == 10800 && rows[0].duration == 20000);
    CHECK(rows[1].number == 3 && rows[1].time == 30800 && rows[1].duration == 30000);
    CHECK(rows[0].resource.first_byte == 199 && rows[0].resource.last_byte == 218 &&
        rows[1].resource.first_byte == 219 && rows[1].resource.last_byte == 248);
    CHECK(rows[0].resource.flags == MPD_DASH_LOCATION_RANGE && url_is(rows[0].resource, "https://example.test/a/b/video.mp4"));

    result.segment_count = 77;
    rows[0].time = 777;
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes + 68, 75, 100, &window,
        entries, 4, rows, 4, &result) == MPD_INDEX_MISSING);
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes + 68, 76, 100, &window,
        entries, 2, rows, 4, &result) == MPD_INDEX_CAPACITY);
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes + 68, 76, 100, &window,
        entries, 4, rows, 1, &result) == MPD_INDEX_CAPACITY);
    bytes[76 + 32] = 0x80;
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes + 68, 76, 100, &window,
        entries, 4, rows, 4, &result) == MPD_INDEX_UNSUPPORTED);
    CHECK(result.segment_count == 77 && rows[0].time == 777);

    CHECK(write_index(bytes, true) == 76);
    base.index.last_byte = 175;
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes, 76, 100, &window,
        entries, 4, rows, 4, &result) == MPD_INDEX_SUCCESS);
    CHECK(rows[0].time == 10800 && rows[0].resource.first_byte == 199);

    base.timescale = INT64_MAX;
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes, 76, 100, &window,
        entries, 4, rows, 4, &result) == MPD_INDEX_LIMIT);

    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 1, &full, &output, NULL, &base) == 0);
    CHECK(url_is(base.index, "https://example.test/a/b/external.sidx") && base.index.first_byte == 25 && base.index.last_byte == 99);
    CHECK(mpd_dash_complete_segment_base_sidx_utf8(&base, urls, bytes, 76, 25, &window,
        entries, 4, rows, 4, &result) == MPD_INDEX_UNSUPPORTED);
    return 0;
}

static int check_manifest_dependency(const char *path)
{
    FILE *file = fopen(path, "rb");
    CHECK(file != NULL);
    const size_t length = fread(input, 1, sizeof input, file);
    const bool success = feof(file) && !ferror(file);
    fclose(file);
    CHECK(length > 0 && success);
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(input, (int32_t)length, 1024, &parse, NULL, &snapshot) == 0);
    int32_t count = 0;
    for (int32_t i = 0; i < snapshot.document.track_count; ++i) {
        const mpd_dash_track track = snapshot.tracks[i];
        mpd_dash_addressing addressing;
        CHECK(mpd_dash_select_addressing_utf8(snapshot.document.source, snapshot.document.source_length,
            snapshot.tokens, snapshot.names, snapshot.document.token_count, track.period, track.adaptation,
            track.representation, &addressing) == 0);
        if (addressing.kind != MPD_DASH_ADDRESS_BASE)
            continue;

        mpd_dash_track_plan plan, untouched = {.segment_count = 42};
        CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, i, &full, &output, NULL, &plan) == 0);
        CHECK(plan.index.length > 0 && plan.index.flags == MPD_DASH_LOCATION_RANGE);
        CHECK(mpd_dash_complete_segment_base_sidx_utf8(&plan, urls, NULL, 0, 0, &full,
            entries, 4, rows, 4, &untouched) == MPD_INDEX_MISSING);
        CHECK(untouched.segment_count == 42);
        printf("%s\t%d\t%.*s\t%" PRId64 "\t%" PRId64 "\n", path, i, plan.index.length,
            (const char *)urls + plan.index.offset, plan.index.first_byte, plan.index.last_byte);
        ++count;
    }
    CHECK(count > 0);
    return 0;
}

int main(int argc, char **argv)
{
    if (check_synthetic() != 0)
        return 1;
    for (int i = 1; i < argc; ++i) {
        if (check_manifest_dependency(argv[i]) != 0)
            return 1;
    }
    puts("DASH SegmentBase SIDX metadata, absolute ranges, timing, and dependency checks passed");
    return 0;
}
