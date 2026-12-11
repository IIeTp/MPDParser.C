#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mpdparser.h"
#include "mpd-log-stderr.h"
#include "media-c/mpd_media.h"
#include "native-test-platform.h"

static int32_t records, warnings, last_level, last_status;
static const char *last_component;
static char last_message[192];

static void capture(int32_t level, const char *component, const char *message, int32_t status)
{
    if (!component || !message || !*message)
        return;
    ++records;
    warnings += level == MPD_LOG_WARNING;
    last_level = level;
    last_component = component;
    last_status = status;
    snprintf(last_message, sizeof last_message, "%s", message);
}

int test_main(int argc, test_path_char **argv)
{
    if (argc != 2)
        return 2;
    test_library library = test_library_open(argv[1]);
    if (!library)
        return 2;
    if (!test_library_symbol(library, "mpd_hls_session_create") ||
        !test_library_symbol(library, "mpd_hls_session_begin_load") ||
        !test_library_symbol(library, "mpd_hls_session_advance")) {
        fputs("Native HLS session exports unavailable.\n", stderr);
        return 1;
    }
    typeof(&mpd_log_set_level) set_level = (typeof(set_level))test_library_symbol(library, "mpd_log_set_level");
    typeof(&mpd_log_get_level) get_level = (typeof(get_level))test_library_symbol(library, "mpd_log_get_level");
    typeof(&mpd_log_set_callback) set_callback = (typeof(set_callback))test_library_symbol(library, "mpd_log_set_callback");
    typeof(&mpd_hls_read_streamed_master_utf8) master =
        (typeof(master))test_library_symbol(library, "mpd_hls_read_streamed_master_utf8");
    typeof(&mpd_dash_read_snapshot_utf8) dash = (typeof(dash))test_library_symbol(library, "mpd_dash_read_snapshot_utf8");
    typeof(&mpd_hls_measure_media_storage_utf8) measure =
        (typeof(measure))test_library_symbol(library, "mpd_hls_measure_media_storage_utf8");
    typeof(&mpd_hls_read_compact_media_utf8) media =
        (typeof(media))test_library_symbol(library, "mpd_hls_read_compact_media_utf8");
    typeof(&mpd_parse_sidx_window) sidx = (typeof(sidx))test_library_symbol(library, "mpd_parse_sidx_window");
    if (!set_level || !get_level || !set_callback || !master || !dash || !measure || !media || !sidx) {
        fputs("Parser logging API unavailable.\n", stderr);
        return 1;
    }

    static const uint8_t input[] = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1000\nvariant.m3u8\n";
    mpd_hls_streamed_master result;
    mpd_hls_streamed_master_ref track;
    set_callback(capture);
    if (get_level() != 32 || master(input, sizeof input - 1, NULL, 0, &track, 1, NULL, &result) != 0 || records != 0)
        return 1;
    set_level(MPD_LOG_DEBUG);
    if (get_level() != 48 || master(input, sizeof input - 1, NULL, 0, &track, 1, NULL, &result) != 0 ||
        records != 1 || last_level != 48 || last_status != 0 || strcmp(last_component, "hls.master") != 0 ||
        !strstr(last_message, "tracks=1")) {
        fputs("HLS master log must include the parsed track count.\n", stderr);
        return 1;
    }
    if (dash(NULL, 0, 0, NULL, NULL, NULL) != MPD_DASH_INVALID || records != 2 ||
        last_level != 16 || last_status != MPD_DASH_INVALID || strcmp(last_component, "dash") != 0)
        return 1;
    set_level(MPD_LOG_QUIET);
    if (dash(NULL, 0, 0, NULL, NULL, NULL) != MPD_DASH_INVALID || records != 2)
        return 1;
    set_level(MPD_LOG_TRACE);
    set_callback(NULL);
    if (dash(NULL, 0, 0, NULL, NULL, NULL) != MPD_DASH_INVALID || records != 2)
        return 1;

    static const uint8_t invalid_duration[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "#EXTINF:bad,\nchunk.ts\n#EXTINF:bad,\nchunk.ts\n";
    mpd_hls_media_storage plan;
    if (measure(invalid_duration, sizeof invalid_duration - 1, NULL, 0, &plan) != 0)
        return 1;
    uint8_t bytes[128];
    mpd_hls_compact_run timing[2];
    const mpd_hls_compact_workspace workspace = {
        .media = {.bytes = bytes, .byte_capacity = sizeof bytes},
        .segments = {.runs = timing, .capacity = 2, .run_capacity = 2},
        .storage = &plan
    };
    mpd_hls_compact_snapshot snapshot;
    set_callback(capture);
    set_level(MPD_LOG_WARNING);
    if (media(invalid_duration, sizeof invalid_duration - 1, NULL, 0, NULL, &workspace, &snapshot) != 0 ||
        snapshot.media.segment_count != 2 || warnings != 1 || !strstr(last_message, "EXTINF")) {
        fputs("A recoverable EXTINF issue must report exactly one warning.\n", stderr);
        return 1;
    }

    static const uint8_t truncated_sidx[] = {0, 0, 0, 8, 's', 'i', 'd', 'x'};
    mpd_sidx_header header;
    const int32_t before_index = records;
    if (sidx(NULL, 0, 0, &header, NULL, 0, 32, 32, 0, INT32_MAX) != MPD_INDEX_MISSING ||
        records != before_index ||
        sidx(truncated_sidx, sizeof truncated_sidx, 0, &header, NULL, 0, 32, 32, 0, INT32_MAX) != MPD_INDEX_MALFORMED ||
        records != before_index + 1 || last_level != MPD_LOG_ERROR || !strstr(last_message, "SIDX")) {
        fputs("Malformed SIDX must report an error. An absent box is a probe.\n", stderr);
        return 1;
    }
    set_callback(mpd_log_write_stderr);
    set_level(MPD_LOG_ERROR);
    if (dash(NULL, 0, 0, NULL, NULL, NULL) != MPD_DASH_INVALID)
        return 1;
    set_callback(NULL);
    puts("DASH/HLS logging levels, statuses and callback removal passed.");
    return 0;
}
