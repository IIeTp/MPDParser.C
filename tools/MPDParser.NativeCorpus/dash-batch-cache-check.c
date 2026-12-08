#include "mpd-dash-recipe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"

enum { requests_count = 8, max_segments = 8, parts_count = 16, scratch_size = 5120, url_size = 8192, run_count = 16 };

typedef struct {
    mpd_dash_track_plan expanded;
    mpd_dash_compact_plan compact;
    mpd_dash_recipe_plan recipe;
    mpd_dash_plan_segment rows[max_segments];
    mpd_dash_template_part parts[parts_count];
    mpd_dash_compact_run timing[run_count];
    int32_t ends[max_segments];
    uint8_t urls[url_size];
    bool reused;
} saved_output;

static saved_output outputs[requests_count];
static mpd_dash_timeline_run shared_runs[run_count], explicit_runs[run_count], source_runs[run_count];
static uint8_t scratch[scratch_size];
static mpd_xml_token tokens[256];
static mpd_xml_resolved names[256];
static mpd_xml_name depth[16];
static mpd_xml_binding scope[16];
static mpd_dash_track tracks[16];

static void check(bool passed, const char *description)
{
    if (!passed) {
        fprintf(stderr, "%s\n", description);
        exit(EXIT_FAILURE);
    }
}

static uint64_t hash_bytes(uint64_t hash, const void *value, size_t size)
{
    const uint8_t *bytes = value;
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    return hash;
}

static uint64_t verify_media(test_library library, int mode, const saved_output *out,
    const mpd_dash_compact_workspace *compact, const mpd_dash_recipe_workspace *recipe)
{
    const auto compact_segment = (typeof(&mpd_dash_compact_segment))test_library_symbol(library, "mpd_dash_compact_segment");
    const auto recipe_segment = (typeof(&mpd_dash_recipe_segment_utf8))test_library_symbol(library, "mpd_dash_recipe_segment_utf8");
    check(compact_segment && recipe_segment, "required segment readers");
    const mpd_dash_track_plan *track = mode == MPD_DASH_PLAN_COMPACT ? &out->compact.track :
        mode == MPD_DASH_PLAN_RECIPE ? &out->recipe.track : &out->expanded;
    check(track->segment_count > 0 && track->segment_count <= max_segments, "planned media rows");
    check(track->url_bytes > 0 && track->url_bytes <= url_size, "persisted URL bytes fit");
    uint64_t hash = UINT64_C(14695981039346656037);
    hash = hash_bytes(hash, &track->base_url, sizeof(track->base_url));
    hash = hash_bytes(hash, &track->initialization, sizeof(track->initialization));
    hash = hash_bytes(hash, &track->media, sizeof(track->media));
    hash = hash_bytes(hash, &track->index, sizeof(track->index));
    hash = hash_bytes(hash, &track->timescale, sizeof(track->timescale));
    hash = hash_bytes(hash, &track->presentation_time_offset, sizeof(track->presentation_time_offset));
    hash = hash_bytes(hash, &out->reused, sizeof(out->reused));
    hash = hash_bytes(hash, out->urls, (size_t)track->url_bytes);
    for (int32_t i = 0; i < track->segment_count; ++i) {
        mpd_dash_plan_segment segment = {0};
        const uint8_t *url = NULL;
        int32_t size;
        uint8_t rendered[url_size];
        if (mode == MPD_DASH_PLAN_RECIPE) {
            size = recipe_segment(&out->recipe, recipe, out->urls, i, rendered, sizeof rendered, &segment);
            url = rendered;
        } else {
            if (mode == MPD_DASH_PLAN_COMPACT)
                check(compact_segment(&out->compact, compact, i, &segment) == 0, "read compact media rows");
            else
                segment = out->rows[i];
            size = segment.resource.length;
            check(segment.resource.offset >= 0 && segment.resource.offset <= track->url_bytes - size, "URL location");
            url = out->urls + segment.resource.offset;
        }
        check(size > 0 && size <= url_size, "rendered URL fits");
        hash = hash_bytes(hash, &segment.number, sizeof(segment.number));
        hash = hash_bytes(hash, &segment.time, sizeof(segment.time));
        hash = hash_bytes(hash, &segment.duration, sizeof(segment.duration));
        hash = hash_bytes(hash, url, (size_t)size);
    }
    return hash;
}

