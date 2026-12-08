#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { row_count = 97, row_limit = 128, hash_capacity = 2 * row_limit, url_bytes = 16384 };
enum list_fault { no_fault, valid_range, late_repeat, late_mismatch };

static uint8_t input[url_bytes], reference_urls[url_bytes], affine_urls[2048];
static uint8_t scratch[5 * 512], output[512];
static mpd_xml_token tokens[512];
static mpd_xml_resolved names[512];
static mpd_xml_name depth[16];
static mpd_xml_binding bindings[12];
static mpd_dash_track tracks[2];
static mpd_dash_plan_segment reference_rows[row_limit];
static uint32_t hash[hash_capacity];

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = sizeof tokens / sizeof *tokens,
    .nesting = depth, .max_depth = sizeof depth / sizeof *depth,
    .scope = bindings, .scope_capacity = sizeof bindings / sizeof *bindings,
    .tracks = tracks, .track_capacity = sizeof tracks / sizeof *tracks
};
static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd?token=u%2Fv#position";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_limit, .max_declarations = row_limit
};
static const mpd_dash_plan_workspace build = {
    .urls = affine_urls, .url_capacity = sizeof affine_urls,
    .scratch = scratch, .scratch_capacity = sizeof scratch
};

#define CHECK(condition)                                                                      \
    do {                                                                                      \
        if (!(condition)) {                                                                   \
            fprintf(stderr, "DASH affine list check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                         \
        }                                                                                     \
    } while (false)

static int make_snapshot(mpd_dash_snapshot *snapshot, bool descending, enum list_fault fault)
{
    static const char header[] =
        "<MPD><Period><AdaptationSet><SegmentList>"
        "<Initialization sourceURL='../media/init.m4s' range='0-31'/>";
    static const char footer[] =
        "</SegmentList><Representation id='list'/></AdaptationSet>"
        "<AdaptationSet><Representation id='single'/></AdaptationSet></Period></MPD>";
    memcpy(input, header, sizeof header - 1);
    size_t size = sizeof header - 1;
    for (int32_t i = 0; i < row_count; ++i) {
        int32_t ordinal = fault == late_repeat && i == row_count - 1 ? i - 1 : i;
        int32_t value = descending ? 120 - ordinal : 19 + 3 * ordinal;
        const char *escape = (i & 1) ? "&#38;" : "&amp;";
        const char *fragment = fault == late_mismatch && i == row_count - 1 ? "#different" : "#track";
        const char *range = fault == valid_range && i == row_count - 1 ? " mediaRange='32-63'" : "";
        const char *format = descending
            ? "<SegmentURL media='../media/%06d.m4s?q=a%%2F%06d%sexp=456%s'%s/>"
            : "<SegmentURL media='../media/%d.m4s?q=a%%2F%d%sexp=456%s'%s/>";
        int written = snprintf((char *)input + size, sizeof input - size, format,
            (int)value, (int)value, escape, fragment, range);
        CHECK(written > 0 && (size_t)written < sizeof input - size);
        size += (size_t)written;
    }
    CHECK(sizeof footer <= sizeof input - size);
    memcpy(input + size, footer, sizeof footer);
    size += sizeof footer - 1;
    CHECK(mpd_dash_read_snapshot_utf8(input, (int32_t)size, 16, &parse, NULL, snapshot) == 0);
    CHECK(snapshot->document.track_count == 2);
    return 0;
}

static int reference_plan(const mpd_dash_snapshot *snapshot, const mpd_dash_plan_options *options,
    mpd_dash_track_plan *reference)
{
    mpd_dash_plan_workspace work = build;
    work.segments = reference_rows;
    work.segment_capacity = row_limit;
    work.urls = reference_urls;
    work.url_capacity = sizeof reference_urls;
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = hash_capacity};
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, 0, options, &work, &list, reference) == 0);
    return 0;
}

