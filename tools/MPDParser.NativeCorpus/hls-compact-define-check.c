#include <assert.h>
#include <string.h>

#include "mpd-hls-compact.h"

#define CRLF "\r\n"
#define DATE "2025-01-01T04:05:06Z"
#define IV "00112233445566778899aabbccddeeff"
#define DATE_RANGE(tag, first, last) \
    "#EXT-X-DATERANGE:ID=\"event\",START-DATE=\"" DATE "\",X-" tag "=\"" first last "\"" CRLF
#define KEY(dir, iv) \
    "#EXT-X-KEY:METHOD=AES-128,URI=\"" dir "/key.bin\",IV=0x" iv CRLF
#define MAP(dir) "#EXT-X-MAP:URI=\"" dir "/init.mp4\"" CRLF
#define PART(dir) "#EXT-X-PART:DURATION=1,URI=\"" dir "/part.m4s\"" CRLF
#define REPORT(dir) "#EXT-X-RENDITION-REPORT:URI=\"" dir "/other.m3u8\"" CRLF
#define HEAD "#EXTM3U" CRLF \
    "#EXT-X-DEFINE:NAME=\"prefix\",VALUE=\"#EXT-\"" CRLF \
    "#EXT-X-DEFINE:NAME=\"dir\",VALUE=\"renamed\"" CRLF \
    "#EXT-X-DEFINE:NAME=\"iv\",VALUE=\"" IV "\"" CRLF \
    "#EXT-X-STREAM-INF:BANDWIDTH=200000" CRLF
#define SEQUENCE "#EXT-X-MEDIA-SEQUENCE:7" CRLF \
    "#EXT-X-PROGRAM-DATE-TIME:" DATE CRLF
#define TAIL "#EXT-X-ENDLIST" CRLF

static const uint8_t input[] = HEAD
    "{$prefix}X-TARGETDURATION:4" CRLF "{$prefix}X-PLAYLIST-TYPE:VOD" CRLF SEQUENCE
    DATE_RANGE("FIRST", "{$dir}", "-first")
    KEY("{$dir}", "{$iv}") MAP("{$dir}")
    "#EXTINF:4," CRLF "{$prefix}X-BYTERANGE:5@10" CRLF "{$dir}/chunk.m4s" CRLF
    DATE_RANGE("LAST", "{$dir}", "-last") PART("{$dir}")
    "#EXTINF:4," CRLF "#EXT-X-BYTERANGE:5" CRLF "other/../{$dir}/chunk.m4s" CRLF
    REPORT("{$dir}") TAIL;

static const uint8_t flat[] = HEAD
    "#EXT-X-TARGETDURATION:4" CRLF "#EXT-X-PLAYLIST-TYPE:VOD" CRLF SEQUENCE
    DATE_RANGE("FIRST", "renamed", "-first")
    KEY("renamed", IV) MAP("renamed")
    "#EXTINF:4," CRLF "#EXT-X-BYTERANGE:5@10" CRLF "renamed/chunk.m4s" CRLF
    DATE_RANGE("LAST", "renamed", "-last") PART("renamed")
    "#EXTINF:4," CRLF "#EXT-X-BYTERANGE:5" CRLF "other/../renamed/chunk.m4s" CRLF
    REPORT("renamed") TAIL;

// Playback scratch is a raw line including CR, excluding LF and the C terminator.
enum { scratch_size = sizeof KEY("renamed", IV) - 2 };

static void same_text(mpd_hls_live_text actual, mpd_hls_live_text expected)
{
    assert(actual.length == expected.length);
    assert(actual.length == 0 || !memcmp(actual.bytes, expected.bytes, (size_t)actual.length));
}

static void same_url(mpd_hls_live_text prefix, mpd_hls_live_text actual,
    mpd_hls_live_text expected_prefix, mpd_hls_live_text expected)
{
    uint8_t rendered[128], reference[128];
    const int32_t length = mpd_hls_write_prefixed_url_utf8(expected_prefix, expected, reference, sizeof reference);
    assert(length >= 0 && mpd_hls_write_prefixed_url_utf8(prefix, actual, NULL, 0) == length);
    if (length != 0) {
        assert(mpd_hls_write_prefixed_url_utf8(prefix, actual, rendered, length - 1) == MPD_HLS_CAPACITY);
        assert(mpd_hls_write_prefixed_url_utf8(prefix, actual, rendered, length) == length);
        same_text((mpd_hls_live_text){rendered, length}, (mpd_hls_live_text){reference, length});
    }
}