static void check_period_scratch_boundary(typeof(&mpd_dash_read_snapshot_utf8) snapshot_read,
    typeof(&mpd_dash_plan_snapshot_tracks_utf8) plan_batch, const mpd_dash_workspace *parse)
{
    char xml[2048];
    int32_t bytes = snprintf(xml, sizeof xml, "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' "
        "mediaPresentationDuration='PT64S'>"
        "<Period start='&#80;T%0126dS' duration='PT16S'><AdaptationSet>"
        "<SegmentTemplate media='p0/$Number$.m4s' duration='4'/><Representation id='r0'/>"
        "</AdaptationSet></Period><Period><AdaptationSet>"
        "<SegmentTemplate media='p1/$Number$.m4s' duration='4'/><Representation id='r1'/>"
        "</AdaptationSet></Period><Period start='PT32S'><AdaptationSet>"
        "<SegmentTemplate media='p2/$Number$.m4s' duration='4'/><Representation id='r2'/>"
        "</AdaptationSet></Period></MPD>", 0);
    check(bytes > 0 && bytes < (int32_t)sizeof xml, "duration fits");
    mpd_dash_snapshot snapshot;
    check(snapshot_read((const uint8_t *)xml, bytes, 256, parse, NULL, &snapshot) == 0 &&
        snapshot.document.track_count == 3, "duration fixture parsed");
    mpd_dash_plan_options options[2] = {{
        .max_references = max_segments, .max_declarations = 32, .first = 1, .last = 4
    }};
    options[1] = options[0];
    mpd_dash_plan_workspace work[2];
    mpd_dash_track_plan_request requests[2];
    for (int32_t i = 0; i < 2; ++i) {
        saved_output *out = outputs + i;
        work[i] = (mpd_dash_plan_workspace){
            .segments = out->rows, .segment_capacity = max_segments, .urls = out->urls, .url_capacity = url_size,
            .scratch = scratch, .scratch_capacity = 129 * 5, .parts = out->parts, .part_capacity = parts_count
        };
        requests[i] = (mpd_dash_track_plan_request){
            .ordinal = 1 + i, .mode = MPD_DASH_PLAN_EXPANDED, .options = options + i, .workspace = work + i,
            .expanded_result = &out->expanded
        };
    }

    int32_t completed;
    check(plan_batch(&snapshot, requests, 2, NULL, 0, &completed) == 0 && completed == 2,
        "duration decoding fits exact scratch limit");
    work[1].scratch_capacity = 128 * 5;
    check(plan_batch(&snapshot, requests, 2, NULL, 0, &completed) == MPD_DASH_CAPACITY && completed == 1,
        "duration prefix cache respects smaller decoding scratch");
    work[1].scratch_capacity = 129 * 5;
    options[1].now_utc_ticks = INT64_C(621355968200000000);
    check(plan_batch(&snapshot, requests, 2, NULL, 0, &completed) == MPD_DASH_CAPACITY && completed == 1,
        "duration prefix cache respects clocked period-start scratch");
}

