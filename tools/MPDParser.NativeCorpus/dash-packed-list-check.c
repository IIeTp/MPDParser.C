#include <stdio.h>
#include <string.h>

#include "mpdparser.h"

enum {
    long_bytes = 16 * 1024,
    max_url = long_bytes + 256,
    declared_rows = 24,
    row_capacity = declared_rows + 8,
    token_count = 128,
    hash_capacity = 64
};

static uint8_t input[max_url * declared_rows], media[long_bytes + 1];
static uint8_t eager_urls[sizeof input], packed_urls[sizeof input], output[max_url];
static uint8_t eager_scratch[5 * max_url], packed_scratch[5 * max_url];
static mpd_xml_token tokens[token_count];
static mpd_xml_resolved names[token_count];
static mpd_xml_name depth[32];
static mpd_xml_binding bindings[16];
static mpd_dash_track tracks[2];
static mpd_dash_plan_segment eager_rows[row_capacity], packed_rows[row_capacity];
static uint32_t eager_hash[hash_capacity], packed_hash[hash_capacity];

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = token_count,
    .nesting = depth, .max_depth = sizeof depth / sizeof *depth,
    .scope = bindings, .scope_capacity = sizeof bindings / sizeof *bindings,
    .tracks = tracks, .track_capacity = sizeof tracks / sizeof *tracks
};

static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd?token=u%2Fv#position";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_capacity, .max_declarations = row_capacity
};

static const mpd_dash_plan_workspace eager = {
    .segments = eager_rows, .segment_capacity = row_capacity,
    .urls = eager_urls, .url_capacity = sizeof eager_urls,
    .scratch = eager_scratch, .scratch_capacity = sizeof eager_scratch
};

static const mpd_dash_plan_workspace packed = {
    .segments = packed_rows, .segment_capacity = row_capacity,
    .urls = packed_urls, .url_capacity = sizeof packed_urls,
    .scratch = packed_scratch, .scratch_capacity = sizeof packed_scratch
};

static const mpd_dash_list_plan_workspace list = {.hash = eager_hash, .hash_capacity = hash_capacity};