static void same_row(const mpd_hls_compact_snapshot *view, const mpd_hls_compact_snapshot *reference,
    bool part, int32_t index, int64_t range_start, int64_t range_end)
{
    uint8_t rendered[128], expected_url[128];
    mpd_hls_live_segment row, expected;
    const int32_t length = mpd_hls_write_compact_media_row_utf8(reference, part, index,
        &expected, expected_url, sizeof expected_url);
    assert(length > 0 && (size_t)length <= sizeof rendered);
    assert(mpd_hls_write_compact_media_row_utf8(view, part, index, NULL, NULL, 0) == length);
    assert(mpd_hls_write_compact_media_row_utf8(view, part, index, &row, rendered, length - 1) == MPD_HLS_CAPACITY);
    assert(mpd_hls_write_compact_media_row_utf8(view, part, index, &row, rendered, length) == length);
    same_text(row.url, expected.url);
    assert(row.duration == expected.duration && row.sequence == expected.sequence &&
        row.program_date_time == expected.program_date_time &&
        row.range.start == expected.range.start && row.range.end == expected.range.end &&
        row.discontinuity == expected.discontinuity && row.part_index == expected.part_index &&
        row.map == expected.map && row.key == expected.key && row.flags == expected.flags);
    if (!part)
        assert(row.range.start == range_start && row.range.end == range_end);
}

typedef struct {
    mpd_hls_line segment_urls[2], part_urls[1];
    mpd_hls_live_key keys[1];
    mpd_hls_live_map maps[1];
    mpd_hls_live_declaration declarations[2];
    mpd_hls_compact_run segment_runs[2], part_runs[1];
    uint8_t bytes[1024];
} define_storage;

static mpd_hls_compact_workspace work_for(define_storage *storage)
{
    return (mpd_hls_compact_workspace){
        .media = {.keys = storage->keys, .key_capacity = 1, .maps = storage->maps, .map_capacity = 1,
            .declarations = storage->declarations, .declaration_capacity = 2,
            .bytes = storage->bytes, .byte_capacity = sizeof storage->bytes},
        .segments = {.urls = storage->segment_urls, .runs = storage->segment_runs,
            .capacity = 2, .url_capacity = 2, .run_capacity = 2},
        .parts = {.urls = storage->part_urls, .runs = storage->part_runs,
            .capacity = 1, .url_capacity = 1, .run_capacity = 1},
    };
}

