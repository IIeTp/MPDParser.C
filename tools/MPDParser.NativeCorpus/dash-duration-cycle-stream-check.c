#include "mpd-dash-recipe.h"
#include "mpd-dash-stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { row_count = 2600, duration_row_bytes = 13 };
#define EFFECTIVE_URL "https://example.test/a/manifest.mpd"

typedef struct {
    const uint8_t *input;
    int32_t length, read_limit;
} cycle_fixture;

static int32_t read_cycle_fixture(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    const cycle_fixture *fixture = context;
    if (offset < 0 || offset > fixture->length || capacity < 0 || capacity > fixture->length - offset)
        return -1;
    if (fixture->read_limit && capacity > fixture->read_limit)
        capacity = fixture->read_limit;
    memcpy(output, fixture->input + offset, (size_t)capacity);
    return capacity;
}

static int32_t row_duration(int32_t position, int32_t period, bool interrupted)
{
    return interrupted && position == 210 ? 4678 : 4000 + position % period;
}

typedef struct {
    int32_t position, first, period, remaining;
    int64_t time;
    bool measure, constant, valid;
} recipe_check;

static bool check_recipe_row(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    recipe_check *check = context;
    char expected[64];
    const int32_t bytes = check->constant ? snprintf(expected, sizeof expected, "seg.m4s") :
        snprintf(expected, sizeof expected, "seg-%lld.m4s", (long long)check->time);
    const int32_t duration = row_duration(check->first + position, check->period, false);
    check->valid = position == check->position && segment->time == check->time &&
        segment->duration == duration && segment->number == check->first + position + 1 &&
        segment->resource.length == bytes && length == bytes &&
        (check->measure ? !url : url && memcmp(url, expected, (size_t)bytes) == 0);
    check->time += duration;
    ++check->position;
    return check->valid && --check->remaining > 0;
}

static int64_t time_at(int32_t position, int32_t period)
{
    int64_t time = 0;
    for (int32_t i = 0; i < position; ++i)
        time += row_duration(i, period, false);
    return time;
}

