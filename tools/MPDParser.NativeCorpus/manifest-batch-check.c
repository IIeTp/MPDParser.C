#include "mpdparser.h"
#include "native-test-platform.h"
#include <assert.h>
#include <stdatomic.h>

static atomic_uint callbacks, workers;
static thread_local bool seen;

static void record(int32_t level, const char *component, const char *message, int32_t status)
{
    (void)message;
    if (level != MPD_LOG_DEBUG || status != 0 || strcmp(component, "hls.master"))
        return;
    if (!seen) {
        seen = true;
        atomic_fetch_add(&workers, 1);
    }
    atomic_fetch_add(&callbacks, 1);
}

int test_main(int argc, test_path_char **argv)
{
    assert(argc == 2);
    test_library lib = test_library_open(argv[1]);
    assert(lib);
    typeof(&mpd_read_manifest_batch_utf8) batch =
        (typeof(batch))test_library_symbol(lib, "mpd_read_manifest_batch_utf8");
    typeof(&mpd_log_set_level) level = (typeof(level))test_library_symbol(lib, "mpd_log_set_level");
    typeof(&mpd_log_set_callback) sink = (typeof(sink))test_library_symbol(lib, "mpd_log_set_callback");
    assert(batch && level && sink);
    assert(batch(NULL, 0, 4) == 0 && batch(NULL, 1, 4) < 0 && batch(NULL, -1, 4) < 0);

    static const uint8_t input[] = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1000\nvariant.m3u8\n";
    enum { count = 97 };
    mpd_manifest_request jobs[count];
    mpd_hls_streamed_master outputs[count];
    mpd_hls_streamed_master_ref tracks[count];
    for (int i = 0; i < count; ++i)
        jobs[i] = (mpd_manifest_request){.kind = MPD_MANIFEST_HLS_MASTER, .source = input,
            .length = sizeof input - 1, .status = -777,
            .master = {.tracks = tracks + i, .track_capacity = 1, .result = outputs + i}};
    assert(batch(jobs, count, 0) < 0 && batch(jobs, count, -1) < 0 && jobs[0].status == -777);
    level(MPD_LOG_DEBUG);
    sink(record);
    assert(batch(jobs, count, 4) == 4);
    sink(NULL);
    assert(atomic_load(&callbacks) == count && atomic_load(&workers) == 4);
    for (int i = 0; i < count; ++i) {
        assert(jobs[i].status == 0 && outputs[i].tracks == tracks + i);
        assert(outputs[i].document.playlist.track_count == 1);
    }
    assert(batch(jobs, 1, INT32_MAX) == 1 && batch(jobs, 2, INT32_MAX) == 2);

    static const uint8_t xml[] = "<MPD><Period><AdaptationSet><Representation bandwidth='1'/>"
        "</AdaptationSet></Period></MPD>";
    mpd_xml_token tokens[32];
    mpd_xml_resolved names[32];
    mpd_xml_name nesting[16];
    mpd_xml_binding scope[16];
    mpd_dash_track track;
    mpd_dash_workspace workspace = {.tokens = tokens, .names = names, .token_capacity = 32,
        .nesting = nesting, .max_depth = 16, .scope = scope, .scope_capacity = 16,
        .tracks = &track, .track_capacity = 1};
    mpd_dash_snapshot snapshot;
    jobs[0].kind = -1;
    jobs[1] = (mpd_manifest_request){.kind = MPD_MANIFEST_DASH, .source = xml, .length = sizeof xml - 1,
        .dash = {.max_items = 100, .workspace = &workspace, .result = &snapshot}};
    jobs[2].length = -1;
    jobs[3].master.track_capacity = 0;
    jobs[4].master.result = NULL;
    jobs[5].status = -999;
    assert(batch(jobs, 6, 3) == 3);
    assert(jobs[0].status == MPD_MANIFEST_INVALID && jobs[1].status == 0);
    assert(snapshot.document.track_count == 1 && snapshot.tracks == &track);
    assert(jobs[2].status < 0 && jobs[3].status == MPD_HLS_CAPACITY && jobs[4].status < 0);
    assert(jobs[5].status == 0 && outputs[5].tracks == tracks + 5);
    jobs[1].dash.previous = &snapshot;
    assert(batch(jobs, 6, 1) == 1 && jobs[1].status == MPD_DASH_SNAPSHOT_REUSED);
    jobs[1].dash.previous = NULL;
    jobs[1].kind = MPD_MANIFEST_DASH_SPARSE;
    assert(batch(jobs, 6, 2) == 2 && jobs[1].status == 0 && snapshot.document.track_count == 1);
    test_library_close(lib);
    puts("Mixed manifest batch, independent statuses and four parser threads passed");
    return 0;
}
