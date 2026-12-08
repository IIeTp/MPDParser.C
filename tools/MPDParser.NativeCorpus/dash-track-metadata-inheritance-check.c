#define WIN32_LEAN_AND_MEAN
#include "native-test-platform.h"
#include <stdio.h>

#include "mpdparser.h"

int test_main(int argc, test_path_char **argv)
{
    if (argc != 2)
        return 2;
    test_library library = test_library_open(argv[1]);
    if (!library)
        return 2;
    const typeof(&mpd_dash_read_snapshot_utf8) read =
        (typeof(read))test_library_symbol(library, "mpd_dash_read_snapshot_utf8");
    const typeof(&mpd_dash_track_metadata_utf8) metadata =
        (typeof(metadata))test_library_symbol(library, "mpd_dash_track_metadata_utf8");
    const typeof(&mpd_dash_track_metadata_cached_utf8) cached =
        (typeof(cached))test_library_symbol(library, "mpd_dash_track_metadata_cached_utf8");
    static const uint8_t input[] =
        "<MPD><Period><AdaptationSet width='960' height='540'>"
        "<Representation id='inherited'/><Representation id='override' width='640'/>"
        "</AdaptationSet><AdaptationSet><Representation id='absent'/></AdaptationSet></Period></MPD>";
    mpd_xml_token tokens[64];
    mpd_xml_resolved names[64];
    mpd_xml_name depth[16];
    mpd_xml_binding scope[32];
    mpd_dash_track tracks[3];
    const mpd_dash_workspace parse = {
        .tokens = tokens, .names = names, .token_capacity = 64,
        .nesting = depth, .max_depth = 16, .scope = scope, .scope_capacity = 32,
        .tracks = tracks, .track_capacity = 3
    };
    mpd_dash_snapshot snapshot;
    const int32_t widths[] = {960, 640, 0}, heights[] = {540, 540, 0};
    bool ok = read && metadata && cached &&
        read(input, (int32_t)sizeof(input) - 1, 64, &parse, NULL, &snapshot) == 0 &&
        snapshot.document.track_count == 3;
    mpd_dash_metadata_cache cache = {0};
    for (int32_t i = 0; i < 3 && ok; ++i) {
        mpd_dash_metadata direct, other;
        ok = metadata(snapshot.document.source, snapshot.document.source_length, tokens, names,
            snapshot.document.token_count, tracks[i].period, tracks[i].adaptation, tracks[i].representation,
            &direct, NULL, 0, NULL, 0) == 0 &&
            cached(&snapshot, i, &other, NULL, 0, NULL, 0, &cache) == 0 &&
            direct.width == widths[i] && direct.height == heights[i] &&
            other.width == direct.width && other.height == direct.height;
        if (!ok)
            fprintf(stderr, "Track %d lost declared dimensions: expected %d x %d.\n", i, widths[i], heights[i]);
    }
    test_library_close(library);
    if (ok)
        puts("DASH inherited, direct and absent dimensions agree in both metadata readers.");
    return ok ? 0 : 1;
}
