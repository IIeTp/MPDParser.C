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
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' mediaPresentationDuration='PT10S'><Period><AdaptationSet><SegmentList>"
        "<SegmentURL media='projected.m4s'/><SegmentURL%2100smedia='ordinary-a.m4s'/>"
        "<SegmentURL%2100smedia='ordinary-b.m4s'/></SegmentList><Representation id='list'/>"
        "</AdaptationSet><AdaptationSet><SegmentTemplate media='timeline-$Time$.m4s' timescale='1000'><SegmentTimeline>"
        "<S t='1' d='1000'/><S t='1001' d='1000'/> <S t='2001' d='1000'/>"
        "<S d='1001'/><S d='1001'/> <S d='1001'/></SegmentTimeline></SegmentTemplate>"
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
    const mpd_dash_document document = snapshot.snapshot.document;
    int32_t timeline = -1;
    for (int32_t i = 0; i < document.token_count; ++i) {
        if (tokens[i].kind == MPD_XML_OPEN && names[i].kind == MPD_DASH_SEGMENTTIMELINE)
            timeline = i;
    }
    static const char second_start[] = "<S t='1001'";
    for (int32_t i = 0; i <= document.source_length - ((int32_t)sizeof second_start - 1); ++i) {
        if (memcmp(document.source + i, second_start, sizeof second_start - 1) == 0) {
            fputs("Projected timeline retained an explicit start that can be reconstructed\n", stderr);
            return 1;
        }
    }
    mpd_dash_timeline_run runs[6];
    int32_t required = 0;
    status = mpd_dash_read_timeline_rows_utf8(document.source, document.source_length, tokens, names,
        document.token_count, timeline, runs, 6, &required);
    if (status != 6 || required != 6) {
        fprintf(stderr, "Projected timeline returned %d rows (%d required)\n", status, required);
        return 1;
    }
    for (int32_t i = 0; i < 6; ++i) {
        const int64_t time = i < 3 ? 1 + 1000 * i : 0;
        const int64_t duration = i < 3 ? 1000 : 1001;
        if (runs[i].time != time || runs[i].duration != duration || runs[i].count != 0)
            return 1;
    }

    const uint8_t base[] = "https://example.test/manifest.mpd";
    const mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1,
        .max_references = 16, .max_declarations = 16
    };
    mpd_dash_template_part parts[16];
    mpd_dash_plan_segment rows[6];
    uint32_t hash[8];
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = 8};
    const mpd_dash_plan_workspace work = {
        .segments = rows, .segment_capacity = 6, .urls = urls, .url_capacity = sizeof urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch, .parts = parts, .part_capacity = 16,
        .runs = runs, .run_capacity = 6
    };
    const char *expected[][6] = {
        {"https://example.test/projected.m4s", "https://example.test/ordinary-a.m4s", "https://example.test/ordinary-b.m4s"},
        {"https://example.test/timeline-1.m4s", "https://example.test/timeline-1001.m4s",
            "https://example.test/timeline-2001.m4s", "https://example.test/timeline-3001.m4s",
            "https://example.test/timeline-4002.m4s", "https://example.test/timeline-5003.m4s"}
    };
    for (int32_t ordinal = 0; ordinal < 2; ++ordinal) {
        const int32_t count = ordinal == 0 ? 3 : 6;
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
