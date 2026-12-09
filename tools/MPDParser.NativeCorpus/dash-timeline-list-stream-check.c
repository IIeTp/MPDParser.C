#include "mpd-dash-recipe.h"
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

#define AUDIO_BASE_URL "https://example.test/media/"
#define VIDEO_BASE_URL AUDIO_BASE_URL "video/"

typedef struct {
    const char *id, *adaptation, *mime, *role, *base, *initialization, *index;
    int64_t bandwidth;
    int32_t width, height;
} expected_track;

typedef struct {
    const char *url;
    int64_t number, time, duration, first_byte, last_byte;
    uint32_t flags;
} expected_segment;

static bool attribute_is(const mpd_dash_snapshot *snapshot, int32_t index, const char *expected)
{
    const mpd_dash_document *document = &snapshot->document;
    if (index <= 0 || index >= document->token_count)
        return false;
    const mpd_xml_token *token = snapshot->tokens + index;
    return token->kind == MPD_XML_ATTRIBUTE && token->offset >= 0 && token->offset <= document->source_length &&
        token->length >= 0 && token->length <= document->source_length - token->offset &&
        (size_t)token->length == strlen(expected) &&
        memcmp(document->source + token->offset, expected, (size_t)token->length) == 0;
}

static bool url_is(const uint8_t *urls, int32_t bytes, mpd_dash_location location, const char *expected)
{
    return location.offset >= 0 && location.offset <= bytes && location.length >= 0 &&
        location.length <= bytes - location.offset && (size_t)location.length == strlen(expected) &&
        (location.length == 0 || memcmp(urls + location.offset, expected, (size_t)location.length) == 0);
}

static bool segment_is(const uint8_t *urls, int32_t bytes, const mpd_dash_plan_segment *segment,
    const expected_segment *expected)
{
    return segment->number == expected->number && segment->time == expected->time &&
        segment->duration == expected->duration && segment->resource.flags == expected->flags &&
        segment->resource.first_byte == expected->first_byte && segment->resource.last_byte == expected->last_byte &&
        url_is(urls, bytes, segment->resource, expected->url);
}

