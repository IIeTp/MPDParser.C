#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { row_count = 8, slice_rows = 4, scratch_bytes = 5 * 1024, wide_bytes = 70 * 1024 };
static uint8_t document[row_count * wide_bytes], input[MPD_DASH_STREAM_MAX_INPUT], projected[16 * 1024];
static uint8_t urls[MPD_DASH_STREAM_MAX_INPUT], original_urls[MPD_DASH_STREAM_MAX_INPUT], scratch[scratch_bytes];
static mpd_dash_list_url urls_by_row[row_count], original_rows[row_count];
static mpd_dash_list_range ranges[row_count];
static mpd_dash_stream_list_run runs[2];
static mpd_xml_token tokens[64];
static mpd_xml_resolved names[64];
static mpd_xml_binding namespaces[16];
static mpd_xml_name depth[16];
static mpd_dash_track tracks[2];
static uint32_t hash[2 * row_count];

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "DASH long anchor check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                           \
        }                                                                       \
    } while (false)

static uint8_t *append(uint8_t *out, const char *text)
{
    const size_t size = strlen(text);
    memcpy(out, text, size);
    return out + size;
}

static uint8_t *repeat(uint8_t *out, int32_t count, uint8_t byte)
{
    memset(out, byte, (size_t)count);
    return out + count;
}

static int32_t build_document(int32_t count, bool ranged)
{
    uint8_t *out = append(document, "<MPD><Period><AdaptationSet><SegmentList>");
    for (int32_t row = 0; row < count; ++row) {
        out = append(out, "<SegmentURL media=\"v/");
        out = repeat(out, 128, 'a');
        if (row == 1) {
            out = repeat(out, 16500, 'a');
            out = append(out, "/../");
            out = repeat(out, 700, 'b');
            *out++ = 'Z';
        } else {
            if (row >= slice_rows)
                out = repeat(out, row - slice_rows + 1, 'Q');
            out = repeat(out, 32768, 's');
            if (row == 2 || row == 3) {
                out = repeat(out, 33010, 'g');
                *out++ = (uint8_t)('1' + row - 2);
            } else {
                *out++ = 'Z';
            }
        }
        out = append(out, ranged && row == 1 ? "\" mediaRange='10-20'/>" : "\"/>");
    }
    out = append(out, "</SegmentList><Representation id='video'/></AdaptationSet></Period></MPD>");
    return (int32_t)(out - document);
}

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

static int check_plan(int32_t count, bool ranged)
{
    static const uint8_t base[] = "https://example.test/a/b/manifest.mpd";
    static const uint8_t directory[] = "https://example.test/a/b/v/";
    int32_t length = build_document(count, ranged);
    const mpd_dash_source source = {.read_at = read_at, .context = &length, .length = length};
    const mpd_dash_stream_workspace storage = {.input = input, .input_capacity = sizeof input,
        .xml = projected, .xml_capacity = sizeof projected, .runs = runs, .run_capacity = 2};
    const mpd_dash_workspace parse = {.tokens = tokens, .names = names, .token_capacity = 64,
        .scope = namespaces, .scope_capacity = 16, .nesting = depth, .max_depth = 16,
        .tracks = tracks, .track_capacity = 2};
    mpd_dash_stream_snapshot snapshot;
    CHECK(mpd_dash_read_stream_snapshot_utf8(&source, 32, &storage, &parse, &snapshot) == 0);
    CHECK(snapshot.run_count == 1 && snapshot.runs[0].rows == count);
    const mpd_dash_compact_list_workspace rows = {.rows = urls_by_row, .ranges = ranges, .row_capacity = row_count};
    mpd_dash_plan_options options = {.effective_url = base, .effective_url_length = sizeof base - 1,
        .max_references = row_count, .max_declarations = row_count};
    mpd_dash_plan_workspace work = {.urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch};
    mpd_dash_compact_list_plan plan;
    if (count == row_count) {
        options.last = count;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == 0);
        work.url_capacity = plan.packed.track.url_bytes;
        memcpy(original_urls, urls, (size_t)work.url_capacity);
        memcpy(original_rows, urls_by_row, sizeof original_rows);
        options.last = 0;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == 0);
        CHECK(plan.packed.track.url_bytes == work.url_capacity && plan.packed.track.segment_count == count);
        CHECK(memcmp(original_urls, urls, (size_t)work.url_capacity) == 0);
        CHECK(memcmp(original_rows, urls_by_row, sizeof original_rows) == 0);
    } else if (ranged) {
        options.first = 2;
        options.last = 3;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == 0);
        CHECK(plan.first_number == 2 && plan.packed.track.segment_count == 2);
    } else {
        work.url_capacity = wide_bytes;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == 0);
        work.url_capacity = plan.packed.track.url_bytes - 1;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == MPD_DASH_CAPACITY);
        ++work.url_capacity;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == 0);
        CHECK(plan.packed.track.url_bytes == work.url_capacity && plan.packed.track.segment_count == count);
    }

    memset(input, 0xa5, sizeof input);
    mpd_dash_plan_segment segment;
    CHECK(mpd_dash_compact_list_segment(&plan, &rows, ranged ? 0 : 1, &segment) == 0 && segment.number == 2);
    CHECK(segment.resource.flags == (ranged ? MPD_DASH_LOCATION_RANGE : 0));
    CHECK(!ranged || (segment.resource.first_byte == 10 && segment.resource.last_byte == 20));
    CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, urls, &segment.resource, input, sizeof input) ==
        (int32_t)sizeof directory + 700);
    CHECK(memcmp(input, directory, sizeof directory - 1) == 0);
    for (int32_t i = sizeof directory - 1; i < (int32_t)sizeof directory + 699; ++i)
        CHECK(input[i] == 'b');
    CHECK(input[sizeof directory + 699] == 'Z');
    return 0;
}

int main(void)
{
    CHECK(check_plan(row_count, false) == 0);
    CHECK(check_plan(slice_rows, false) == 0);
    CHECK(check_plan(slice_rows, true) == 0);
    puts("Wide DASH anchors, exact arena bounds and late fallback passed");
    return 0;
}
