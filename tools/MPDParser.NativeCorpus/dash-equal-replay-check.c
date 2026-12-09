#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { row_count = 4, head_bytes = 64 * 1024 + 64, narrow_bytes = 5 * 1024 };
static uint8_t document[row_count * (head_bytes + 128)], input[MPD_DASH_STREAM_MAX_INPUT], projected[16 * 1024];
static uint8_t urls[head_bytes + 256], scratch[5 * (head_bytes + 128) / 2];
static mpd_dash_list_url saved_urls[row_count];
static mpd_dash_list_range ranges[row_count];
static mpd_dash_stream_list_run runs[2];
static mpd_xml_token tokens[64];
static mpd_xml_resolved names[64];
static mpd_xml_binding namespaces[16];
static mpd_xml_name depth[16];
static mpd_dash_track tracks[2];
static uint32_t hash[2 * row_count];

typedef struct {
    int32_t length, fail_at;
    size_t read_bytes;
} reader;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "DASH repeated replay check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                           \
        }                                                                       \
    } while (false)

static uint8_t *append(uint8_t *out, const char *text)
{
    const size_t size = strlen(text);
    memcpy(out, text, size);
    return out + size;
}

static int32_t build_document(bool ranged, bool changed, bool malformed, int32_t *last_range)
{
    static const char query[] = "https://example.test/a/media.m4s?sig=";
    static const char endings[][sizeof "10-20\"/>"] = {"10-20\"/>", "30-40\"/>", "50-60\"/>", "70-80\"/>"};
    uint8_t *out = append(document, "<MPD><Period><AdaptationSet><SegmentList>");
    *last_range = -1;
    for (int32_t row = 0; row < row_count; ++row) {
        out = append(out, "<SegmentURL media=\"");
        out = append(out, query);
        memset(out, 'a', head_bytes - (sizeof query - 1));
        out += head_bytes - (sizeof query - 1);
        const bool last = row == row_count - 1;
        out = append(out, malformed && last ? "&bad;x=" : "&amp;x=");
        *out++ = changed && last ? '2' : '1';
        if (ranged) {
            out = append(out, "\" mediaRange=\"");
            *last_range = (int32_t)(out - document);
            out = append(out, endings[row]);
        } else {
            out = append(out, "\"/>");
        }
    }
    out = append(out, "</SegmentList><Representation id='video'/></AdaptationSet></Period></MPD>");
    return (int32_t)(out - document);
}

static int32_t read_at(void *context, int32_t offset, uint8_t *destination, int32_t capacity)
{
    reader *state = context;
    if (offset < 0 || offset > state->length || capacity < 0)
        return -1;
    const int32_t left = state->length - offset;
    const int32_t count = left < capacity ? left : capacity;
    if (state->fail_at >= offset && state->fail_at - offset < count)
        return -1;
    memcpy(destination, document + offset, (size_t)count);
    state->read_bytes += (size_t)count;
    return count;
}

static int check_replay(bool ranged, int32_t limit, bool changed, bool malformed)
{
    static const uint8_t base[] = "https://example.test/a/manifest.mpd";
    reader state = {.fail_at = -1};
    int32_t last_range;
    state.length = build_document(ranged, changed, malformed, &last_range);
    const mpd_dash_source source = {.read_at = read_at, .context = &state, .length = state.length};
    const mpd_dash_stream_workspace storage = {.input = input, .input_capacity = sizeof input,
        .xml = projected, .xml_capacity = sizeof projected, .runs = runs, .run_capacity = 2};
    const mpd_dash_workspace parse = {.tokens = tokens, .names = names, .token_capacity = 64,
        .scope = namespaces, .scope_capacity = 16, .nesting = depth, .max_depth = 16,
        .tracks = tracks, .track_capacity = 2};
    mpd_dash_stream_snapshot snapshot;
    const int32_t loaded = mpd_dash_read_stream_snapshot_utf8(&source, 32, &storage, &parse, &snapshot);
    if (malformed) {
        CHECK(loaded < 0);
        return 0;
    }
    CHECK(loaded == 0 && snapshot.run_count == 1 && snapshot.runs[0].rows == row_count);
    const mpd_dash_compact_list_workspace rows = {.rows = saved_urls, .ranges = ranges, .row_capacity = row_count};
    const mpd_dash_plan_options options = {.effective_url = base, .effective_url_length = sizeof base - 1,
        .last = limit, .max_references = row_count, .max_declarations = row_count};
    mpd_dash_plan_workspace work = {.urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = narrow_bytes};
    mpd_dash_compact_list_plan plan;
    if (changed) {
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == MPD_DASH_CAPACITY);
        work.scratch_capacity = sizeof scratch;
    } else if (ranged && limit) {
        state.fail_at = last_range;
        CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
            16, true, input, sizeof input, &plan) == MPD_DASH_INVALID);
        state.fail_at = -1;
    }
    state.read_bytes = 0;
    CHECK(mpd_dash_plan_stream_compact_ranges_track_utf8(&snapshot, 0, &options, &work, &rows, hash, 2 * row_count,
        16, true, input, sizeof input, &plan) == 0);
    if (!changed)
        CHECK(state.read_bytes <= sizeof input + (ranged ? 5 * (row_count - 1) : 0));
    const int32_t count = ranged && !limit ? row_count : 1;
    CHECK(plan.packed.track.segment_count == count);
    memset(input, 0xa5, sizeof input);
    for (int32_t row = 0; row < count; ++row) {
        mpd_dash_plan_segment segment;
        CHECK(mpd_dash_compact_list_segment(&plan, &rows, row, &segment) == 0 && segment.number == row + 1);
        CHECK(segment.resource.flags == (ranged ? MPD_DASH_LOCATION_RANGE : 0));
        CHECK(!ranged || (segment.resource.first_byte == 10 + 20 * row && segment.resource.last_byte == 20 + 20 * row));
        CHECK(mpd_dash_write_packed_list_url_utf8(&plan.packed, urls, &segment.resource, input, sizeof input) ==
            head_bytes + 4);
        CHECK(memcmp(input + head_bytes, "&x=1", 4) == 0);
    }
    return 0;
}

int main(void)
{
    CHECK(check_replay(false, 0, false, false) == 0);
    CHECK(check_replay(true, 0, false, false) == 0);
    CHECK(check_replay(true, 1, false, false) == 0);
    CHECK(check_replay(true, 1, true, false) == 0);
    CHECK(check_replay(true, 1, false, true) == 0);
    puts("DASH equal media replay, byte ranges, window and fallback passed");
    return 0;
}