typedef struct {
    int32_t next, stop_at;
    bool length_only, invalid;
} list_visit;

static bool matching_row(int32_t position, const mpd_dash_plan_segment *saved, const uint8_t *url,
    int32_t length, bool length_only)
{
    const mpd_dash_plan_segment *expected = reference_rows + position;
    return saved->number == expected->number && saved->time == expected->time &&
        saved->duration == expected->duration && length == expected->resource.length &&
        saved->resource.offset == 0 && saved->resource.length == length && saved->resource.reserved == 0 &&
        saved->resource.flags == expected->resource.flags &&
        saved->resource.first_byte == expected->resource.first_byte &&
        saved->resource.last_byte == expected->resource.last_byte &&
        (length_only || (url && memcmp(url, reference_urls + expected->resource.offset, (size_t)length) == 0));
}

static bool visit(void *context, int32_t position, const mpd_dash_plan_segment *segment, const uint8_t *url,
    int32_t length)
{
    list_visit *state = context;
    state->invalid = position != state->next++ || !matching_row(position, segment, url, length, state->length_only) ||
        (state->length_only && url != NULL);
    return !state->invalid && position != state->stop_at;
}

static bool matching_location(mpd_dash_location actual, mpd_dash_location expected)
{
    return actual.length == expected.length && actual.flags == expected.flags &&
        actual.first_byte == expected.first_byte && actual.last_byte == expected.last_byte &&
        memcmp(affine_urls + actual.offset, reference_urls + expected.offset, (size_t)actual.length) == 0;
}

static int check_result(const mpd_dash_affine_list_plan *plan, const mpd_dash_track_plan *reference)
{
    const int32_t count = reference->segment_count;
    CHECK(plan->track.segment_count == count && plan->track.kind == reference->kind &&
        plan->track.timescale == reference->timescale &&
        plan->track.presentation_time_offset == reference->presentation_time_offset);
    CHECK(plan->recipe_offset >= 0 && plan->recipe_bytes > 0 && plan->recipe_offset <= plan->track.url_bytes &&
        plan->recipe_bytes <= plan->track.url_bytes - plan->recipe_offset);
    CHECK(matching_location(plan->track.base_url, reference->base_url));
    CHECK(matching_location(plan->track.initialization, reference->initialization));
    CHECK(matching_location(plan->track.media, reference->media));
    CHECK(matching_location(plan->track.index, reference->index));

    mpd_dash_plan_segment segment;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t expected = reference_rows[i].resource.length;
        CHECK(expected > 0 && expected < (int32_t)sizeof output && plan->max_url_bytes >= expected);
        output[expected] = 0xff;
        const int32_t length = mpd_dash_affine_list_segment_utf8(plan, affine_urls, i, output, expected, &segment);
        CHECK(matching_row(i, &segment, output, length, false) && output[expected] == 0xff);
        CHECK(mpd_dash_affine_list_segment_utf8(plan, affine_urls, i, NULL, 0, &segment) == expected &&
            matching_row(i, &segment, NULL, expected, true));
    }
    CHECK(mpd_dash_affine_list_segment_utf8(plan, affine_urls, -1, output, sizeof output, &segment) == MPD_DASH_INVALID);
    CHECK(mpd_dash_affine_list_segment_utf8(plan, affine_urls, count, output, sizeof output, &segment) == MPD_DASH_INVALID);
    CHECK(mpd_dash_affine_list_segment_utf8(plan, affine_urls, 0, output,
        reference_rows[0].resource.length - 1, &segment) == MPD_DASH_CAPACITY);

    list_visit state = {.next = 1, .stop_at = -1};
    CHECK(mpd_dash_visit_affine_list_segments_utf8(plan, affine_urls, 1, count - 1, output, sizeof output,
        visit, &state) == count - 1 && !state.invalid && state.next == count);
    state = (list_visit){.next = 1, .stop_at = 2, .length_only = true};
    CHECK(mpd_dash_visit_affine_list_segments_utf8(plan, affine_urls, 1, count - 1, NULL, 0,
        visit, &state) == 2 && !state.invalid && state.next == 3);
    CHECK(mpd_dash_visit_affine_list_segments_utf8(plan, affine_urls, count, 0, NULL, 0, visit, &state) == 0);
    CHECK(mpd_dash_visit_affine_list_segments_utf8(plan, affine_urls, count, 1, NULL, 0, visit, &state) == MPD_DASH_INVALID);

    mpd_dash_affine_list_plan malformed = *plan;
    malformed.recipe_offset = malformed.track.url_bytes;
    CHECK(mpd_dash_affine_list_segment_utf8(&malformed, affine_urls, 0, output, sizeof output, &segment) ==
        MPD_DASH_INVALID);
    memset(affine_urls + plan->recipe_offset, 0, (size_t)plan->recipe_bytes);
    CHECK(mpd_dash_affine_list_segment_utf8(plan, affine_urls, 0, output, sizeof output, &segment) ==
        MPD_DASH_INVALID);
    return 0;
}

