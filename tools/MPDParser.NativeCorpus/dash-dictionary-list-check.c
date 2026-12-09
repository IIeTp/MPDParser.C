#include "mpdparser.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

enum { dictionary_limit = 256, max_rows = 2 * (dictionary_limit + 1), hash_slots = 2048 };
static uint8_t document[max_rows * 96], input[MPD_DASH_STREAM_INITIAL_INPUT], projected[4096];
static uint8_t ordinary_urls[32768], dictionary_urls[32768], scratch[5120];
static mpd_dash_list_url ordinary_rows[max_rows];
static uint8_t dictionary_rows[max_rows];
static mpd_dash_list_url dictionary_entries[dictionary_limit];
static mpd_dash_list_range ordinary_ranges[max_rows], dictionary_ranges[max_rows];
static uint32_t hash[hash_slots];
static mpd_dash_stream_list_run runs[2];
static mpd_xml_token tokens[64];
static mpd_xml_resolved names[64];
static mpd_xml_binding namespaces[16];
static mpd_xml_name depth[16];
static mpd_dash_track tracks[2];

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "DASH dictionary check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                           \
        }                                                                       \
    } while (false)

static int32_t read_at(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    const int32_t length = *(const int32_t *)context;
    if (offset < 0 || offset > length || capacity < 0)
        return -1;
    const int32_t left = length - offset;
    const int32_t count = left < capacity ? left : capacity;
    memcpy(destination, document + offset, (size_t)count);
    return count;
}

static int32_t build_document(int32_t unique)
{
    int32_t position = snprintf((char *)document, sizeof document, "<MPD><Period><AdaptationSet><SegmentList>");
    for (int32_t i = 0; i < unique * 2; ++i) {
        const int32_t id = i / 2;
        const int64_t first = INT64_C(0x10000000000) + 71 * id;
        if (id % 7 == 0)
            position += snprintf((char *)document + position, sizeof document - (size_t)position,
                "<SegmentURL media=\"part-%03d.m4s\"/>", id);
        else
            position += snprintf((char *)document + position, sizeof document - (size_t)position,
                "<SegmentURL media=\"part-%03d.m4s\" mediaRange=\"%" PRId64 "-%" PRId64 "\"/>", id, first, first + id);
    }
    position += snprintf((char *)document + position, sizeof document - (size_t)position,
        "</SegmentList><Representation id='video'/></AdaptationSet></Period></MPD>");
    return position;
}

typedef struct {
    int32_t first;
    bool matches;
} visit_state;

static bool check_visit(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    visit_state *state = context;
    const int32_t id = state->first + position - 1;
    char expected[80];
    const int32_t bytes = snprintf(expected, sizeof expected, "https://example.test/a/part-%03d.m4s", id);
    const bool ranged = id % 7 != 0;
    const int64_t first = INT64_C(0x10000000000) + 71 * id;
    state->matches = segment->number == (int64_t)id + 1 && length == bytes &&
        memcmp(url, expected, (size_t)bytes) == 0 && segment->resource.flags == (ranged ? MPD_DASH_LOCATION_RANGE : 0) &&
        (!ranged || (segment->resource.first_byte == first && segment->resource.last_byte == first + id));
    return state->matches;
}

