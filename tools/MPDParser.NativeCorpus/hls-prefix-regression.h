#ifndef MPD_HLS_PREFIX_REGRESSION_H
#define MPD_HLS_PREFIX_REGRESSION_H

#include <stdio.h>
#include <string.h>

#include "mpd-hls-compact.h"

typedef typeof(&mpd_hls_write_prefixed_url_utf8) hls_prefix_writer;
typedef typeof(&mpd_hls_write_compact_media_row_utf8) hls_row_writer;

static bool hls_prefix_text(hls_prefix_writer write, mpd_hls_live_text prefix,
    mpd_hls_live_text url, const char *expected)
{
    uint8_t bytes[256];
    const int32_t length = (int32_t)strlen(expected);
    return write(prefix, url, NULL, 0) == length &&
        write(prefix, url, bytes, length - 1) == MPD_HLS_CAPACITY &&
        write(prefix, url, bytes, length) == length &&
        !memcmp(bytes, expected, (size_t)length);
}

static bool hls_prefix_row(hls_row_writer write, const mpd_hls_compact_snapshot *view, bool part, int32_t ordinal,
    mpd_hls_live_segment *row, const char *expected)
{
    uint8_t bytes[256];
    const int32_t length = (int32_t)strlen(expected);
    return write(view, part, ordinal, NULL, NULL, 0) == length &&
        write(view, part, ordinal, NULL, bytes, length - 1) == MPD_HLS_CAPACITY &&
        write(view, part, ordinal, row, bytes, length) == length &&
        !memcmp(bytes, expected, (size_t)length);
}

typedef struct {
    mpd_hls_line segment_urls[4], part_urls[2];
    mpd_hls_compact_run segments[4], parts[2];
    mpd_hls_live_map maps[2];
    mpd_hls_live_key keys[2];
    mpd_hls_compact_span history[2];
    uint8_t bytes[512];
} hls_prefix_storage;

static mpd_hls_compact_workspace hls_prefix_workspace(hls_prefix_storage *block)
{
    return (mpd_hls_compact_workspace){
        .media = {.maps = block->maps, .map_capacity = 2, .keys = block->keys, .key_capacity = 2,
            .bytes = block->bytes, .byte_capacity = sizeof block->bytes},
        .segments = {.urls = block->segment_urls, .runs = block->segments, .capacity = 4,
            .url_capacity = 4, .run_capacity = 4},
        .parts = {.urls = block->part_urls, .runs = block->parts, .capacity = 2,
            .url_capacity = 2, .run_capacity = 2},
        .history = block->history, .history_capacity = 2
    };
}