#define CHECK(condition)                                                                         \
    do {                                                                                         \
        if (!(condition)) {                                                                      \
            fprintf(stderr, "DASH packed SegmentList check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                            \
        }                                                                                        \
    } while (false)

static int check_url(const mpd_dash_packed_list_plan *plan, mpd_dash_location saved,
    mpd_dash_location expected)
{
    CHECK(saved.first_byte == expected.first_byte && saved.last_byte == expected.last_byte &&
          saved.flags == expected.flags);
    CHECK(mpd_dash_write_packed_list_url_utf8(plan, packed_urls, &saved, NULL, 0) == expected.length);
    CHECK(expected.length >= 0 && expected.length < (int32_t)sizeof output);
    output[expected.length] = 0xff;
    CHECK(mpd_dash_write_packed_list_url_utf8(plan, packed_urls, &saved, output, expected.length) ==
          expected.length);
    CHECK(memcmp(output, eager_urls + expected.offset, (size_t)expected.length) == 0 &&
          output[expected.length] == 0xff);
    if (expected.length != 0) {
        CHECK(mpd_dash_write_packed_list_url_utf8(plan, packed_urls, &saved, output, expected.length - 1) ==
              MPD_DASH_CAPACITY);
        CHECK(mpd_dash_write_packed_list_url_utf8(plan, packed_urls, &saved, NULL, expected.length) ==
              MPD_DASH_INVALID);
    }
    return 0;
}

typedef struct {
    int32_t next, stop_at;
    bool invalid;
} list_visit;

static bool compare_row(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    list_visit *visit = context;
    const mpd_dash_plan_segment *row = eager_rows + position;
    visit->invalid |= position != visit->next++ || row->number != segment->number ||
        row->time != segment->time || row->duration != segment->duration ||
        row->resource.flags != segment->resource.flags || row->resource.first_byte != segment->resource.first_byte ||
        row->resource.last_byte != segment->resource.last_byte || row->resource.length != length ||
        segment->resource.length != length || segment->resource.reserved != 0 ||
        (length > 0 && (!url || memcmp(eager_urls + row->resource.offset, url, (size_t)length) != 0));
    return !visit->invalid && position != visit->stop_at;
}

static int check_result(const mpd_dash_track_plan *reference, const mpd_dash_packed_list_plan *plan)
{
    CHECK(plan->track.kind == reference->kind && plan->track.segment_count == reference->segment_count &&
          plan->track.timescale == reference->timescale &&
          plan->track.presentation_time_offset == reference->presentation_time_offset);
    CHECK(check_url(plan, plan->track.base_url, reference->base_url) == 0);
    CHECK(check_url(plan, plan->track.initialization, reference->initialization) == 0);
    CHECK(check_url(plan, plan->track.media, reference->media) == 0);
    CHECK(check_url(plan, plan->track.index, reference->index) == 0);

    for (int32_t i = 0; i < reference->segment_count; ++i) {
        const mpd_dash_plan_segment a = eager_rows[i], b = packed_rows[i];
        CHECK(a.number == b.number && a.time == b.time && a.duration == b.duration);
        CHECK(plan->max_url_bytes >= a.resource.length);
        CHECK(check_url(plan, b.resource, a.resource) == 0);
    }
    list_visit visit = {.stop_at = -1};
    CHECK(mpd_dash_visit_packed_list_segments_utf8(plan, packed_rows, row_capacity, packed_urls, 0,
          reference->segment_count, output, sizeof output, compare_row, &visit) == reference->segment_count);
    CHECK(!visit.invalid && visit.next == reference->segment_count);
    if (reference->segment_count > 2) {
        visit = (list_visit){.next = 1, .stop_at = 1};
        CHECK(mpd_dash_visit_packed_list_segments_utf8(plan, packed_rows, row_capacity, packed_urls, 1,
              reference->segment_count - 1, output, sizeof output, compare_row, &visit) == 1);
        CHECK(!visit.invalid && visit.next == 2);
    }
    return 0;
}

static int check_small(void)
{
    static const uint8_t text[] =
        "<MPD><BaseURL>../video/</BaseURL><Period><AdaptationSet><SegmentList>"
        "<Initialization sourceURL='init.mp4'/>"
        "<SegmentURL media='INIT.MP4' mediaRange='30-39'/>"
        "<SegmentURL media='init.mp4'/>"
        "<SegmentURL media='part.m4s?k=x&amp;n=1' mediaRange='1-4'/>"
        "<SegmentURL media='other.m4s'/>"
        "<SegmentURL media='./part.m4s?k=x&amp;n=1' mediaRange='1-4'/>"
        "<SegmentURL media='part.m4s?k=x&#38;n=1' mediaRange='5-8'/>"
        "<SegmentURL media='?ticket=%2F'/>"
        "<SegmentURL mediaRange='9-15'/>"
        "<SegmentURL/>"
        "</SegmentList><Representation id='v'/></AdaptationSet>"
        "<AdaptationSet><Representation id='s'/></AdaptationSet></Period></MPD>";
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(text, sizeof text - 1, 16, &parse, NULL, &snapshot) == 0);

    mpd_dash_track_plan reference;
    mpd_dash_packed_list_plan plan;
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &full, &eager, &list, &reference) == 0);
    CHECK(mpd_dash_plan_packed_list_snapshot_track_utf8(&snapshot, 0, &full, &packed,
        packed_hash, hash_capacity, &plan) == 0);
    CHECK(plan.track.segment_count == 6 && check_result(&reference, &plan) == 0);
    static const char uppercase[] = "https://example.test/a/video/INIT.MP4";
    const mpd_dash_location first = eager_rows[0].resource;
    CHECK(first.length == sizeof uppercase - 1 && memcmp(eager_urls + first.offset, uppercase, sizeof uppercase - 1) == 0);
    CHECK(first.flags == MPD_DASH_LOCATION_RANGE && first.first_byte == 30 && first.last_byte == 39);
    CHECK(packed_rows[1].resource.first_byte == 1 && packed_rows[3].resource.first_byte == 5);
    CHECK(mpd_dash_plan_packed_list_snapshot_track_utf8(&snapshot, 1, &full, &packed,
        packed_hash, hash_capacity, &plan) == MPD_DASH_COMPACT_UNSUPPORTED);
    return 0;
}