int test_main(int argc, test_path_char **argv)
{
    check(argc == 2, "usage: mixed-batch-check path-to-dll");
    test_library library = test_library_open(argv[1]);
    check(library != NULL, "load parsing library");
    const auto snapshot_read = (typeof(&mpd_dash_read_snapshot_utf8))test_library_symbol(library, "mpd_dash_read_snapshot_utf8");
    const auto plan_batch = (typeof(&mpd_dash_plan_snapshot_tracks_utf8))test_library_symbol(library, "mpd_dash_plan_snapshot_tracks_utf8");
    check(snapshot_read && plan_batch, "required planning entry points");

    static const char xml[] = "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' type='dynamic' "
        "availabilityStartTime='1970-01-01T00:00:00Z' mediaPresentationDuration='PT64S'>"
        "<BaseURL availabilityTimeOffset='1'>package&#x2f;</BaseURL><BaseURL>alternative/</BaseURL>"
        "<Period start='&#80;T0S'><BaseURL>period/</BaseURL><AdaptationSet><BaseURL>set/</BaseURL>"
        "<SupplementalProperty schemeIdUri='http://dashif.org/guidelines/last-segment-number' value='&#49;0'/>"
        "<SegmentTemplate media='$RepresentationID$/$Number%05d$-$Time$.m4s' initialization='init.mp4'>"
        "<SegmentTimeline><S t='0' d='4' r='8'/></SegmentTimeline></SegmentTemplate>"
        "<Representation id='r0'/><Representation id='r1'><BaseURL>rep/</BaseURL></Representation>"
        "<Representation id='r2'/><Representation id='r3'/></AdaptationSet></Period>"
        "<Period start='PT40S'><AdaptationSet><SegmentTemplate media='p/$Number$.m4s' duration='4'/>"
        "<Representation id='r4'/></AdaptationSet></Period></MPD>";
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 256,
        .scope = scope, .scope_capacity = 16, .nesting = depth, .max_depth = 16,
        .tracks = tracks, .track_capacity = 16
    };
    mpd_dash_snapshot snapshot;
    check(snapshot_read((const uint8_t *)xml, sizeof xml - 1, 256, &parse, NULL, &snapshot) == 0 &&
        snapshot.document.track_count == 5, "mixed fixture parsed");

    uint8_t long_base[611];
    const uint8_t base_a[] = "https://a.example/path/manifest.mpd";
    const uint8_t base_a_copy[] = "https://a.example/path/manifest.mpd";
    const uint8_t base_b[] = "https://b.example/path/manifest.mpd";
    memcpy(long_base, base_a, sizeof base_a - 1);
    memset(long_base + sizeof base_a - 1, 'l', sizeof long_base - sizeof base_a);
    long_base[sizeof long_base - 1] = '/';

    const int32_t mode[requests_count] = {0, 1, 2, 2, 1, 0, 1, 2};
    const int32_t ordinal[requests_count] = {0, 1, 2, 1, 3, 0, 4, 2};
    mpd_dash_plan_options options[requests_count];
    mpd_dash_plan_workspace work[requests_count];
    mpd_dash_compact_workspace compact[requests_count];
    mpd_dash_recipe_workspace recipe[requests_count];
    mpd_dash_track_plan_request requests[requests_count];
    for (int32_t i = 0; i < requests_count; ++i) {
        saved_output *out = outputs + i;
        options[i] = (mpd_dash_plan_options){
            .effective_url = i == 1 ? base_a_copy : i == 2 || i == 3 ? base_b : i == 5 ? long_base : base_a,
            .effective_url_length = i == 5 ? sizeof long_base : sizeof base_a - 1,
            .first = 1, .last = max_segments, .max_references = max_segments, .max_declarations = 32,
            .alternative = i == 3, .now_utc_ticks = i == 2 || i == 3 ? INT64_C(621355968200000000) : 0
        };
        work[i] = (mpd_dash_plan_workspace){
            .segments = out->rows, .segment_capacity = max_segments, .urls = out->urls, .url_capacity = url_size,
            .scratch = scratch, .scratch_capacity = i == 4 ? 640 : scratch_size,
            .parts = out->parts, .part_capacity = parts_count,
            .source_runs = i == 3 ? source_runs : NULL, .runs = i == 3 ? explicit_runs : NULL,
            .run_capacity = i == 3 ? run_count : 0
        };
        compact[i] = (mpd_dash_compact_workspace){
            .runs = out->timing, .run_capacity = run_count, .url_ends = out->ends, .url_end_capacity = max_segments
        };
        recipe[i] = (mpd_dash_recipe_workspace){
            .runs = out->timing, .run_capacity = run_count, .parts = out->parts, .part_capacity = parts_count
        };
        requests[i] = (mpd_dash_track_plan_request){
            .ordinal = ordinal[i], .mode = mode[i], .options = options + i, .workspace = work + i,
            .compact = compact + i, .recipe = recipe + i, .reused_runs = &out->reused,
            .expanded_result = &out->expanded, .compact_result = &out->compact, .recipe_result = &out->recipe
        };
    }

    uint64_t digest[requests_count];
    int32_t completed;
    for (int32_t i = 0; i < requests_count; ++i) {
        check(plan_batch(&snapshot, requests + i, 1, shared_runs, run_count, &completed) == 0 && completed == 1,
            "standalone request");
        digest[i] = verify_media(library, mode[i], outputs + i, compact + i, recipe + i);
    }

    memset(outputs, 0, sizeof outputs);
    check(plan_batch(&snapshot, requests, requests_count, shared_runs, run_count, &completed) == 0 &&
        completed == requests_count, "mixed batch completed");
    memset(scratch, 0xdf, sizeof scratch);
    memset(shared_runs, 0xdf, sizeof shared_runs);
    memset(explicit_runs, 0xdf, sizeof explicit_runs);
    memset(source_runs, 0xdf, sizeof source_runs);
    for (int32_t i = 0; i < requests_count; ++i) {
        const uint64_t actual = verify_media(library, mode[i], outputs + i, compact + i, recipe + i);
        check(actual == digest[i], "mixed batch output differs after scratch release");
        printf("%d,%016llx\n", i, (unsigned long long)actual);
    }

    requests[5].ordinal = -1;
    memset(outputs + 6, 0x4d, sizeof(outputs[6]));
    check(plan_batch(&snapshot, requests, requests_count, shared_runs, run_count, &completed) == MPD_DASH_INVALID &&
        completed == 5, "batch stops at the failing request");
    check(outputs[6].urls[0] == 0x4d, "later workspace remains intact on failure");
    check_period_scratch_boundary(snapshot_read, plan_batch, &parse);
    test_library_close(library);
}