static void check_empty_expanded_range(void)
{
    static const uint8_t input[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "#EXT-X-DEFINE:NAME=\"emptyrange\",VALUE=\"#EXT-X-BYTERANGE:\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:\nchunk.m4s\n"
        "#EXTINF:4,\n{$emptyrange}\nchunk.m4s\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:\nchunk.m4s\n";
    static const uint8_t base[] = "https://cdn.test/live/p.m3u8";
    mpd_hls_variable variable;
    const mpd_hls_variable_workspace expansion = {.variables = &variable, .variable_capacity = 1};
    uint8_t line[128], bytes[256];
    mpd_hls_line urls[3];
    mpd_hls_compact_run runs[3];
    mpd_hls_compact_workspace workspace = {
        .media = {.bytes = bytes, .byte_capacity = sizeof bytes},
        .segments = {.urls = urls, .url_capacity = 3, .runs = runs, .capacity = 3, .run_capacity = 3},
        .line = line, .line_capacity = sizeof line, .expansion = &expansion
    };
    mpd_hls_packed_media_storage plan;
    assert(mpd_hls_measure_packed_media_utf8(input, sizeof input - 1, base, sizeof base - 1, NULL, &workspace, &plan) == 0);
    assert(plan.media.segment_runs == 3 && plan.media.text_bytes <= workspace.media.byte_capacity);
    workspace.segments.run_capacity = plan.media.segment_runs;
    workspace.media.byte_capacity = plan.media.text_bytes;
    mpd_hls_compact_snapshot view;
    assert(mpd_hls_read_packed_media_utf8(input, sizeof input - 1, base, sizeof base - 1, NULL, &workspace, &plan, &view) == 0);
    assert(view.segments.run_count == 3);
    for (int32_t i = 0; i < 3; ++i) {
        mpd_hls_live_segment row;
        assert(mpd_hls_write_compact_media_row_utf8(&view, false, i, &row, NULL, 0) > 0);
        assert(((row.flags & MPD_HLS_LIVE_RANGE_VALID) != 0) == (i == 1));
    }
}

int main(void)
{
    check_empty_expanded_range();
    static const uint8_t base[] = "https://cdn.test/live/p.m3u8?x=5";
    static const uint8_t spaced_header[] = "\xef\xbb\xbf \xc2\xa0#Extm3u\r\n";
    assert(mpd_classify_hls_playlist_utf8(spaced_header, sizeof spaced_header - 1,
        MPD_HLS_CLASSIFY_HEADER) == MPD_HLS_CLASSIFY_HEADER);
    define_storage replayed, expanded;
    mpd_hls_variable variables[3];
    mpd_hls_variable_workspace expansion = {.variables = variables, .variable_capacity = 3};
    uint8_t scratch[scratch_size];
    mpd_hls_compact_workspace workspace = work_for(&replayed);
    const mpd_hls_compact_workspace flat_workspace = work_for(&expanded);
    workspace.expansion = &expansion;
    workspace.line = scratch;
    workspace.line_capacity = sizeof scratch - 1;
    mpd_hls_compact_snapshot view, reference;
    assert(mpd_classify_hls_playlist_utf8(input, sizeof input - 1, MPD_HLS_CLASSIFY_MASTER) == MPD_HLS_CLASSIFY_MASTER);
    assert(mpd_classify_hls_playlist_utf8(flat, sizeof flat - 1, MPD_HLS_CLASSIFY_MASTER) == 0);
    assert(mpd_hls_read_compact_media_utf8(input, sizeof input - 1, base, sizeof base - 1,
        NULL, &workspace, &view) == MPD_HLS_CAPACITY && view.media.segment_count == 0);
    ++workspace.line_capacity;
    assert(mpd_hls_read_compact_media_utf8(input, sizeof input - 1, base, sizeof base - 1,
        NULL, &workspace, &view) == 0);
    assert(mpd_hls_read_compact_media_utf8(flat, sizeof flat - 1, base, sizeof base - 1,
        NULL, &flat_workspace, &reference) == 0);
    memset(scratch, 0xfa, sizeof scratch);
    const mpd_hls_live_snapshot *media = &view.media, *expected = &reference.media;
    assert(media->segment_count == 2 && media->part_count == 1 && media->map_count == 1 &&
        media->key_count == 1 && media->declaration_count == 2 &&
        media->target_duration == expected->target_duration && media->media_sequence == expected->media_sequence &&
        media->discontinuity_sequence == expected->discontinuity_sequence &&
        media->duration == expected->duration && media->part_target == expected->part_target &&
        media->hold_back == expected->hold_back && media->part_hold_back == expected->part_hold_back &&
        media->can_skip_until == expected->can_skip_until && media->flags == expected->flags);
    same_text(media->playlist_type, expected->playlist_type);
    same_row(&view, &reference, false, 0, 10, 15);
    same_row(&view, &reference, false, 1, 15, 20);
    same_row(&view, &reference, true, 0, 0, 0);
    const mpd_hls_live_map map = replayed.maps[0], expected_map = expanded.maps[0];
    assert(map.range.start == expected_map.range.start && map.range.end == expected_map.range.end &&
        map.flags == expected_map.flags && map.key == expected_map.key);
    same_url(view.segments.prefix, map.url, reference.segments.prefix, expected_map.url);
    const mpd_hls_live_key *key = replayed.keys, *expected_key = expanded.keys;
    assert(key->has_iv && key->has_iv == expected_key->has_iv &&
        !memcmp(key->iv, expected_key->iv, sizeof key->iv));
    for (int field = 0; field < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++field) {
        if (field == MPD_HLS_LIVE_KEY_URI)
            same_url(view.segments.prefix, key->fields[field], reference.segments.prefix, expected_key->fields[field]);
        else
            same_text(key->fields[field], expected_key->fields[field]);
    }
    for (int i = 0; i < media->declaration_count; ++i) {
        const mpd_hls_live_declaration actual = replayed.declarations[i], baseline = expanded.declarations[i];
        assert(actual.kind == baseline.kind && actual.last_msn == baseline.last_msn && actual.last_part == baseline.last_part);
        same_text(actual.attributes, baseline.attributes);
        same_text(actual.id, baseline.id);
        same_url(view.segments.prefix, actual.url, reference.segments.prefix, baseline.url);
    }
    return 0;
}
