#define WIN32_LEAN_AND_MEAN
#include "native-test-platform.h"
#include <stdio.h>
#include <string.h>

#include "mpdparser.h"
#include "mpd-dash-xlink.h"

static typeof(&mpd_dash_read_snapshot_utf8) read_snapshot;
static typeof(&mpd_dash_next_xlink_utf8) next_link;
static typeof(&mpd_dash_replace_period_xlink_utf8) replace;
static typeof(&mpd_dash_plan_snapshot_track_with_list_utf8) plan_track;

typedef struct {
    mpd_xml_token tokens[1024];
    mpd_xml_resolved names[1024];
    mpd_xml_binding scope[1024];
    mpd_xml_name nesting[64];
    mpd_dash_track tracks[64];
} read_buffers;

static read_buffers source_buffers, fragment_buffers;
static uint8_t merged[8192];

static mpd_dash_workspace workspace(read_buffers *buffers)
{
    return (mpd_dash_workspace){
        buffers->tokens, buffers->names, 1024, buffers->nesting, 64,
        buffers->scope, 1024, buffers->tracks, 64, NULL, 0
    };
}

#define CHECK(expression) do { \
    if (!(expression)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expression); return 1; } \
} while (0)

static int token_value_is(const mpd_dash_snapshot *snapshot, int token, const char *value)
{
    if (token < 0 || token >= snapshot->document.token_count)
        return 0;
    const mpd_xml_token *span = snapshot->tokens + token;
    return (size_t)span->length == strlen(value) &&
        memcmp(snapshot->document.source + span->offset, value, (size_t)span->length) == 0;
}