static int check_plan(int32_t unique, int32_t first, int32_t last)
{
    static const uint8_t base[] = "https://example.test/a/mpd.mpd";
    int32_t length = build_document(unique);
    CHECK(length > 0 && (size_t)length < sizeof document);
    const mpd_dash_source source = {.read_at = read_at, .context = &length, .length = length};
    const mpd_dash_stream_workspace storage = {.input = input, .input_capacity = sizeof input,
        .xml = projected, .xml_capacity = sizeof projected, .runs = runs, .run_capacity = 2};
    const mpd_dash_workspace parse = {.tokens = tokens, .names = names, .token_capacity = 64,
        .scope = namespaces, .scope_capacity = 16, .nesting = depth, .max_depth = 16,
        .tracks = tracks, .track_capacity = 2};
    mpd_dash_stream_snapshot snapshot;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, max_rows, &storage, &parse, &snapshot) == 0);
    CHECK(snapshot.run_count == 1 && snapshot.runs[0].rows == unique * 2);
    const mpd_dash_plan_options options = {.effective_url = base, .effective_url_length = sizeof base - 1,
        .first = first, .last = last, .max_references = max_rows, .max_declarations = max_rows};
    const mpd_dash_compact_list_workspace standard = {.rows = ordinary_rows, .ranges = ordinary_ranges,
        .row_capacity = max_rows};
    mpd_dash_dictionary_list_workspace compact = {.ordinals = dictionary_rows, .urls = dictionary_entries,
        .ranges = dictionary_ranges, .row_capacity = max_rows, .url_capacity = dictionary_limit};
    mpd_dash_plan_workspace ordinary = {.urls = ordinary_urls, .url_capacity = sizeof ordinary_urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch};
    mpd_dash_plan_workspace dictionary = ordinary;
    dictionary.urls = dictionary_urls;
    mpd_dash_compact_list_plan old;
    mpd_dash_dictionary_list_plan plan;
    const int32_t count = last ? last - first + 1 : unique;
    const int32_t status = mpd_dash_plan_stream_dictionary_list_track_utf8(&snapshot, 0, &options, &dictionary, &compact,
        hash, hash_slots, 12, true, input, sizeof input, &plan);
    if (unique > dictionary_limit) {
        CHECK(status == MPD_DASH_COMPACT_UNSUPPORTED);
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &ordinary, &standard,
            hash, hash_slots, 12, true, input, sizeof input, &old) == 0 && old.packed.track.segment_count == count);
        return 0;
    }
    CHECK(status == 0);
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &ordinary, &standard,
        hash, hash_slots, 12, true, input, sizeof input, &old) == 0);
    CHECK(plan.list.packed.track.segment_count == count && old.packed.track.segment_count == count);
    memset(input, 0xa5, sizeof input);
    for (int32_t row = 0; row < count; ++row) {
        mpd_dash_plan_segment a, b;
        CHECK(mpd_dash_compact_list_segment(&old, &standard, row, &a) == 0);
        CHECK(mpd_dash_dictionary_list_segment(&plan, &compact, row, &b) == 0);
        CHECK(a.number == b.number && a.resource.flags == b.resource.flags &&
            a.resource.first_byte == b.resource.first_byte && a.resource.last_byte == b.resource.last_byte);
        uint8_t first_url[128], second_url[128];
        const int32_t n = mpd_dash_write_packed_list_url_utf8(&old.packed, ordinary_urls, &a.resource,
            first_url, sizeof first_url);
        CHECK(n > 0 && mpd_dash_write_packed_list_url_utf8(&plan.list.packed, dictionary_urls, &b.resource,
            second_url, sizeof second_url) == n && memcmp(first_url, second_url, (size_t)n) == 0);
    }
    visit_state visited = {.first = first ? first : 1, .matches = true};
    uint8_t visit_url[128];
    CHECK(mpd_dash_visit_dictionary_list_segments_utf8(&plan, &compact, dictionary_urls, 0, count,
        visit_url, sizeof visit_url, check_visit, &visited) == count && visited.matches);
    if (last) {
        const uint8_t ordinal = dictionary_rows[0];
        dictionary_rows[0] = 255;
        mpd_dash_plan_segment segment;
        CHECK(mpd_dash_dictionary_list_segment(&plan, &compact, 0, &segment) == MPD_DASH_INVALID);
        CHECK(mpd_dash_visit_dictionary_list_segments_utf8(&plan, &compact, dictionary_urls, 0, count,
            visit_url, sizeof visit_url, check_visit, &visited) == MPD_DASH_INVALID);
        dictionary_rows[0] = ordinal;
    } else {
        --compact.url_capacity;
        CHECK(mpd_dash_plan_stream_dictionary_list_track_utf8(&snapshot, 0, &options, &dictionary, &compact,
            hash, hash_slots, 12, true, input, sizeof input, &plan) == MPD_DASH_CAPACITY);
        CHECK(plan.url_count == 0 && plan.list.packed.track.segment_count == 0);
        ++compact.url_capacity;
        mpd_dash_plan_options limited = options;
        limited.last = unique;
        compact.row_capacity = unique - 1;
        CHECK(mpd_dash_plan_stream_dictionary_list_track_utf8(&snapshot, 0, &limited, &dictionary, &compact,
            hash, hash_slots, 12, true, input, sizeof input, &plan) == MPD_DASH_CAPACITY);
        ++compact.row_capacity;
        CHECK(mpd_dash_plan_stream_dictionary_list_track_utf8(&snapshot, 0, &limited, &dictionary, &compact,
            hash, hash_slots, 12, true, input, sizeof input, &plan) == 0);
    }
    return 0;
}

int main(void)
{
    CHECK(check_plan(dictionary_limit, 0, 0) == 0);
    CHECK(check_plan(dictionary_limit, 123, 145) == 0);
    CHECK(check_plan(dictionary_limit + 1, 0, 0) == 0);
    puts("DASH dictionary order, exact byte ranges, window, capacity, and fallback passed");
    return 0;
}
