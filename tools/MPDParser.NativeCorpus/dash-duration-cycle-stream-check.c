#include "mpd-dash-compact.h"
#include "mpd-dash-stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { row_count = 2600, duration_row_bytes = 13 };
#define EFFECTIVE_URL "https://example.test/a/manifest.mpd"

typedef struct {
    const uint8_t *input;
    int32_t length;
} cycle_fixture;

static int32_t read_cycle_fixture(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    const cycle_fixture *fixture = context;
    if (offset < 0 || offset > fixture->length || capacity < 0 || capacity > fixture->length - offset)
        return -1;
    memcpy(output, fixture->input + offset, (size_t)capacity);
    return capacity;
}

static int32_t row_duration(int32_t position)
{
    return position == 1210 ? 4678 : 4000 + position % 3;
}

typedef struct {
    int32_t first, position;
    int64_t time;
    bool matches;
} compact_visit;

static bool check_compact_row(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    compact_visit *visit = context;
    const int32_t row = visit->first + visit->position;
    const int32_t duration = row_duration(row);
    char expected[64];
    const int32_t bytes = snprintf(expected, sizeof expected, "https://example.test/a/seg-%lld.m4s",
        (long long)visit->time);
    visit->matches = position == visit->position && segment->number == row + 1 &&
        segment->time == visit->time && segment->duration == duration &&
        bytes > 0 && (size_t)bytes < sizeof expected && url && bytes == length &&
        memcmp(url, expected, (size_t)bytes) == 0;
    ++visit->position;
    visit->time += duration;
    return visit->matches;
}

static bool check_shared_compact_runs(const mpd_dash_snapshot *snapshot)
{
    void *runs = malloc(row_count * sizeof(mpd_dash_timeline_run));
    if (!runs)
        return false;
    static int32_t ends[row_count];
    static uint8_t urls[row_count * 48], scratch[5 * 256];
    mpd_dash_template_part parts[16];
    mpd_dash_plan_workspace work = {
        .urls = urls, .url_capacity = sizeof urls, .scratch = scratch, .scratch_capacity = sizeof scratch,
        .parts = parts, .part_capacity = 16, .runs = runs, .run_capacity = row_count
    };
    mpd_dash_compact_workspace compact = {
        .url_ends = ends, .url_end_capacity = row_count, .runs = runs, .run_capacity = row_count
    };
    mpd_dash_plan_options options = {
        .effective_url = (const uint8_t *)EFFECTIVE_URL, .effective_url_length = sizeof EFFECTIVE_URL - 1,
        .max_references = row_count, .max_declarations = row_count
    };
    const int32_t windows[][2] = {{1, row_count}, {1208, 1214}, {row_count - 1, row_count}};
    bool ok = true;
    for (size_t i = 0; ok && i < sizeof windows / sizeof *windows; ++i) {
        options.first = windows[i][0];
        options.last = windows[i][1];
        const int32_t count = options.last - options.first + 1;
        work.run_capacity = compact.run_capacity = count;
        mpd_dash_compact_plan plan;
        ok = mpd_dash_plan_compact_snapshot_track_utf8(snapshot, 0, &options, &work, &compact, &plan) == 0 &&
            plan.track.segment_count == count && plan.run_count == count;
        compact_visit visit = {.first = options.first - 1, .matches = true};
        for (int32_t j = 0; j < visit.first; ++j)
            visit.time += row_duration(j);
        ok = ok && mpd_dash_visit_compact_segments_utf8(
            &plan, &compact, urls, 0, count, check_compact_row, &visit) == count && visit.matches;
        mpd_dash_plan_segment last;
        ok = ok && mpd_dash_compact_segment(&plan, &compact, count - 1, &last) == 0 &&
            last.number == options.last && last.duration == row_duration(options.last - 1) &&
            last.time == visit.time - last.duration;
        --work.run_capacity;
        --compact.run_capacity;
        ok = ok && mpd_dash_plan_compact_snapshot_track_utf8(snapshot, 0, &options, &work, &compact, &plan) ==
            MPD_DASH_CAPACITY && plan.track.segment_count == 0;
    }
    free(runs);
    return ok;
}

int main(void)
{
    static const char header[] =
        "<MPD><Period><AdaptationSet><SegmentTemplate media='seg-$Time$.m4s'><SegmentTimeline>";
    static const char footer[] =
        "</SegmentTimeline></SegmentTemplate><Representation id='video'/></AdaptationSet></Period></MPD>";
    uint8_t input[sizeof header + row_count * duration_row_bytes + sizeof footer];
    memcpy(input, header, sizeof header - 1);
    int32_t length = sizeof header - 1;
    for (int32_t i = 0; i < row_count; ++i) {
        const int32_t size = snprintf((char *)input + length, sizeof input - (size_t)length,
            "<S d='%d'/>", row_duration(i));
        if (size != duration_row_bytes)
            return 1;
        length += size;
    }
    memcpy(input + length, footer, sizeof footer - 1);
    length += sizeof footer - 1;

    cycle_fixture fixture = {input, length};
    const mpd_dash_source source = {read_cycle_fixture, &fixture, length};
    uint8_t chunk[MPD_DASH_STREAM_INITIAL_INPUT], xml[4096];
    const mpd_dash_stream_workspace storage = {
        .input = chunk, .input_capacity = sizeof chunk, .xml = xml, .xml_capacity = sizeof xml
    };
    mpd_xml_token tokens[768];
    mpd_xml_resolved names[768];
    mpd_xml_name depth[16];
    mpd_xml_binding scope[32];
    mpd_dash_track track;
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = sizeof tokens / sizeof *tokens,
        .nesting = depth, .max_depth = 16, .scope = scope, .scope_capacity = 32,
        .tracks = &track, .track_capacity = 1
    };
    mpd_dash_stream_snapshot snapshot;
    const int32_t status = mpd_dash_read_stream_snapshot_utf8(&source, 1, &storage, &parse, &snapshot);
    if (status != 0 || snapshot.snapshot.document.source_length >= (int32_t)sizeof xml) {
        fprintf(stderr, "Duration cycle projection failed (%d)\n", status);
        return 1;
    }
    memset(input, 0, sizeof input);
    memset(chunk, 0, sizeof chunk);
    const mpd_dash_document *document = &snapshot.snapshot.document;
    int32_t timeline = 0;
    while (timeline < document->token_count && names[timeline].kind != MPD_DASH_SEGMENTTIMELINE)
        ++timeline;
    mpd_dash_timeline_run rows[row_count];
    int32_t required = -1;
    if (mpd_dash_read_timeline_rows_utf8(document->source, document->source_length, tokens, names,
        document->token_count, timeline, rows, row_count, &required) != row_count || required != row_count) {
        fputs("Duration cycle declaration count differs\n", stderr);
        return 1;
    }
    for (int32_t i = 0; i < row_count; ++i) {
        if (rows[i].time != 0 || rows[i].duration != row_duration(i) || rows[i].count != 0) {
            fprintf(stderr, "Duration cycle differs at row %d\n", i);
            return 1;
        }
    }
    if (!check_shared_compact_runs(&snapshot.snapshot)) {
        fputs("DASH compact planning failed when timing scratch shares the saved run buffer.\n", stderr);
        return 1;
    }
    puts("DASH duration cycle preserves declaration order across input blocks.");
    return 0;
}
