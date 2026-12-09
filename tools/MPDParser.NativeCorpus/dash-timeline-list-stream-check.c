#include "mpd-dash-stream.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    const uint8_t *input;
    int32_t length;
} reader;

static int32_t read_at(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    const reader *bytes = context;
    if (offset < 0 || offset > bytes->length || capacity < 0 || capacity > 2048)
        return -1;
    const int32_t available = bytes->length - offset;
    const int32_t count = capacity < available ? capacity : available;
    memcpy(output, bytes->input + offset, (size_t)count);
    return count;
}

int main(void)
{
    uint8_t input[8192], projected[8192], chunk[2048], scratch[2560], urls[512];
    const int32_t input_length = snprintf((char *)input, sizeof input,
        "<MPD mediaPresentationDuration='PT10S'><Period><AdaptationSet><SegmentList>"
        "<SegmentURL media='projected.m4s'/><SegmentURL%2100smedia='ordinary-a.m4s'/>"
        "<SegmentURL%2100smedia='ordinary-b.m4s'/></SegmentList><Representation id='list'/>"
        "</AdaptationSet><AdaptationSet><SegmentTemplate media='timeline-$Time$.m4s' timescale='1000'><SegmentTimeline>"
        "<S t='1' d='1000'/><S d='1001'/><S d='1001'/> <S d='1001'/><S d='1002'/></SegmentTimeline></SegmentTemplate>"
        "<Representation id='timeline'/></AdaptationSet></Period></MPD>", "", "");
    if (input_length <= 0 || (size_t)input_length >= sizeof input)
        return 1;

    reader bytes = {.input = input, .length = input_length};
    const mpd_dash_source source = {.read_at = read_at, .context = &bytes, .length = input_length};
    mpd_dash_stream_list_run external_runs[16];
    const mpd_dash_stream_workspace storage = {
        .input = chunk, .input_capacity = sizeof chunk, .xml = projected, .xml_capacity = sizeof projected,
        .runs = external_runs, .run_capacity = 16
    };
    mpd_xml_token tokens[160];
    mpd_xml_resolved names[160];
    mpd_xml_binding scope[32];
    mpd_xml_name depth[16];
    mpd_dash_track tracks[2];
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 160, .scope = scope, .scope_capacity = 32,
        .nesting = depth, .max_depth = 16, .tracks = tracks, .track_capacity = 2
    };
    mpd_dash_stream_snapshot snapshot;
    int32_t status = mpd_dash_read_stream_snapshot_utf8(&source, 32, &storage, &parse, &snapshot);
    if (status != 0 || snapshot.snapshot.document.track_count != 2 || snapshot.run_count != 1) {
        fprintf(stderr, "Projected mixed snapshot failed (%d)\n", status);
        return 1;
    }

    const uint8_t base[] = "https://example.test/manifest.mpd";
    const mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1,
        .max_references = 16, .max_declarations = 16
    };
    mpd_dash_template_part parts[16];
    mpd_dash_timeline_run runs[5];
    mpd_dash_plan_segment rows[5];
    uint32_t hash[8];
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = 8};
    const mpd_dash_plan_workspace work = {
        .segments = rows, .segment_capacity = 5, .urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch, .parts = parts, .part_capacity = 16,
        .runs = runs, .run_capacity = 5
    };
    const char *expected[][5] = {
        {"https://example.test/projected.m4s", "https://example.test/ordinary-a.m4s", "https://example.test/ordinary-b.m4s"},
        {"https://example.test/timeline-1.m4s", "https://example.test/timeline-1001.m4s",
            "https://example.test/timeline-2002.m4s", "https://example.test/timeline-3003.m4s",
            "https://example.test/timeline-4004.m4s"}
    };
    for (int32_t ordinal = 0; ordinal < 2; ++ordinal) {
        const int32_t count = ordinal == 0 ? 3 : 5;
        mpd_dash_track_plan plan;
        status = mpd_dash_plan_source_track_utf8(&snapshot, ordinal, &options, &work, &list, chunk, sizeof chunk, &plan);
        if (status != 0 || plan.segment_count != count) {
            fprintf(stderr, "Mixed source track %d failed (%d)\n", ordinal, status);
            return 1;
        }
        for (int32_t i = 0; i < count; ++i) {
            const size_t length = strlen(expected[ordinal][i]);
            if ((size_t)rows[i].resource.length != length ||
                memcmp(urls + rows[i].resource.offset, expected[ordinal][i], length) != 0)
                return 1;
        }
    }
    puts("Mixed projected and ordinary list rows retain URLs alongside a sparse Timeline");
    return 0;
}