static int check_projection(const char *namespace_declaration)
{
    uint8_t input[8192], projected[8192], chunk[2048], scratch[2560], urls[1024];
    const int32_t input_length = snprintf((char *)input, sizeof input,
        "<MPD%s mediaPresentationDuration='PT10S'><BaseURL>media/</BaseURL>"
        "<Period id='first'><AdaptationSet id='audio' mimeType='audio/mp4' lang='es'><Role value='main'/><SegmentList>"
        "<Initialization sourceURL='init-a.mp4' range='0-31'/><SegmentURL media='projected.m4s' mediaRange='100-199'/>"
        "<SegmentURL%2100smedia='ordinary-a.m4s' mediaRange='200-359'/><SegmentURL%2100smedia='ordinary-b.m4s'/>"
        "</SegmentList><Representation id='list' bandwidth='128000'/></AdaptationSet>"
        "<AdaptationSet id='video' mimeType='video/mp4' width='1920' height='1080'><Role value='alternate'/>"
        "<BaseURL>video/</BaseURL><SegmentTemplate media='timeline-$RepresentationID$-$Time$.m4s' "
        "initialization='init-$RepresentationID$.mp4' index='index-$RepresentationID$.sidx' "
        "timescale='1000' startNumber='7' presentationTimeOffset='2'><SegmentTimeline>"
        "<S t='1' d='1000'/><S t='1001' d='1000'/> <S t='2001' d='1000'/>"
        "<S d='1001'/><S d='1001'/> <S d='1001'/></SegmentTimeline></SegmentTemplate>"
        "<Representation id='high' bandwidth='800000'/><Representation id='low' bandwidth='320000' width='640' height='360'/>"
        "</AdaptationSet></Period></MPD>", namespace_declaration, "", "");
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
    mpd_dash_track tracks[3];
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 160, .scope = scope, .scope_capacity = 32,
        .nesting = depth, .max_depth = 16, .tracks = tracks, .track_capacity = 3
    };
    mpd_dash_stream_snapshot snapshot;
    int32_t status = mpd_dash_read_stream_snapshot_utf8(&source, 32, &storage, &parse, &snapshot);
    if (status != 0 || snapshot.snapshot.document.track_count != 3 || snapshot.run_count != 1) {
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
    const int64_t declared_times[] = {1, 1001, 2001, 0, 0, 0};
    const int64_t segment_times[] = {1, 1001, 2001, 3001, 4002, 5003};
    const int64_t durations[] = {1000, 1000, 1000, 1001, 1001, 1001};
    for (int32_t i = 0; i < 6; ++i) {
        if (runs[i].time != declared_times[i] || runs[i].duration != durations[i] || runs[i].count != 0) {
            fprintf(stderr, "DASH declaration %d changed time, duration or repetition.\n", i);
            return 1;
        }
    }

    const uint8_t base[] = "https://example.test/manifest.mpd";
    const mpd_dash_plan_options options = {
        .effective_url = base, .effective_url_length = sizeof base - 1,
        .max_references = 16, .max_declarations = 6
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
    static const expected_track expected_tracks[] = {
        {"list", "audio", "audio/mp4", "main", AUDIO_BASE_URL, AUDIO_BASE_URL "init-a.mp4", "", 128000, 0, 0},
        {"high", "video", "video/mp4", "alternate", VIDEO_BASE_URL, VIDEO_BASE_URL "init-high.mp4",
            VIDEO_BASE_URL "index-high.sidx", 800000, 1920, 1080},
        {"low", "video", "video/mp4", "alternate", VIDEO_BASE_URL, VIDEO_BASE_URL "init-low.mp4",
            VIDEO_BASE_URL "index-low.sidx", 320000, 640, 360}
    };
    static const expected_segment audio_segments[] = {
        {AUDIO_BASE_URL "projected.m4s", 1, 0, 0, 100, 199, MPD_DASH_LOCATION_RANGE},
        {AUDIO_BASE_URL "ordinary-a.m4s", 2, 0, 0, 200, 359, MPD_DASH_LOCATION_RANGE},
        {AUDIO_BASE_URL "ordinary-b.m4s", 3, 0, 0, 0, 0, 0}
    };
    mpd_dash_metadata_cache cache = {0};
    int32_t roles[3] = {0};
    for (int32_t ordinal = 0; ordinal < 3; ++ordinal) {
        const expected_track *expected = expected_tracks + ordinal;
        const bool audio = ordinal == 0;
        const int32_t count = audio ? 3 : 6;
        mpd_dash_metadata metadata;
        status = mpd_dash_track_metadata_cached_utf8(&snapshot.snapshot, ordinal, &metadata, roles + ordinal, 1,
            NULL, 0, &cache);
        if (status != 0 || tracks[ordinal].period_ordinal != 0 || metadata.bandwidth != expected->bandwidth ||
            metadata.width != expected->width || metadata.height != expected->height || metadata.role_count != 1 ||
            !attribute_is(&snapshot.snapshot, metadata.period_id, "first") ||
            !attribute_is(&snapshot.snapshot, metadata.adaptation_id, expected->adaptation) ||
            !attribute_is(&snapshot.snapshot, metadata.representation_id, expected->id) ||
            !attribute_is(&snapshot.snapshot, metadata.mime_type, expected->mime) ||
            !attribute_is(&snapshot.snapshot, roles[ordinal], expected->role) ||
            (audio && !attribute_is(&snapshot.snapshot, metadata.language, "es"))) {
            fprintf(stderr, "DASH track %d lost metadata or order for %s.\n", ordinal, expected->id);
            return 1;
        }

        mpd_dash_track_plan plan;
        status = mpd_dash_plan_source_track_utf8(&snapshot, ordinal, &options, &work, &list, chunk, sizeof chunk, &plan);
        if (status != 0 || plan.segment_count != count || plan.url_bytes < 0 || plan.url_bytes > (int32_t)sizeof urls ||
            plan.kind != (audio ? MPD_DASH_ADDRESS_LIST : MPD_DASH_ADDRESS_TEMPLATE) ||
            plan.timescale != (audio ? 1 : 1000) || plan.presentation_time_offset != (audio ? 0 : 2) ||
            !url_is(urls, plan.url_bytes, plan.base_url, expected->base) ||
            !url_is(urls, plan.url_bytes, plan.initialization, expected->initialization) ||
            !url_is(urls, plan.url_bytes, plan.index, expected->index) ||
            plan.initialization.flags != (audio ? MPD_DASH_LOCATION_RANGE : 0) ||
            plan.initialization.first_byte != 0 || plan.initialization.last_byte != (audio ? 31 : 0)) {
            fprintf(stderr, "DASH expanded plan for %s lost addressing data (%d).\n", expected->id, status);
            return 1;
        }
        expected_segment video_segments[6];
        char video_urls[6][96];
        if (!audio) {
            for (int32_t i = 0; i < count; ++i) {
                const int32_t length = snprintf(video_urls[i], sizeof video_urls[i], VIDEO_BASE_URL "timeline-%s-%d.m4s",
                    expected->id, (int)segment_times[i]);
                if (length <= 0 || (size_t)length >= sizeof video_urls[i])
                    return 1;
                video_segments[i] = (expected_segment){
                    .url = video_urls[i], .number = 7 + i, .time = segment_times[i], .duration = durations[i]
                };
            }
        }
        const expected_segment *expected_rows = audio ? audio_segments : video_segments;
        for (int32_t i = 0; i < count; ++i) {
            if (!segment_is(urls, plan.url_bytes, rows + i, expected_rows + i)) {
                fprintf(stderr, "DASH expanded segment %d for %s lost URL, timing or range.\n", i, expected->id);
                return 1;
            }
        }
        if (audio)
            continue;

        mpd_dash_template_part recipe_parts[16];
        mpd_dash_compact_run recipe_runs[6];
        const mpd_dash_recipe_workspace recipe_workspace = {recipe_runs, 6, recipe_parts, 16};
        mpd_dash_recipe_plan recipe;
        status = mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(&snapshot.snapshot, ordinal, &options, &work,
            &recipe_workspace, NULL, 0, NULL, &recipe);
        if (status != 0 || recipe.track.segment_count != count || recipe.track.kind != MPD_DASH_ADDRESS_TEMPLATE ||
            recipe.track.timescale != 1000 || recipe.track.presentation_time_offset != 2 ||
            recipe.track.url_bytes < 0 || recipe.track.url_bytes > (int32_t)sizeof urls ||
            !url_is(urls, recipe.track.url_bytes, recipe.track.base_url, expected->base) ||
            !url_is(urls, recipe.track.url_bytes, recipe.track.initialization, expected->initialization) ||
            !url_is(urls, recipe.track.url_bytes, recipe.track.index, expected->index)) {
            fprintf(stderr, "DASH recipe for %s lost addressing data (%d).\n", expected->id, status);
            return 1;
        }
        for (int32_t i = count; i > 0;) {
            --i;
            uint8_t rendered[96];
            mpd_dash_plan_segment row;
            const int32_t length = mpd_dash_recipe_segment_utf8(&recipe, &recipe_workspace, urls, i,
                rendered, sizeof rendered, &row);
            if (length <= 0 || length > (int32_t)sizeof rendered || !segment_is(rendered, length, &row, expected_rows + i)) {
                fprintf(stderr, "DASH replay segment %d for %s lost URL, timing or range.\n", i, expected->id);
                return 1;
            }
        }
    }

    mpd_dash_plan_options limited = options;
    limited.max_declarations = 5;
    mpd_dash_track_plan withheld = {.segment_count = -1, .url_bytes = -1};
    status = mpd_dash_plan_source_track_utf8(&snapshot, 1, &limited, &work, &list, chunk, sizeof chunk, &withheld);
    if (status != MPD_DASH_ITEM_LIMIT || withheld.segment_count != 0 || withheld.url_bytes != 0) {
        fprintf(stderr, "DASH five-declaration limit returned %d, %d segments and %d URL bytes.\n",
            status, withheld.segment_count, withheld.url_bytes);
        return 1;
    }
    return 0;
}

int main(void)
{
    if (check_projection(" xmlns='urn:mpeg:dash:schema:mpd:2011'") || check_projection(""))
        return 1;
    puts("Mixed DASH source preserves track order, metadata, ranges, timeline declarations and replayed URLs.");
    return 0;
}