static bool check_recipe(const mpd_dash_snapshot *snapshot, uint8_t *xml, int32_t period, bool interrupted,
    bool constant)
{
    uint8_t saved_urls[256], scratch[192];
    mpd_dash_template_part parts[8];
    mpd_dash_plan_workspace work = {
        .urls = saved_urls, .url_capacity = sizeof saved_urls, .scratch = scratch, .scratch_capacity = sizeof scratch,
        .parts = parts, .part_capacity = 8
    };
    const mpd_dash_recipe_workspace saved = {.parts = parts, .part_capacity = 8};
    enum { first = 1253, last = 2540, kept = last - first + 1 };
    mpd_dash_plan_options options = {
        .first = first, .last = last, .max_references = kept, .max_declarations = row_count
    };
    mpd_dash_recipe_plan plan;
    int32_t status = mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(snapshot, 0,
        &options, &work, &saved, NULL, 0, NULL, &plan);
    if (interrupted)
        return status == MPD_DASH_CAPACITY;
    if (status != 0 || plan.run_count != 0 || plan.track.segment_count != kept ||
        plan.first_number != first || !(plan.flags & MPD_DASH_RECIPE_DURATION_CYCLE)) {
        fprintf(stderr, "DASH cycle recipe eligibility failed for period %d (%d).\n", period, status);
        return false;
    }

    const int32_t exact_url_bytes = plan.track.url_bytes;
    work.url_capacity = exact_url_bytes - 1;
    if (mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(snapshot, 0,
        &options, &work, &saved, NULL, 0, NULL, &plan) != MPD_DASH_CAPACITY)
        return false;
    work.url_capacity = exact_url_bytes;
    --options.max_references;
    if (mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(snapshot, 0,
        &options, &work, &saved, NULL, 0, NULL, &plan) != MPD_DASH_ITEM_LIMIT)
        return false;
    ++options.max_references;
    --options.max_declarations;
    if (mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(snapshot, 0,
        &options, &work, &saved, NULL, 0, NULL, &plan) != MPD_DASH_ITEM_LIMIT)
        return false;
    ++options.max_declarations;
    if (mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(snapshot, 0,
        &options, &work, &saved, NULL, 0, NULL, &plan) != 0)
        return false;

    memset(xml, 0, (size_t)snapshot->document.source_length);
    uint8_t url[64];
    recipe_check check = {.first = first - 1, .period = period, .time = time_at(first - 1, period),
        .remaining = kept, .constant = constant, .valid = true};
    if (mpd_dash_visit_recipe_segments_utf8(&plan, &saved, saved_urls, 0, kept,
        url, sizeof url, scratch, sizeof scratch, check_recipe_row, &check) != kept || !check.valid)
        return false;
    enum { begin = 9, stop = 5 };
    check = (recipe_check){.position = begin, .first = first - 1, .period = period,
        .time = time_at(first - 1 + begin, period), .remaining = stop, .measure = true, .constant = constant,
        .valid = true};
    if (mpd_dash_visit_recipe_segments_utf8(&plan, &saved, saved_urls, begin, stop + 2,
        NULL, 0, NULL, 0, check_recipe_row, &check) != stop || !check.valid)
        return false;
    mpd_dash_plan_segment segment;
    const int32_t bytes = mpd_dash_recipe_segment_utf8(&plan, &saved, saved_urls, kept - 1,
        url, sizeof url, &segment);
    check = (recipe_check){.position = kept - 1, .first = first - 1, .period = period,
        .time = time_at(last - 1, period), .remaining = 2, .constant = constant, .valid = true};
    return bytes > 0 && check_recipe_row(&check, kept - 1, &segment, url, bytes) &&
        mpd_dash_recipe_segment_utf8(&plan, &saved, saved_urls, kept - 1,
            url, bytes - 1, NULL) == MPD_DASH_CAPACITY;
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
    const int32_t duration = row_duration(row, 3, true);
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
    const int32_t windows[][2] = {{1, row_count}, {208, 214}, {row_count - 1, row_count}};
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
            visit.time += row_duration(j, 3, true);
        ok = ok && mpd_dash_visit_compact_segments_utf8(
            &plan, &compact, urls, 0, count, check_compact_row, &visit) == count && visit.matches;
        mpd_dash_plan_segment last;
        ok = ok && mpd_dash_compact_segment(&plan, &compact, count - 1, &last) == 0 &&
            last.number == options.last && last.duration == row_duration(options.last - 1, 3, true) &&
            last.time == visit.time - last.duration;
        --work.run_capacity;
        --compact.run_capacity;
        ok = ok && mpd_dash_plan_compact_snapshot_track_utf8(snapshot, 0, &options, &work, &compact, &plan) ==
            MPD_DASH_CAPACITY && plan.track.segment_count == 0;
    }
    free(runs);
    return ok;
}

static bool check_fixture(int32_t period, bool interrupted, bool constant)
{
    static const char header[] = "<MPD><Period><AdaptationSet><SegmentTemplate media='%s'><SegmentTimeline>";
    static const char footer[] =
        "</SegmentTimeline></SegmentTemplate><Representation id='video'/></AdaptationSet></Period></MPD>";
    uint8_t input[sizeof header + sizeof "seg-$Time$.m4s" + row_count * duration_row_bytes + sizeof footer];
    int32_t length = snprintf((char *)input, sizeof input, header, constant ? "seg.m4s" : "seg-$Time$.m4s");
    for (int32_t i = 0; i < row_count; ++i) {
        const int32_t size = snprintf((char *)input + length, sizeof input - (size_t)length,
            "<S d='%d'/>", row_duration(i, period, interrupted));
        if (size != duration_row_bytes)
            return false;
        length += size;
    }
    memcpy(input + length, footer, sizeof footer - 1);
    length += sizeof footer - 1;

    cycle_fixture fixture = {.input = input, .length = length};
    const mpd_dash_source source = {read_cycle_fixture, &fixture, length};
    uint8_t chunk[MPD_DASH_STREAM_MIN_INPUT], xml[6144];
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
        fprintf(stderr, "Duration cycle projection failed for period %d, interrupted %d (%d)\n",
            period, interrupted, status);
        return false;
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
        return false;
    }
    for (int32_t i = 0; i < row_count; ++i) {
        if (rows[i].time != 0 || rows[i].duration != row_duration(i, period, interrupted) || rows[i].count != 0) {
            fprintf(stderr, "Duration cycle differs at row %d\n", i);
            return false;
        }
    }
    return (!interrupted || check_shared_compact_runs(&snapshot.snapshot)) &&
        check_recipe(&snapshot.snapshot, xml, period, interrupted, constant);
}

