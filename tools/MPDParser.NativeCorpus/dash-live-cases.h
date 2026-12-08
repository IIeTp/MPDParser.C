#ifndef MPD_DASH_LIVE_CASES_H
#define MPD_DASH_LIVE_CASES_H

#include "mpd-dash-live.h"

#include <stdio.h>
#include <string.h>
#include "native-test-platform.h"

static bool dash_live_cases(test_library candidate)
{
    typedef typeof(&mpd_dash_read_snapshot_utf8) read_fn;
    typedef typeof(&mpd_dash_read_period_start_utf8) start_fn;
    typedef typeof(&mpd_dash_live_window) window_fn;
    typedef typeof(&mpd_dash_parse_availability_offset_utf8) offset_fn;

    read_fn read = (read_fn)test_library_symbol(candidate, "mpd_dash_read_snapshot_utf8");
    start_fn start = (start_fn)test_library_symbol(candidate, "mpd_dash_read_period_start_utf8");
    window_fn window = (window_fn)test_library_symbol(candidate, "mpd_dash_live_window");
    offset_fn offset = (offset_fn)test_library_symbol(candidate, "mpd_dash_parse_availability_offset_utf8");
    if (!read || !start || !window || !offset) {
        fputs("DASH live exports are missing\n", stderr);
        return false;
    }

    static const uint8_t input[] =
        "<MPD type=\"&#x44;ynamic\" availabilityStartTime=\"1970-01-01\""
        " publishTime=\"1970-01-01T04:30:45.123456789+04:30\" timeShiftBufferDepth=\"PT3S\""
        " minimumUpdatePeriod=\"PT4S\" availabilityTimeOffset=\"+1.25e0\""
        " availabilityTimeComplete=\"FALSE\" mediaPresentationDuration=\"PT30S\">"
        "<Period start=\"PT2S\" duration=\"PT6S\"><AdaptationSet><Representation/></AdaptationSet></Period>"
        "<Period id=\"next\"><AdaptationSet><Representation/></AdaptationSet></Period></MPD>";
    static const uint8_t changed[] = "<MPD type=\"dynamic\" availabilityStartTime=\"bad\"><Period/></MPD>";
    static const uint8_t invalid[] = "<MPD><Period></MPD>";
    static const int64_t epoch = INT64_C(621355968000000000);
    static const int64_t second = INT64_C(10000000);

    uint8_t bom[sizeof input + 2] = {0xef, 0xbb, 0xbf};
    for (size_t i = 0; i < sizeof input - 1; ++i)
        bom[i + 3] = input[i];

    mpd_xml_token tokens[2][64];
    mpd_xml_resolved names[2][64];
    mpd_xml_name nesting[16];
    mpd_xml_binding scope[32];
    mpd_dash_track tracks[2][4];
    mpd_dash_workspace work[2];
    for (int i = 0; i < 2; ++i) {
        work[i] = (mpd_dash_workspace){
            .tokens = tokens[i], .names = names[i], .token_capacity = 64,
            .nesting = nesting, .max_depth = 16, .scope = scope, .scope_capacity = 32,
            .tracks = tracks[i], .track_capacity = 4
        };
    }

    mpd_dash_snapshot snapshot = {0}, refresh = {0};
    bool ok = read(input, (int32_t)sizeof input - 1, 16, work, NULL, &snapshot) == 0 &&
        snapshot.live.flags == (MPD_DASH_LIVE_DYNAMIC | MPD_DASH_LIVE_AVAILABILITY_START | MPD_DASH_LIVE_PUBLISH_TIME |
            MPD_DASH_LIVE_BUFFER_DEPTH | MPD_DASH_LIVE_UPDATE_PERIOD | MPD_DASH_LIVE_OFFSET |
            MPD_DASH_LIVE_COMPLETE | MPD_DASH_LIVE_PRESENTATION_DURATION) &&
        snapshot.live.availability_start_utc_ticks == epoch &&
        snapshot.live.publish_utc_ticks == epoch + INT64_C(451234567) &&
        snapshot.live.buffer_depth_ticks == 3 * second && snapshot.live.update_period_ticks == 4 * second &&
        snapshot.live.availability_time_offset_ticks == INT64_C(12500000) &&
        snapshot.live.presentation_duration_ticks == 30 * second &&
        snapshot.document.track_count == 2;
    int64_t inferred = -1;
    ok = ok && start(&snapshot.document, snapshot.tokens, snapshot.names, snapshot.tracks[1].period, &inferred) == 1 &&
        inferred == 8 * second;

    ok = ok && read(bom, (int32_t)sizeof bom, 16, work + 1, &snapshot, &refresh) == MPD_DASH_SNAPSHOT_REUSED &&
        refresh.tokens == snapshot.tokens && refresh.input == snapshot.input;

    uint8_t published[sizeof input], modified[sizeof input];
    memcpy(published, input, sizeof input);
    memcpy(modified, input, sizeof input);
    char *seconds = strstr((char *)published, "45.123456789");
    char *period = strstr((char *)modified, "duration=\"PT6S\"");
    if (!seconds || !period)
        return false;
    seconds[1] = '6';
    period[sizeof("duration=\"PT") - 1] = '7';
    work[1].scope_capacity = 1;
    const size_t records = (size_t)snapshot.document.token_count;
    ok = ok && read(published, (int32_t)sizeof published - 1, 16, work + 1, &snapshot, &refresh) == 0 &&
        refresh.input == published && refresh.document.source == published && refresh.document.token_count == (int32_t)records &&
        refresh.live.publish_utc_ticks == snapshot.live.publish_utc_ticks + second &&
        memcmp(refresh.tokens, snapshot.tokens, records * sizeof(*refresh.tokens)) == 0 &&
        memcmp(refresh.names, snapshot.names, records * sizeof(*refresh.names)) == 0 &&
        refresh.document.track_count == snapshot.document.track_count &&
        memcmp(refresh.tracks, snapshot.tracks, (size_t)snapshot.document.track_count * sizeof(*refresh.tracks)) == 0;
    ok = ok && read(modified, (int32_t)sizeof modified - 1, 16, work + 1, &snapshot, &refresh) == MPD_DASH_CAPACITY &&
        refresh.input == published && refresh.live.publish_utc_ticks == snapshot.live.publish_utc_ticks + second;
    work[1].scope_capacity = 32;
    work[1].max_depth = 8;
    ok = ok && read(input, (int32_t)sizeof input - 1, 16, work + 1, &snapshot, &refresh) == 0 &&
        refresh.tokens != snapshot.tokens;
    ok = ok && read(invalid, (int32_t)sizeof invalid - 1, 16, work + 1, &snapshot, &snapshot) == MPD_DASH_INVALID &&
        snapshot.input == input && snapshot.document.track_count == 2;
    ok = ok && read(changed, (int32_t)sizeof changed - 1, 16, work + 1, &snapshot, &refresh) == 0 &&
        refresh.document.track_count == 0 && refresh.live.flags == MPD_DASH_LIVE_DYNAMIC;

    mpd_dash_live_timing timing = {
        .now_utc_ticks = epoch + 7 * second,
        .period_start_ticks = 2 * second,
        .timescale = 10,
        .presentation_time_offset = 100,
        .numbered_start_time = 100,
        .numbered_duration = 20,
        .numbered_count = INT64_MAX
    };
    mpd_dash_live_range range;
    const mpd_dash_timeline_run runs[] = {{100, 20, 2}, {140, 20, 3}};
    ok = ok && window(&snapshot.live, &timing, runs, 2, &range) == 0 && range.first == 1 && range.last == 3 &&
        window(&snapshot.live, &timing, NULL, 0, &range) == 0 && range.first == 1 && range.last == 3 &&
        window(&refresh.live, &timing, NULL, 0, &range) == MPD_DASH_LIVE_UNTIMED;

    timing.flags = MPD_DASH_LIVE_EFFECTIVE_OFFSET;
    timing.availability_time_offset_ticks = -INT64_C(15000000);
    ok = ok && window(&snapshot.live, &timing, runs, 2, &range) == 0 && range.first == 1 && range.last == 1;
    timing.availability_time_offset_ticks = INT64_MAX;
    ok = ok && window(&snapshot.live, &timing, NULL, 0, &range) == 0 && range.first == 1 && range.last == INT64_MAX;

    mpd_dash_live_metadata bounded = {
        .availability_start_utc_ticks = epoch,
        .flags = MPD_DASH_LIVE_DYNAMIC | MPD_DASH_LIVE_AVAILABILITY_START
    };
    timing = (mpd_dash_live_timing){
        .now_utc_ticks = epoch + INT64_C(6666666), .timescale = 3, .numbered_duration = 1, .numbered_count = 3
    };
    ok = ok && window(&bounded, &timing, NULL, 0, &range) == 0 && range.first == 1 && range.last == 1;
    ++timing.now_utc_ticks;
    ok = ok && window(&bounded, &timing, NULL, 0, &range) == 0 && range.first == 1 && range.last == 2;

    int64_t ticks = 0;
    ok = ok && offset((const uint8_t *)"922337203685.4775806", 20, &ticks) == 1 && ticks == INT64_MAX - 1 &&
        offset((const uint8_t *)"922337203685.4775807", 20, &ticks) == 0 &&
        offset((const uint8_t *)" -2.5e-1 ", 9, &ticks) == 1 && ticks == -2500000 &&
        offset((const uint8_t *)"INF", 3, &ticks) == 1 && ticks == INT64_MAX;
    if (!ok)
        fputs("DASH live metadata, refresh or window did not match expectations\n", stderr);
    return ok;
}

#endif
