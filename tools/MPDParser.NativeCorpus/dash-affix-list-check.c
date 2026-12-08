#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { row_capacity = 8, max_url = 66000, url_capacity = 3 * max_url };
static_assert(sizeof(mpd_dash_list_url) == 12);

static mpd_xml_token tokens[64];
static mpd_xml_resolved names[64];
static mpd_xml_name depth[16];
static mpd_xml_binding bindings[12];
static mpd_dash_track tracks[1];
static mpd_dash_plan_segment expanded_rows[row_capacity];
static mpd_dash_list_url compact_rows[row_capacity];
static mpd_dash_list_range ranges[row_capacity];
static uint32_t hash[2 * row_capacity];
static uint8_t input[url_capacity], expanded_urls[url_capacity], urls[url_capacity];
static uint8_t scratch[5 * max_url], output[max_url];
static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd";

static const mpd_dash_workspace parse = {
    .tokens = tokens, .names = names, .token_capacity = sizeof tokens / sizeof *tokens,
    .nesting = depth, .max_depth = sizeof depth / sizeof *depth,
    .scope = bindings, .scope_capacity = sizeof bindings / sizeof *bindings,
    .tracks = tracks, .track_capacity = sizeof tracks / sizeof *tracks
};
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_capacity, .max_declarations = row_capacity
};
static const mpd_dash_plan_workspace work = {
    .urls = urls, .url_capacity = sizeof urls, .scratch = scratch, .scratch_capacity = sizeof scratch
};
static const mpd_dash_compact_list_workspace compact = {
    .rows = compact_rows, .ranges = ranges, .row_capacity = row_capacity
};

#define CHECK(condition)                                                                  \
    do {                                                                                  \
        if (!(condition)) {                                                               \
            fprintf(stderr, "DASH affix list check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                     \
        }                                                                                 \
    } while (false)

static bool matching_row(const mpd_dash_plan_segment *actual, const mpd_dash_plan_segment *expected,
    const uint8_t *url, int32_t length)
{
    return actual->number == expected->number && actual->time == expected->time &&
        actual->duration == expected->duration && length == expected->resource.length &&
        actual->resource.flags == expected->resource.flags &&
        actual->resource.first_byte == expected->resource.first_byte &&
        actual->resource.last_byte == expected->resource.last_byte &&
        (length == 0 || (url && memcmp(url, expanded_urls + expected->resource.offset, (size_t)length) == 0));
}

typedef struct {
    int32_t next;
    bool invalid;
} list_visit;

static bool visit(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    list_visit *state = context;
    state->invalid = position != state->next++ || segment->resource.length != length ||
        segment->resource.reserved != 0 || !matching_row(segment, expanded_rows + position, url, length);
    return !state->invalid;
}

static int build_list(const mpd_dash_plan_options *options, int32_t length, int32_t count,
    mpd_dash_compact_list_plan *plan)
{
    mpd_dash_snapshot snapshot;
    CHECK(mpd_dash_read_snapshot_utf8(input, length, 16, &parse, NULL, &snapshot) == 0);
    mpd_dash_plan_workspace expanded = work;
    expanded.urls = expanded_urls;
    expanded.segments = expanded_rows;
    expanded.segment_capacity = row_capacity;
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = 2 * row_capacity};
    mpd_dash_track_plan reference;
    CHECK(mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot, 0, options, &expanded, &list, &reference) == 0);
    CHECK(reference.segment_count == count);

    mpd_dash_compact_list_plan original;
    CHECK(mpd_dash_plan_compact_list_snapshot_track_utf8(&snapshot, 0, options, &work, &compact,
        hash, 2 * row_capacity, &original) == 0);
    CHECK(mpd_dash_plan_affix_list_snapshot_track_utf8(&snapshot, 0, options, &work, &compact,
        hash, 2 * row_capacity, plan) == 0);
    CHECK(plan->packed.track.segment_count == count && plan->first_number == (options->first ? options->first : 1));
    CHECK(plan->packed.track.url_bytes < original.packed.track.url_bytes);

    // The compact plan owns all bytes needed for point lookup and visiting.
    memset(input, 0x5c, (size_t)length);
    memset(tokens, 0x5c, sizeof tokens);
    memset(scratch, 0x5c, sizeof scratch);
    memset(hash, 0x5c, sizeof hash);

    for (int32_t i = 0; i < count; ++i) {
        mpd_dash_plan_segment row;
        CHECK(mpd_dash_compact_list_segment(plan, &compact, i, &row) == 0);
        const int32_t size = expanded_rows[i].resource.length;
        CHECK(mpd_dash_write_packed_list_url_utf8(&plan->packed, urls, &row.resource, NULL, 0) == size);
        CHECK(mpd_dash_write_packed_list_url_utf8(&plan->packed, urls, &row.resource, output, size - 1) ==
            MPD_DASH_CAPACITY);
        CHECK(mpd_dash_write_packed_list_url_utf8(&plan->packed, urls, &row.resource, output, size) == size);
        CHECK(matching_row(&row, expanded_rows + i, output, size));
    }

    list_visit state = {0};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(plan, &compact, urls, 0, count, output, sizeof output,
        visit, &state) == count);
    CHECK(!state.invalid && state.next == count);
    state = (list_visit){.next = count - 1};
    CHECK(mpd_dash_visit_compact_list_segments_utf8(plan, &compact, urls, count - 1, 1, output, sizeof output,
        visit, &state) == 1);
    CHECK(!state.invalid && state.next == count);

    mpd_dash_location malformed = {.reserved = UINT32_C(0x80000000)};
    CHECK(mpd_dash_write_packed_list_url_utf8(&plan->packed, urls, &malformed, NULL, 0) == MPD_DASH_INVALID);
    malformed.reserved = UINT32_C(0xffffffff);
    CHECK(mpd_dash_write_packed_list_url_utf8(&plan->packed, urls, &malformed, NULL, 0) == MPD_DASH_INVALID);
    return 0;
}