static int check_long(void)
{
    static const char open[] =
        "<MPD><Period><AdaptationSet><SegmentList><Initialization sourceURL='init.mp4' range='1-4'/>";
    static const char close[] =
        "</SegmentList><Representation id='v'/></AdaptationSet></Period></MPD>";
    memcpy(input, open, sizeof open - 1);
    size_t written = sizeof open - 1;
    memset(media, 'j', long_bytes);
    for (int32_t i = 0; i < declared_rows; ++i) {
        // The two hosts use equal tails and ranges. Some identical URLs recur
        // after another host or another numbered URL has been emitted.
        const char *host = i == 2 || i == 4 ? "alternate.test" : "example.test";
        const int32_t number = i == 2 || i == 3 || i == 4 ? 1 : i;
        const int bytes = snprintf((char *)input + written, sizeof input - written,
            "<SegmentURL media='https://%s/data.m4s?sig=%s&amp;n=%d#sig%%2F' mediaRange='11-19'/>",
            host, (const char *)media, number);
        CHECK(bytes > 0 && (size_t)bytes < sizeof input - written);
        written += (size_t)bytes;
    }
    CHECK(sizeof close <= sizeof input - written);
    memcpy(input + written, close, sizeof close - 1);
    written += sizeof close - 1;

    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(input, (int32_t)written, 32, &parse, NULL, &snapshot) == 0);
    mpd_dash_track_plan reference;
    mpd_dash_packed_list_plan plan;
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &full, &eager, &list, &reference) == 0);
    CHECK(mpd_dash_plan_packed_list_snapshot_track_utf8(&snapshot, 0, &full, &packed,
        packed_hash, hash_capacity, &plan) == 0);
    CHECK(plan.track.segment_count == declared_rows - 2 && check_result(&reference, &plan) == 0);
    CHECK(plan.track.url_bytes > 0 && plan.track.url_bytes < reference.url_bytes / 3);

    mpd_dash_plan_workspace tight = packed;
    tight.url_capacity = plan.track.url_bytes - 1;
    CHECK(mpd_dash_plan_packed_list_snapshot_track_utf8(&snapshot, 0, &full, &tight,
        packed_hash, hash_capacity, &plan) == MPD_DASH_CAPACITY);
    ++tight.url_capacity;
    CHECK(mpd_dash_plan_packed_list_snapshot_track_utf8(&snapshot, 0, &full, &tight,
        packed_hash, hash_capacity, &plan) == 0);
    CHECK(check_result(&reference, &plan) == 0);

    mpd_dash_plan_options window = full;
    window.first = 3;
    window.last = 7;
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, &window, &eager, &list, &reference) == 0);
    CHECK(mpd_dash_plan_packed_list_snapshot_track_utf8(&snapshot, 0, &window, &packed,
        packed_hash, 16, &plan) == 0);
    CHECK(plan.track.segment_count == 5 && packed_rows[0].number == 3 && packed_rows[4].number == 7);
    memset(input, 0x5c, written);
    memset(tokens, 0x5c, sizeof tokens);
    memset(names, 0x5c, sizeof names);
    memset(packed_scratch, 0x5c, sizeof packed_scratch);
    memset(packed_hash, 0x5c, sizeof packed_hash);
    CHECK(check_result(&reference, &plan) == 0);
    return 0;
}

int main(void)
{
    if (check_small() || check_long())
        return 1;
    puts("DASH packed SegmentList URL, range, window and owned storage checks passed");
    return 0;
}
