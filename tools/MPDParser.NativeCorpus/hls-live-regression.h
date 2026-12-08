#ifndef MPD_HLS_LIVE_REGRESSION_H
#define MPD_HLS_LIVE_REGRESSION_H

#include <stdio.h>
#include <string.h>

#include "mpd-hls-compact.h"

typedef struct {
    mpd_hls_line segment_urls[8], part_urls[8];
    mpd_hls_compact_run segments[8], parts[8];
    mpd_hls_compact_span history[8];
    mpd_hls_live_map maps[8];
    mpd_hls_live_key keys[8];
    mpd_hls_live_declaration declarations[8];
    uint8_t bytes[2048];
} live_regression_storage;

static mpd_hls_compact_workspace live_test_workspace(live_regression_storage *storage)
{
    return (mpd_hls_compact_workspace){
        .media = {
            .maps = storage->maps, .map_capacity = 8, .keys = storage->keys, .key_capacity = 8,
            .declarations = storage->declarations, .declaration_capacity = 8,
            .bytes = storage->bytes, .byte_capacity = sizeof storage->bytes
        },
        .segments = {
            .urls = storage->segment_urls, .runs = storage->segments,
            .capacity = 8, .url_capacity = 8, .run_capacity = 8
        },
        .parts = {
            .urls = storage->part_urls, .runs = storage->parts,
            .capacity = 8, .url_capacity = 8, .run_capacity = 8
        },
        .history = storage->history, .history_capacity = 8
    };
}

static bool live_test_text(mpd_hls_live_text value, const char *expected)
{
    return value.length == (int32_t)strlen(expected) && memcmp(value.bytes, expected, (size_t)value.length) == 0;
}

static bool live_test_url(typeof(&mpd_hls_write_prefixed_url_utf8) write,
    const mpd_hls_compact_snapshot *view, mpd_hls_live_text url, const char *expected)
{
    uint8_t rendered[128];
    const int32_t length = write(view->segments.prefix, url, rendered, sizeof rendered);
    return length > 0 && live_test_text((mpd_hls_live_text){rendered, length}, expected);
}