int main(void)
{
    static const char document[] =
        "<MPD><Period><AdaptationSet><SegmentList>"
        "<Initialization sourceURL='init.m4s' range='0-1'/>"
        "<SegmentURL media='../video/abcXYZ-end.m4s?auth=a%2F0&amp;exp=123#track' mediaRange='1-4'/>"
        "<SegmentURL media='../video/abc-end.m4s?auth=a%2F0&amp;exp=123#track'/>"
        "<SegmentURL media='../video/abd-end.m4s?auth=a%2F0&amp;exp=123#track'/>"
        "<SegmentURL media='../video/./abc-end.m4s?auth=a%2F0&#38;exp=123#track'/>"
        "<SegmentURL media='../video/abc-end.m4s?auth=a%2F0&amp;exp=123#track' mediaRange='1-4'/>"
        "<SegmentURL media='../video/abc-end.m4s?auth=a%2F0&amp;exp=123#track' mediaRange='1-4'/>"
        "<SegmentURL media='../video/abcXYZ-end.m4s?auth=a%2F0&amp;exp=123#other'/>"
        "</SegmentList><Representation id='r'/></AdaptationSet></Period></MPD>";
    memcpy(input, document, sizeof document);
    mpd_dash_compact_list_plan plan;
    CHECK(build_list(&full, sizeof document - 1, 5, &plan) == 0);
    CHECK(compact_rows[1].length == 0 && compact_rows[1].prefix_bytes > INT32_MAX);
    CHECK(compact_rows[2].length == 1 && compact_rows[2].prefix_bytes > INT32_MAX);
    CHECK(compact_rows[4].prefix_bytes <= INT32_MAX);

    memcpy(input, document, sizeof document);
    mpd_dash_plan_options window = full;
    window.first = 2;
    window.last = 4;
    CHECK(build_list(&window, sizeof document - 1, 3, &plan) == 0);

    // A row sharing more than 16 bits of prefix keeps the full-width encoding.
    // Shorter rows can still share this long anchor's suffix.
    const char *start = "<MPD><Period><AdaptationSet><SegmentList><SegmentURL media='../video/";
    const char *next = ".m4s?exp=123#track'/><SegmentURL media='../video/";
    const char *end = ".m4s?exp=123#track'/></SegmentList><Representation id='r'/></AdaptationSet></Period></MPD>";
    size_t used = strlen(start);
    memcpy(input, start, used);
    for (uint8_t kind = 'a'; kind <= 'b'; ++kind) {
        memset(input + used, 'p', 65536);
        used += 65536;
        input[used++] = kind;
        memcpy(input + used, next, strlen(next));
        used += strlen(next);
    }
    input[used++] = 'z';
    memcpy(input + used, end, strlen(end));
    used += strlen(end);
    CHECK(build_list(&full, (int32_t)used, 3, &plan) == 0);
    CHECK(compact_rows[1].prefix_bytes > UINT16_MAX && compact_rows[1].prefix_bytes <= INT32_MAX);
    CHECK(compact_rows[2].prefix_bytes > INT32_MAX);
    puts("DASH affix list checks passed");
    return 0;
}