static int check_small(void)
{
    static const uint8_t input[] =
        "<?xml version='1.0'?><MPD xmlns:x='http://www.w3.org/1999/xlink' xmlns:u='urn:params'>"
        "<Period x:href='urn:mpeg:dash:resolve-to-zero:2013'>"
        "<u:UrlQueryInfo x:href='hidden.xml'/></Period>"
        "<Period id='old' x:href='a.xml?a=1&amp;b=2' x:actuate='onRequest'><AdaptationSet/></Period>"
        "<Period id='later'><u:UrlQueryInfo x:href='settings.xml'/></Period></MPD>";
    static const uint8_t replacement[] =
        "<d:Period xmlns:d='urn:mpeg:dash:schema:mpd:2011' xmlns='' id='inserted' duration='PT1S'>"
        "<d:AdaptationSet><d:Representation id='video'/></d:AdaptationSet></d:Period>";
    static const uint8_t two_roots[] =
        "<Period xmlns='urn:mpeg:dash:schema:mpd:2011'/><Period xmlns='urn:mpeg:dash:schema:mpd:2011'/>";
    static const uint8_t wrong_type[] = "<Period xmlns='urn:another'/>";
    static const uint8_t unfinished[] = "<Period xmlns='urn:mpeg:dash:schema:mpd:2011'>";
    mpd_dash_workspace source = workspace(&source_buffers), scratch = workspace(&fragment_buffers);
    mpd_dash_snapshot snapshot;
    CHECK(read_snapshot(input, sizeof(input) - 1, 64, &source, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 0);
    mpd_dash_xlink link, next;
    CHECK(next_link(&snapshot, 0, &link) == 1 && link.kind == MPD_DASH_PERIOD);
    CHECK(token_value_is(&snapshot, link.href, "a.xml?a=1&amp;b=2"));
    CHECK(token_value_is(&snapshot, link.actuate, "onRequest"));
    CHECK(next_link(&snapshot, link.element + 1, &next) == 1 && next.kind == MPD_DASH_OTHER);
    CHECK(token_value_is(&snapshot, next.href, "settings.xml") && next.actuate == -1);
    CHECK(next_link(&snapshot, next.element + 1, &next) == 0);
    CHECK(replace(&snapshot, 0, replacement, sizeof(replacement) - 1, &scratch, NULL, 0) < 0);
    CHECK(replace(&snapshot, link.element, two_roots, sizeof(two_roots) - 1, &scratch, NULL, 0) < 0);
    CHECK(replace(&snapshot, link.element, wrong_type, sizeof(wrong_type) - 1, &scratch, NULL, 0) < 0);
    CHECK(replace(&snapshot, link.element, unfinished, sizeof(unfinished) - 1, &scratch, NULL, 0) < 0);
    int bytes = replace(&snapshot, link.element, replacement, sizeof(replacement) - 1, &scratch, NULL, 0);
    CHECK(bytes > 0 && (size_t)bytes < sizeof(merged));
    merged[0] = 0xff;
    CHECK(replace(&snapshot, link.element, replacement, sizeof(replacement) - 1,
        &scratch, merged, bytes - 1) == MPD_DASH_CAPACITY && merged[0] == 0xff);
    CHECK(replace(&snapshot, link.element, replacement, sizeof(replacement) - 1,
        &scratch, merged, bytes) == bytes);
    const mpd_xml_token open = snapshot.tokens[link.element];
    const mpd_xml_token close = snapshot.tokens[snapshot.names[link.element].after_token - 1];
    int end = close.offset + close.length;
    CHECK(memcmp(merged, input, (size_t)open.offset) == 0);
    CHECK(memcmp(merged + open.offset, replacement, sizeof(replacement) - 1) == 0);
    CHECK(memcmp(merged + open.offset + sizeof(replacement) - 1, input + end, sizeof(input) - 1 - end) == 0);
    CHECK(read_snapshot(merged, bytes, 64, &source, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 1);
    CHECK(next_link(&snapshot, 0, &link) == 1 && token_value_is(&snapshot, link.href, "settings.xml"));
    return 0;
}

static int check_default_namespace(void)
{
    static const uint8_t input[] =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' xmlns:x='http://www.w3.org/1999/xlink'>"
        "<Period x:href='a.xml'/></MPD>";
    static const uint8_t fragment[] =
        "<d:Period xmlns:d='urn:mpeg:dash:schema:mpd:2011'>"
        "<AdaptationSet><Representation id='extension'/></AdaptationSet></d:Period>";
    mpd_dash_workspace source = workspace(&source_buffers), scratch = workspace(&fragment_buffers);
    mpd_dash_snapshot snapshot;
    mpd_dash_xlink link;
    CHECK(read_snapshot(input, sizeof(input) - 1, 64, &source, NULL, &snapshot) == 0);
    CHECK(next_link(&snapshot, 0, &link) == 1);
    int bytes = replace(&snapshot, link.element, fragment, sizeof(fragment) - 1, &scratch, merged, sizeof(merged));
    CHECK(bytes > 0);
    CHECK(read_snapshot(merged, bytes, 64, &source, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 0);
    return 0;
}

static int read_bytes(const test_path_char *path, uint8_t *buffer, size_t capacity)
{
    FILE *file = test_path_open(path, TEST_PATH("rb"));
    if (!file)
        return -1;
    size_t bytes = fread(buffer, 1, capacity, file);
    int complete = feof(file) && !ferror(file);
    fclose(file);
    return complete ? (int)bytes : -1;
}

static int url_is(const uint8_t *urls, mpd_dash_location location, const char *file)
{
    static const char base[] = "https://example.test/a/b/";
    return (size_t)location.length == sizeof(base) - 1 + strlen(file) &&
        memcmp(urls + location.offset, base, sizeof(base) - 1) == 0 &&
        memcmp(urls + location.offset + sizeof(base) - 1, file, strlen(file)) == 0;
}

static int check_reference(const test_path_char *path, const test_path_char *remote, const test_path_char *output)
{
    static uint8_t input[8192], fragment[4096], urls[16384], temporary[4096];
    static mpd_dash_plan_segment segments[128];
    static mpd_dash_template_part parts[32];
    static mpd_dash_timeline_run runs[32];
    int input_length = read_bytes(path, input, sizeof(input));
    int fragment_length = read_bytes(remote, fragment, sizeof(fragment));
    CHECK(input_length > 0 && fragment_length > 0);
    mpd_dash_workspace source = workspace(&source_buffers), scratch = workspace(&fragment_buffers);
    mpd_dash_snapshot snapshot;
    CHECK(read_snapshot(input, input_length, 64, &source, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 8);
    mpd_dash_xlink link;
    CHECK(next_link(&snapshot, 0, &link) == 1 && link.kind == MPD_DASH_PERIOD);
    CHECK(token_value_is(&snapshot, link.href, "example_G11_remote.period.xml"));
    int bytes = replace(&snapshot, link.element, fragment, fragment_length, &scratch, merged, sizeof(merged));
    CHECK(bytes > 0);
    CHECK(read_snapshot(merged, bytes, 64, &source, NULL, &snapshot) == 0);
    CHECK(snapshot.document.track_count == 12 && next_link(&snapshot, 0, &link) == 0);

    static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd?token=t%2Fx#position";
    const mpd_dash_plan_options options = {
        .effective_url = effective_url, .effective_url_length = sizeof(effective_url) - 1,
        .max_references = 128, .max_declarations = 32
    };
    const mpd_dash_plan_workspace plan = {
        .segments = segments, .segment_capacity = 128, .urls = urls, .url_capacity = sizeof(urls),
        .scratch = temporary, .scratch_capacity = sizeof(temporary), .parts = parts, .part_capacity = 32,
        .runs = runs, .run_capacity = 32
    };
    const char *stem[] = {"ED_720_1M_MPEG2_video_", "ED_720_2M_MPEG2_video_", "ED_720_4M_MPEG2_video_", "ED_MPEG2_32k_"};
    for (int i = 0; i < 4; ++i) {
        mpd_dash_track_plan track;
        CHECK(plan_track(&snapshot, i + 4, &options, &plan, NULL, &track) == 0);
        CHECK(track.kind == MPD_DASH_ADDRESS_TEMPLATE && track.segment_count == (i == 3 ? 23 : 22));
        CHECK(track.timescale == (i == 3 ? 48000 : 12288) && track.presentation_time_offset == (i == 3 ? 0 : 1024));
        char name[64];
        snprintf(name, sizeof(name), "%sinit.mp4", stem[i]);
        CHECK(url_is(urls, track.initialization, name));
        for (int j = 0; j < track.segment_count; ++j) {
            snprintf(name, sizeof(name), "%s%d.mp4", stem[i], j + 1);
            CHECK(segments[j].number == j + 1 && url_is(urls, segments[j].resource, name));
        }
    }
    FILE *resolved = test_path_open(output, TEST_PATH("wb"));
    CHECK(resolved != NULL);
    size_t written = fwrite(merged, 1, (size_t)bytes, resolved);
    CHECK(fclose(resolved) == 0 && written == (size_t)bytes);
    return 0;
}

int test_main(int argc, test_path_char **argv)
{
    if (argc != 2 && argc != 5)
        return 2;
    test_library library = test_library_open(argv[1]);
    CHECK(library != NULL);
    read_snapshot = (typeof(read_snapshot))test_library_symbol(library, "mpd_dash_read_snapshot_utf8");
    next_link = (typeof(next_link))test_library_symbol(library, "mpd_dash_next_xlink_utf8");
    replace = (typeof(replace))test_library_symbol(library, "mpd_dash_replace_period_xlink_utf8");
    plan_track = (typeof(plan_track))test_library_symbol(library, "mpd_dash_plan_snapshot_track_with_list_utf8");
    CHECK(read_snapshot && next_link && replace && plan_track);
    CHECK(check_small() == 0);
    CHECK(check_default_namespace() == 0);
    if (argc == 5)
        CHECK(check_reference(argv[2], argv[3], argv[4]) == 0);
    return 0;
}
