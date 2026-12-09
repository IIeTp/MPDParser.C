#include "mpd-dash-stream.h"

#include <stdio.h>
#include <string.h>

enum { row_count = 2600, duration_row_bytes = 13 };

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
    puts("DASH duration cycle preserves declaration order across input blocks.");
    return 0;
}