static bool check_explicit_refills(void)
{
    static const char header[] = "<MPD><Period><AdaptationSet><SegmentTemplate media='seg-$Time$.m4s'><SegmentTimeline>";
    static const char footer[] =
        "</SegmentTimeline></SegmentTemplate><Representation id='video'/></AdaptationSet></Period></MPD>";
    static uint8_t input[sizeof header + row_count * 34 + sizeof footer];
    memcpy(input, header, sizeof header - 1);
    int32_t length = sizeof header - 1;
    for (int32_t row = 0; row < row_count; ++row) {
        const int32_t written = snprintf((char *)input + length, sizeof input - (size_t)length,
            "<S t='%d' d='4000'/>", (row + 1) * 4000 + (row >= row_count / 2 ? 1 : 0));
        if (written <= 0 || (size_t)written >= sizeof input - (size_t)length)
            return false;
        length += written;
    }
    memcpy(input + length, footer, sizeof footer - 1);
    length += sizeof footer - 1;
    cycle_fixture fixture = {.input = input, .length = length, .read_limit = 37};
    const mpd_dash_source source = {read_cycle_fixture, &fixture, length};
    uint8_t chunk[MPD_DASH_STREAM_MIN_INPUT], xml[384];
    const mpd_dash_stream_workspace storage = {
        .input = chunk, .input_capacity = sizeof chunk, .xml = xml, .xml_capacity = sizeof xml
    };
    mpd_xml_token tokens[48];
    mpd_xml_resolved names[48];
    mpd_xml_name depth[16];
    mpd_xml_binding scope[32];
    mpd_dash_track track;
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 48,
        .nesting = depth, .max_depth = 16, .scope = scope, .scope_capacity = 32,
        .tracks = &track, .track_capacity = 1
    };
    mpd_dash_stream_snapshot snapshot;
    const int32_t status = mpd_dash_read_stream_snapshot_utf8(&source, 1, &storage, &parse, &snapshot);
    if (status != 0) {
        fprintf(stderr, "DASH explicit timeline needs more than one small projection (%d).\n", status);
        return false;
    }
    const mpd_dash_document *document = &snapshot.snapshot.document;
    int32_t timeline = 0;
    while (timeline < document->token_count && names[timeline].kind != MPD_DASH_SEGMENTTIMELINE)
        ++timeline;
    static mpd_dash_timeline_run rows[row_count];
    int32_t required = -1;
    if (mpd_dash_read_timeline_rows_utf8(document->source, document->source_length, tokens, names,
        document->token_count, timeline, rows, row_count, &required) != row_count || required != row_count)
        return false;
    for (int32_t row = 0; row < row_count; ++row) {
        if (rows[row].time != (row + 1) * 4000 + (row >= row_count / 2 ? 1 : 0) ||
            rows[row].duration != 4000 || rows[row].count != 0)
            return false;
    }
    return true;
}

int main(void)
{
    for (int32_t period = 2; period <= 4; ++period) {
        if (!check_fixture(period, false, false) || !check_fixture(period, false, true))
            return 1;
    }
    if (!check_fixture(3, true, false) || !check_explicit_refills())
        return 1;
    puts("DASH timeline projection preserves declarations and recipe timings across refills.");
    return 0;
}