static bool live_test_delta(typeof(&mpd_hls_read_compact_media_utf8) read,
    typeof(&mpd_hls_write_compact_media_row_utf8) read_row, typeof(&mpd_hls_write_prefixed_url_utf8) write_url)
{
    static const char base[] = "https://cdn.test/live/main/index.m3u8?auth=a%2Fb";
    static const char previous[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:40\n#EXT-X-DISCONTINUITY-SEQUENCE:3\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"../key.bin\",IV=0x1\n#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"4@0\"\n"
        "#EXT-X-PROGRAM-DATE-TIME:2025-01-01T04:05:06Z\n"
        "#EXT-X-DATERANGE:ID=\"retain\",START-DATE=\"2025-01-01T04:05:06Z\"\n"
        "#EXT-X-DATERANGE:ID=\"expired\",START-DATE=\"2025-01-01T04:05:06Z\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@10\nchunk.mp4\n#EXT-X-DISCONTINUITY\n"
        "#EXT-X-PART:URI=\"old-part.m4s\",DURATION=1,INDEPENDENT=YES\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5\nchunk.mp4\n";
    static const char delta[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:40\n#EXT-X-DISCONTINUITY-SEQUENCE:3\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=2,RECENTLY-REMOVED-DATERANGES=\"expired\"\n"
        "#EXT-X-SERVER-CONTROL:HOLD-BACK=12,PART-HOLD-BACK=1.5,CAN-SKIP-UNTIL=24,CAN-BLOCK-RELOAD=YES,"
        "CAN-SKIP-DATERANGES=YES\n#EXT-X-PART-INF:PART-TARGET=1\n"
        "#EXT-X-DATERANGE:ID=\"retain\",END-DATE=\"2025-01-01T04:05:10Z\"\n"
        "#EXT-X-PART:URI=\"part.m4s\",DURATION=1,INDEPENDENT=YES\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5\n./chunk.mp4\n"
        "#EXT-X-KEY:METHOD=NONE\n#EXT-X-MAP:URI=\"../next-init.mp4\"\n"
        "#EXT-X-PART:URI=\"next.m4s\",DURATION=1,BYTERANGE=\"10@40\"\n"
        "#EXT-X-PART:URI=\"./next.m4s\",DURATION=1,BYTERANGE=\"10\",GAP=YES\n"
        "#EXT-X-PRELOAD-HINT:TYPE=PART,URI=\"../following.m4s\"\n"
        "#EXT-X-RENDITION-REPORT:URI=\"//audio.test/live.m3u8\",LAST-MSN=43,LAST-PART=1\n";
    static const char too_large[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:9223372036854775807\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=1\n#EXTINF:1,\nlast.ts\n";
    static const char maximum_sequence[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:9223372036854775807\n#EXTINF:1,\nlast.ts\n";
    live_regression_storage one, two;
    mpd_hls_compact_workspace first = live_test_workspace(&one), second = live_test_workspace(&two);
    mpd_hls_compact_snapshot old, next;
    const mpd_hls_live_snapshot *live = &next.media;
    uint8_t rendered[128];
    mpd_hls_live_segment segment0, segment1, segment2, part0, part1, part2, part3;
    const uint8_t *base_bytes = (const uint8_t *)base;
    int32_t base_length = (int32_t)sizeof base - 1;
    bool ok = read((const uint8_t *)previous, (int32_t)sizeof previous - 1, base_bytes, base_length, NULL, &first,
                   &old) == 0 && old.media.segment_count == 2 && old.media.part_count == 1 &&
        old.media.target_duration == 4 && old.media.hold_back == 12 &&
        read_row(&old, false, 0, &segment0, rendered, sizeof rendered) > 0 &&
        segment0.program_date_time == INT64_C(638713011060000000);
    ok = ok && read((const uint8_t *)delta, (int32_t)sizeof delta - 1, base_bytes, base_length, NULL, &second,
                     &next) == MPD_HLS_LIVE_MISSING_HISTORY && live->segment_count == 0;
    mpd_hls_compact_workspace short_work = second;
    short_work.segments.capacity = 0;
    ok = ok && read((const uint8_t *)delta, (int32_t)sizeof delta - 1, base_bytes, base_length, &old, &short_work,
                     &next) == MPD_HLS_CAPACITY && old.media.segment_count == 2 && live->segment_count == 0;
    ok = ok && read((const uint8_t *)delta, (int32_t)sizeof delta - 1, base_bytes, base_length, &old, &second,
                     &next) == 0;
    memset(&old, 0, sizeof old);
    ok = ok && live->segment_count == 3 && live->part_count == 4 && live->media_sequence == 40 &&
        live->discontinuity_sequence == 3 && live->skipped_segments == 2 && live->duration == 12 &&
        live->hold_back == 12 && live->part_hold_back == 1.5 && live->part_target == 1 && live->can_skip_until == 24 &&
        (live->flags & MPD_HLS_LIVE_CAN_BLOCK_RELOAD) && (live->flags & MPD_HLS_LIVE_CAN_SKIP_DATE_RANGES) &&
        live_test_text(live->removed_date_ranges, "expired") &&
        read_row(&next, false, 0, &segment0, rendered, sizeof rendered) > 0 &&
        segment0.sequence == 40 && segment0.discontinuity == 3 &&
        live_test_text(segment0.url, "https://cdn.test/live/main/chunk.mp4") &&
        read_row(&next, false, 1, &segment1, rendered, sizeof rendered) > 0 &&
        segment1.sequence == 41 && segment1.range.start == 15 &&
        read_row(&next, false, 2, &segment2, rendered, sizeof rendered) > 0 &&
        segment2.sequence == 42 && segment2.discontinuity == 4 &&
        segment2.range.start == 20 && segment2.range.end == 25 &&
        segment2.map >= 0 && segment2.map < live->map_count &&
        segment2.key >= 0 && segment2.key < live->key_count &&
        live_test_url(write_url, &next, live->maps[segment2.map].url, "https://cdn.test/live/main/init.mp4") &&
        live_test_url(write_url, &next, live->keys[segment2.key].fields[MPD_HLS_LIVE_KEY_URI],
            "https://cdn.test/live/key.bin") &&
        live->keys[segment2.key].has_iv == 1 && live->keys[segment2.key].iv[15] == 1 &&
        read_row(&next, true, 0, &part0, rendered, sizeof rendered) > 0 && (part0.flags & MPD_HLS_LIVE_SUPERSEDED) &&
        read_row(&next, true, 1, &part1, rendered, sizeof rendered) > 0 && (part1.flags & MPD_HLS_LIVE_SUPERSEDED) &&
        read_row(&next, true, 2, &part2, rendered, sizeof rendered) > 0 &&
        part2.sequence == 43 && part2.part_index == 0 && part2.key == -1 &&
        read_row(&next, true, 3, &part3, rendered, sizeof rendered) > 0 &&
        part3.sequence == 43 && part3.part_index == 1 && part3.range.start == 50 &&
        part3.range.end == 60 && (part3.flags & MPD_HLS_LIVE_GAP) &&
        part2.map >= 0 && part2.map < live->map_count &&
        live_test_url(write_url, &next, live->maps[part2.map].url, "https://cdn.test/live/next-init.mp4");
    if (ok) {
        int date_ranges = 0, reports = 0, hints = 0;
        for (int32_t i = 0; i < live->declaration_count; ++i) {
            const mpd_hls_live_declaration *row = live->declarations + i;
            if (row->kind == MPD_HLS_TAG_DATE_RANGE) {
                ++date_ranges;
                ok = ok && live_test_text(row->id, "retain") && live_test_text(row->attributes,
                    "ID=\"retain\",END-DATE=\"2025-01-01T04:05:10Z\",START-DATE=\"2025-01-01T04:05:06Z\"");
            } else if (row->kind == MPD_HLS_TAG_RENDITION_REPORT) {
                ++reports;
                ok = ok && row->last_msn == 43 && row->last_part == 1 &&
                    live_test_url(write_url, &next, row->url, "https://audio.test/live.m3u8");
            } else if (row->kind == MPD_HLS_TAG_PRELOAD_HINT) {
                ++hints;
                ok = ok && live_test_url(write_url, &next, row->url, "https://cdn.test/live/following.m4s");
            }
        }
        ok = ok && date_ranges == 1 && reports == 1 && hints == 1;
    }
    ok = ok && read((const uint8_t *)too_large, (int32_t)sizeof too_large - 1, base_bytes, base_length, NULL,
                     &second, &next) == MPD_HLS_INVALID;
    ok = ok && read((const uint8_t *)maximum_sequence, (int32_t)sizeof maximum_sequence - 1, base_bytes,
                     base_length, NULL, &second, &next) == 0 && live->segment_count == 1 &&
        read_row(&next, false, 0, &segment0, rendered, sizeof rendered) > 0 && segment0.sequence == INT64_MAX;
    if (!ok)
        fprintf(stderr, "HLS live delta, URL, metadata or capacity regression.\n");
    return ok;
}

static bool live_test_event_boundaries(typeof(&mpd_hls_read_compact_media_utf8) read,
    typeof(&mpd_hls_write_compact_media_row_utf8) read_row)
{
    static const char header[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n";
    static const char media[] =
        "#EXT-X-MEDIA-SEQUENCE:8\n#EXTINF:4,\n#EXT-X-BYTERANGE:5@10\nmedia.mp4\n";
    static const char late_sequence[] = "#EXT-X-MEDIA-SEQUENCE:9\n";
    static const char base[] = "https://cdn.test/live/index.m3u8";

    uint8_t bytes[1024];
    memcpy(bytes, header, sizeof header - 1);
    size_t written = sizeof header - 1;
    // The header crosses 64-event batches, and EXTINF is followed by a URI
    // in the next batch. Its pending media state must survive the boundary.
    for (int32_t i = 0; i < 124; ++i) {
        memcpy(bytes + written, "#x\n", 3);
        written += 3;
    }
    memcpy(bytes + written, media, sizeof media - 1);
    written += sizeof media - 1;

    live_regression_storage storage;
    mpd_hls_compact_workspace work = live_test_workspace(&storage);
    mpd_hls_compact_snapshot view;
    mpd_hls_live_segment row;
    uint8_t rendered[128];
    const uint8_t *url = (const uint8_t *)base;
    int32_t url_length = (int32_t)sizeof base - 1;
    bool ok = read(bytes, (int32_t)written, url, url_length, NULL, &work, &view) == 0 &&
        view.media.media_sequence == 8 && view.media.target_duration == 4 && view.media.segment_count == 1 &&
        read_row(&view, false, 0, &row, rendered, sizeof rendered) > 0 &&
        row.sequence == 8 && row.duration == 4 && row.range.start == 10 && row.range.end == 15 &&
        live_test_text(row.url, "https://cdn.test/live/media.mp4");

    memcpy(bytes + written, late_sequence, sizeof late_sequence - 1);
    written += sizeof late_sequence - 1;
    ok = ok && read(bytes, (int32_t)written, url, url_length, NULL, &work, &view) == MPD_HLS_INVALID &&
        view.media.segment_count == 0;
    if (!ok)
        fprintf(stderr, "HLS streamed event-boundary regression.\n");
    return ok;
}

static bool live_test_date_range_updates(typeof(&mpd_hls_read_compact_media_utf8) read)
{
    enum { updates = 160 };
    static const char header[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n";
    static const char base[] = "https://cdn.test/live/index.m3u8";
    char source[20 * 1024], expected[4096];
    size_t length = sizeof header - 1;
    memcpy(source, header, length);
    for (int i = 0; i < updates; ++i) {
        int count = snprintf(source + length, sizeof source - length,
            "#EXT-X-DATERANGE:ID=\"retain\",START-DATE=\"2025-01-01T04:05:06Z\",X-%04d=\"v\"\n"
            "#EXTINF:4,\nchunk.mp4\n", i);
        if (count < 0 || (size_t)count >= sizeof source - length)
            return false;
        length += (size_t)count;
    }
    int head = snprintf(expected, sizeof expected, "ID=\"retain\",START-DATE=\"2025-01-01T04:05:06Z\"");
    if (head < 0 || (size_t)head >= sizeof expected)
        return false;
    size_t expected_length = (size_t)head;
    for (int i = updates - 1; i >= 0; --i) {
        int count = snprintf(expected + expected_length, sizeof expected - expected_length, ",X-%04d=\"v\"", i);
        if (count < 0 || (size_t)count >= sizeof expected - expected_length)
            return false;
        expected_length += (size_t)count;
    }

    mpd_hls_compact_run segment_runs[1];
    mpd_hls_live_declaration declaration;
    uint8_t bytes[8192];
    mpd_hls_compact_workspace work = {
        .media = {
            .declarations = &declaration, .declaration_capacity = 1,
            .bytes = bytes, .byte_capacity = sizeof bytes
        },
        .segments = {.runs = segment_runs, .capacity = updates, .run_capacity = 1}
    };
    mpd_hls_compact_snapshot view;
    int32_t status = read((const uint8_t *)source, (int32_t)length, (const uint8_t *)base, (int32_t)sizeof base - 1,
        NULL, &work, &view);
    bool ok = status == 0 && view.media.segment_count == updates && view.media.declaration_count == 1 &&
        view.media.declarations[0].kind == MPD_HLS_TAG_DATE_RANGE && view.media.declarations[0].last_msn == -1 &&
        live_test_text(view.media.declarations[0].attributes, expected) &&
        view.media.bytes_used == (int32_t)(expected_length + strlen("https://cdn.test/live/chunk.mp4"));
    if (!ok)
        fprintf(stderr, "HLS DATERANGE history or byte budget regression (status=%d).\n", status);
    return ok;
}


static bool mpd_test_hls_live(typeof(&mpd_hls_read_compact_media_utf8) read,
    typeof(&mpd_hls_write_compact_media_row_utf8) read_row, typeof(&mpd_hls_write_prefixed_url_utf8) write_url)
{
    return live_test_delta(read, read_row, write_url) &&
        live_test_event_boundaries(read, read_row) && live_test_date_range_updates(read);
}

#endif