static bool hls_test_prefix_playback(typeof(&mpd_hls_read_compact_media_utf8) read,
    hls_row_writer row_at, typeof(&mpd_hls_read_streamed_master_utf8) read_master,
    hls_prefix_writer write)
{
    static const char base[] = "https://cdn.test/live/common-directory/master.m3u8?x=1";
    static const char other_base[] = "https://cdn.test/live/other-directory/master.m3u8";
    static const char media[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin\"\n"
        "#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:4,\n#EXT-X-BYTERANGE:5@10\n./chunk.m4s\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5\nnested/../chunk.m4s\n"
        "#EXT-X-PART:DURATION=1,URI=\"part.m4s\"\n";
    static const char delta[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-SKIP:SKIPPED-SEGMENTS=2\n"
        "#EXTINF:4,\nnew.m4s\n";
    static const char full[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXTINF:4,\n./chunk.m4s\n#EXTINF:4,\nnested/../chunk.m4s\n";
    static const char master[] =
        "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=200000\n./v1.m3u8?q=1\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=300000\nhttps://cdn.test/live/common-directory/v2.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=400000\n../other.m3u8\n";

    hls_prefix_storage seed_block, next_block;
    const mpd_hls_compact_workspace work = hls_prefix_workspace(&seed_block);
    const mpd_hls_compact_workspace next_work = hls_prefix_workspace(&next_block);
    mpd_hls_compact_snapshot view, next;
    mpd_hls_live_segment row;
    bool ok = read((const uint8_t *)media, sizeof media - 1, (const uint8_t *)base, sizeof base - 1,
        NULL, &work, &view) == 0 && view.segments.prefix.length > 0;
    ok = ok && view.media.segment_count == 2 && view.media.part_count == 1 &&
        view.media.map_count == 1 && view.media.key_count == 1 &&
        hls_prefix_row(row_at, &view, false, 0, &row, "https://cdn.test/live/common-directory/chunk.m4s") &&
        hls_prefix_row(row_at, &view, false, 1, &row, "https://cdn.test/live/common-directory/chunk.m4s") && row.range.start == 15 && row.range.end == 20 &&
        hls_prefix_row(row_at, &view, true, 0, &row, "https://cdn.test/live/common-directory/part.m4s") &&
        hls_prefix_text(write, view.segments.prefix, view.media.maps[0].url, "https://cdn.test/live/common-directory/init.mp4") &&
        hls_prefix_text(write, view.segments.prefix, view.media.keys[0].fields[MPD_HLS_LIVE_KEY_URI],
            "https://cdn.test/live/common-directory/key.bin");
    ok = ok && read((const uint8_t *)delta, sizeof delta - 1, (const uint8_t *)base, sizeof base - 1,
        &view, &next_work, &next) == 0 && next.media.segment_count == 3 && next.media.key_count == 1 &&
        hls_prefix_row(row_at, &next, false, 0, &row, "https://cdn.test/live/common-directory/chunk.m4s") &&
        row.key == 0 &&
        hls_prefix_text(write, next.segments.prefix, next.media.keys[row.key].fields[MPD_HLS_LIVE_KEY_URI],
            "https://cdn.test/live/common-directory/key.bin");
    ok = ok && read((const uint8_t *)full, sizeof full - 1, (const uint8_t *)base, sizeof base - 1,
        NULL, &work, &view) == 0;
    ok = ok && read((const uint8_t *)delta, sizeof delta - 1, (const uint8_t *)base, sizeof base - 1,
        &view, &next_work, &next) == 0 &&
        hls_prefix_row(row_at, &next, false, 0, &row, "https://cdn.test/live/common-directory/chunk.m4s");
    ok = ok && read((const uint8_t *)delta, sizeof delta - 1, (const uint8_t *)other_base, sizeof other_base - 1,
        &view, &next_work, &next) == 0 && next.media.segment_count == 3 && next.history_count == 1 &&
        next.history[0].rows.text == seed_block.bytes;
    memset(&view, 0, sizeof view);
    ok = ok && hls_prefix_row(row_at, &next, false, 0, &row, "https://cdn.test/live/common-directory/chunk.m4s") &&
        hls_prefix_row(row_at, &next, false, 2, &row, "https://cdn.test/live/other-directory/new.m4s") &&
        next.media.map_count == 1 &&
        hls_prefix_text(write, next.segments.prefix, next.media.maps[0].url, "https://cdn.test/live/common-directory/init.mp4");

    uint8_t bytes[256];
    mpd_hls_streamed_master_ref tracks[3];
    mpd_hls_resolved_url rows[3];
    const mpd_hls_url_workspace urls = {.rows = rows, .row_capacity = 3, .bytes = bytes, .byte_capacity = (int32_t)sizeof bytes};
    mpd_hls_streamed_master master_view;
    ok = ok && read_master((const uint8_t *)master, sizeof master - 1, (const uint8_t *)base, sizeof base - 1,
        tracks, 3, &urls, &master_view) == 0 && master_view.document.url_count == 3 &&
        rows[0].url.length > 0 && rows[1].url.length < 0 && rows[2].url.length > 0;
    ok = ok && hls_prefix_text(write, master_view.url_prefix, (mpd_hls_live_text){bytes + rows[0].url.start, rows[0].url.length},
        "https://cdn.test/live/common-directory/v1.m3u8?q=1") &&
        hls_prefix_text(write, master_view.url_prefix, (mpd_hls_live_text){bytes + rows[1].url.start, rows[1].url.length},
            "https://cdn.test/live/common-directory/v2.m3u8") &&
        hls_prefix_text(write, master_view.url_prefix, (mpd_hls_live_text){bytes + rows[2].url.start, rows[2].url.length},
            "https://cdn.test/live/other.m3u8");
    if (!ok)
        fprintf(stderr, "HLS shared URL prefix, normalization, ownership or delta regression.\n");
    return ok;
}

#endif