static int accepted(bool descending, bool windowed)
{
    mpd_dash_snapshot snapshot;
    CHECK(make_snapshot(&snapshot, descending, no_fault) == 0);
    mpd_dash_plan_options options = full;
    if (windowed) {
        options.first = 19;
        options.last = 69;
    }
    mpd_dash_track_plan reference;
    CHECK(reference_plan(&snapshot, &options, &reference) == 0);
    CHECK(reference.segment_count == (windowed ? 51 : row_count));

    mpd_dash_affine_list_plan plan;
    CHECK(mpd_dash_plan_affine_list_snapshot_track_utf8(&snapshot, 0, &options, &build, &plan) == 0);
    CHECK(plan.first_number == (windowed ? 19 : 1));
    CHECK(plan.track.url_bytes < reference.url_bytes);

    memset(input, 0x5c, sizeof input);
    memset(tokens, 0x5c, sizeof tokens);
    memset(names, 0x5c, sizeof names);
    memset(scratch, 0x5c, sizeof scratch);
    return check_result(&plan, &reference);
}

static int rejected(enum list_fault fault, int32_t expected_count)
{
    mpd_dash_snapshot snapshot;
    CHECK(make_snapshot(&snapshot, false, fault) == 0);
    mpd_dash_affine_list_plan plan;
    CHECK(mpd_dash_plan_affine_list_snapshot_track_utf8(&snapshot, 0, &full, &build, &plan) ==
        MPD_DASH_COMPACT_UNSUPPORTED);
    mpd_dash_track_plan reference;
    CHECK(reference_plan(&snapshot, &full, &reference) == 0);
    CHECK(reference.segment_count == expected_count);
    if (fault == valid_range) {
        const mpd_dash_location range = reference_rows[expected_count - 1].resource;
        CHECK(range.flags == MPD_DASH_LOCATION_RANGE && range.first_byte == 32 && range.last_byte == 63);
    }
    return 0;
}

int main(void)
{
    CHECK(accepted(false, false) == 0);
    CHECK(accepted(false, true) == 0);
    CHECK(accepted(true, false) == 0);
    CHECK(accepted(true, true) == 0);
    CHECK(rejected(valid_range, row_count) == 0);
    CHECK(rejected(late_repeat, row_count - 1) == 0);
    CHECK(rejected(late_mismatch, row_count) == 0);

    mpd_dash_snapshot snapshot;
    CHECK(make_snapshot(&snapshot, false, no_fault) == 0);
    mpd_dash_affine_list_plan plan;
    CHECK(mpd_dash_plan_affine_list_snapshot_track_utf8(&snapshot, 1, &full, &build, &plan) ==
        MPD_DASH_COMPACT_UNSUPPORTED);
    puts("DASH affine list URLs, windows, rejection and owned storage passed");
    return 0;
}
