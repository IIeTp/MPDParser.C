#include "mpd-dash-live.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    static const uint8_t input[] =
        "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011'><Period>"
        "<AdaptationSet mimeType='video/mp4'><Role value='m&#97;in'/><Role value='caption'/>"
        "<Representation id='a' bandwidth='10'><Role value='alternate'/></Representation>"
        "<Representation id='b' width='1024'/></AdaptationSet>"
        "<AdaptationSet><Role value='dub'/><Representation id='c'/></AdaptationSet></Period></MPD>";
    mpd_xml_token tokens[96];
    mpd_xml_resolved names[96];
    mpd_xml_name stack[8];
    mpd_xml_binding bindings[8];
    mpd_dash_track tracks[3];
    const mpd_dash_workspace workspace = {.tokens = tokens, .names = names, .token_capacity = 96,
        .nesting = stack, .max_depth = 8, .scope = bindings, .scope_capacity = 8, .tracks = tracks, .track_capacity = 3};
    mpd_dash_snapshot snapshot;
    assert(mpd_dash_read_snapshot_utf8(input, sizeof input - 1, 100, &workspace, NULL, &snapshot) == 0);
    assert(snapshot.document.track_count == 3);

    for (int32_t limit = 0; limit <= 4; ++limit) {
        mpd_dash_metadata_cache cache = {0};
        uint8_t scratch[256];
        int32_t saved_roles[3][4] = {0};
        for (int32_t ordinal = 0; ordinal < 3; ++ordinal) {
            int32_t expected_roles[4] = {0};
            mpd_dash_metadata expected, actual;
            const mpd_dash_track track = snapshot.tracks[ordinal];
            const int32_t scratch_capacity = ordinal == 1 && limit == 3 ? 1 : (int32_t)sizeof scratch;
            const int32_t expect_status = mpd_dash_track_metadata_utf8(snapshot.document.source,
                snapshot.document.source_length, snapshot.tokens, snapshot.names, snapshot.document.token_count,
                track.period, track.adaptation, track.representation, &expected, expected_roles, limit,
                scratch, scratch_capacity);
            const int32_t status = mpd_dash_track_metadata_cached_utf8(&snapshot, ordinal, &actual,
                saved_roles[ordinal], limit, scratch, scratch_capacity, &cache);
            assert(status == expect_status);
            assert(!memcmp(&actual, &expected, sizeof actual));
            assert(!memcmp(saved_roles[ordinal], expected_roles, sizeof expected_roles));
        }
    }
    puts("Cached DASH metadata preserves roles, scratch errors and distinct adaptations.");
    return 0;
}
