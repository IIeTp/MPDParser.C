#include "mpdparser.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { row_capacity = 12, url_capacity = 128, part_capacity = 3 };

typedef struct {
    const uint8_t *text;
    int32_t length, read_bytes;
    bool whole_reads;
} fixture_source;

typedef struct {
    const mpd_hls_compact_snapshot *reference;
    int32_t segments, parts, maps, keys, declarations;
} visit_state;

static int32_t read_at(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    fixture_source *source = context;
    if (offset >= source->length)
        return 0;
    const int32_t left = source->length - offset;
    const int32_t limit = source->whole_reads || capacity < 17 ? capacity : 17;
    const int32_t count = left < limit ? left : limit;
    memcpy(output, source->text + offset, (size_t)count);
    source->read_bytes += count;
    return count;
}

static void check_row(void *context, bool part, int32_t ordinal, const mpd_hls_live_segment *row)
{
    visit_state *state = context;
    int32_t *count = part ? &state->parts : &state->segments;
    assert(ordinal == *count);
    ++*count;
    uint8_t url[url_capacity];
    mpd_hls_live_segment expected;
    const int32_t length = mpd_hls_write_compact_media_row_utf8(state->reference, part, ordinal, &expected, url, sizeof url);
    assert(length > 0 && length == row->url.length && memcmp(url, row->url.bytes, (size_t)length) == 0);
    assert(expected.duration == row->duration && expected.sequence == row->sequence &&
        expected.program_date_time == row->program_date_time &&
        expected.range.start == row->range.start && expected.range.end == row->range.end &&
        expected.discontinuity == row->discontinuity && expected.part_index == row->part_index &&
        expected.map == row->map && expected.key == row->key && expected.flags == row->flags);
}

static void compare_url(mpd_hls_live_text prefix, mpd_hls_live_text expected, mpd_hls_live_text actual)
{
    uint8_t bytes[url_capacity];
    const int32_t length = mpd_hls_write_prefixed_url_utf8(prefix, expected, bytes, sizeof bytes);
    assert(length > 0 && length == actual.length && memcmp(bytes, actual.bytes, (size_t)length) == 0);
}

static void check_map(void *context, int32_t ordinal, const mpd_hls_live_map *map)
{
    visit_state *state = context;
    assert(ordinal == state->maps && ordinal < state->reference->media.map_count);
    ++state->maps;
    const mpd_hls_live_map *expected = state->reference->media.maps + ordinal;
    compare_url(state->reference->segments.prefix, expected->url, map->url);
    assert(map->flags == expected->flags && map->key == expected->key &&
        map->range.start == expected->range.start && map->range.end == expected->range.end);
}

static void check_key(void *context, int32_t ordinal, const mpd_hls_live_key *key)
{
    visit_state *state = context;
    assert(ordinal == state->keys && ordinal < state->reference->media.key_count);
    ++state->keys;
    const mpd_hls_live_key *expected = state->reference->media.keys + ordinal;
    assert(key->has_iv == expected->has_iv && memcmp(key->iv, expected->iv, sizeof key->iv) == 0);
    for (int32_t i = 0; i < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++i) {
        const mpd_hls_live_text a = expected->fields[i], b = key->fields[i];
        if (i == MPD_HLS_LIVE_KEY_URI && a.length) {
            compare_url(state->reference->segments.prefix, a, b);
        } else {
            assert(a.length == b.length && (!a.length || memcmp(a.bytes, b.bytes, (size_t)a.length) == 0));
        }
    }
}

static void check_declaration(void *context, int32_t ordinal, const mpd_hls_live_declaration *row)
{
    visit_state *state = context;
    assert(ordinal == state->declarations && ordinal < state->reference->media.declaration_count);
    assert(state->segments == state->reference->media.segment_count && state->parts == state->reference->media.part_count);
    ++state->declarations;
    const mpd_hls_live_declaration *expected = state->reference->media.declarations + ordinal;
    assert(row->kind == expected->kind && row->last_msn == expected->last_msn && row->last_part == expected->last_part);
    assert(row->id.length == expected->id.length && (!row->id.length ||
        memcmp(row->id.bytes, expected->id.bytes, (size_t)row->id.length) == 0));
    assert(row->attributes.length == expected->attributes.length && (!row->attributes.length ||
        memcmp(row->attributes.bytes, expected->attributes.bytes, (size_t)row->attributes.length) == 0));
    if (expected->url.length)
        compare_url(state->reference->segments.prefix, expected->url, row->url);
    else
        assert(!row->url.length);
}

static void check_repeated_row(void *context, bool part, int32_t ordinal, const mpd_hls_live_segment *row)
{
    int32_t *seen = context;
    assert(!part && ordinal == *seen && row->map == 0 && row->key == 0);
    ++*seen;
}

static void check_repeated_metadata(void)
{
    enum { repeated_rows = 256 };
    static const char header[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n";
    static const char group[] =
        "#EXT-X-KEY:METHOD=AES-128,URI=\"current.key\",IV=0x1\n"
        "#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXTINF:4,\nclip.mp4\n";
    static const uint8_t base[] = "https://example.test/a/media.m3u8";
    uint8_t text[sizeof header - 1 + repeated_rows * (sizeof group - 1)];
    memcpy(text, header, sizeof header - 1);
    for (size_t i = 0; i < repeated_rows; ++i)
        memcpy(text + sizeof header - 1 + i * (sizeof group - 1), group, sizeof group - 1);

    fixture_source fixture = {.text = text, .length = sizeof text};
    uint8_t window[128], retained[256], pending[64], metadata[256], segment_urls[2][url_capacity];
    const mpd_hls_seekable_source input = {.read_at = read_at, .context = &fixture, .length = sizeof text,
        .window = window, .retained = retained, .pending = pending, .window_capacity = sizeof window,
        .retained_capacity = sizeof retained, .pending_capacity = sizeof pending};
    mpd_hls_prepared_media_source prepared;
    assert(mpd_hls_prepare_media_source_utf8(&input, base, sizeof base - 1, &prepared) == 0);
    mpd_hls_live_map map;
    mpd_hls_live_key key;
    const mpd_hls_live_workspace work = {.maps = &map, .map_capacity = 1, .keys = &key, .key_capacity = 1,
        .bytes = metadata, .byte_capacity = sizeof metadata};
    const mpd_hls_stream_row_workspace rows = {.segment_urls = {segment_urls[0], segment_urls[1]},
        .url_capacity = url_capacity};
    int32_t seen = 0;
    mpd_hls_live_snapshot result;
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &work, &rows, check_repeated_row, &seen, &result) == 0);
    assert(seen == repeated_rows && result.segment_count == repeated_rows &&
        result.map_count == 1 && result.key_count == 1 && result.bytes_used < 128);
}

static void check_wide_ignored_metadata(void)
{
    static const char header[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n";
    static const char group[] =
        "#EXT-X-KEY:METHOD=AES-128,URI=\"current.key\",IV=0x1,OTHER=\"%s\"\n"
        "#EXT-X-MAP:URI=\"init.mp4\",OTHER=\"%s\"\n"
        "#EXTINF:4,\nclip.mp4\n";
    static const uint8_t base[] = "https://example.test/a/media.m3u8";
    char filler[601];
    uint8_t text[4096];
    memcpy(text, header, sizeof header - 1);
    int32_t length = sizeof header - 1;
    for (int32_t row = 0; row < 3; ++row) {
        memset(filler, 'a' + row, sizeof filler - 1);
        filler[sizeof filler - 1] = '\0';
        const int32_t bytes = snprintf((char *)text + length, sizeof text - (size_t)length, group, filler, filler);
        assert(bytes > 0 && (size_t)bytes < sizeof text - (size_t)length);
        length += bytes;
    }

    fixture_source fixture = {.text = text, .length = length};
    uint8_t window[1024], retained[128], pending[64], metadata[256], segment_urls[2][url_capacity];
    const mpd_hls_seekable_source input = {.read_at = read_at, .context = &fixture, .length = length,
        .window = window, .retained = retained, .pending = pending, .window_capacity = sizeof window,
        .retained_capacity = sizeof retained, .pending_capacity = sizeof pending};
    mpd_hls_prepared_media_source prepared;
    assert(mpd_hls_prepare_media_source_utf8(&input, base, sizeof base - 1, &prepared) == 0);
    mpd_hls_live_map map;
    mpd_hls_live_key key;
    const mpd_hls_live_workspace work = {.maps = &map, .map_capacity = 1, .keys = &key, .key_capacity = 1,
        .bytes = metadata, .byte_capacity = sizeof metadata};
    const mpd_hls_stream_row_workspace rows = {.segment_urls = {segment_urls[0], segment_urls[1]},
        .url_capacity = url_capacity};
    int32_t seen = 0;
    mpd_hls_live_snapshot result;
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &work, &rows, check_repeated_row, &seen, &result) == 0);
    assert(seen == 3 && result.segment_count == 3 && result.map_count == 1 && result.key_count == 1);
}

#define SIGNED_MEDIA "HTTPS://example.test/live/segment.m4s?ticket=a%2fb&policy=read-only"

typedef struct {
    const uint8_t *window;
    int32_t window_size, count;
} borrowed_url_check;

static void check_borrowed_url(void *context, bool part, int32_t ordinal, const mpd_hls_live_segment *row)
{
    borrowed_url_check *check = context;
    assert(!part && ordinal == check->count++ && row->sequence == 10 + ordinal && row->duration == 4.0);
    assert(row->url.length == sizeof SIGNED_MEDIA - 1 &&
        memcmp(row->url.bytes, SIGNED_MEDIA, sizeof SIGNED_MEDIA - 1) == 0);
    const bool borrowed = (uintptr_t)row->url.bytes - (uintptr_t)check->window < (uint32_t)check->window_size;
    assert(borrowed == (ordinal < 2));
    if (ordinal >= 2) {
        assert(row->flags & MPD_HLS_LIVE_HAS_RANGE);
        assert(row->range.start == (ordinal - 2) * 8 && row->range.end == (ordinal - 1) * 8);
    } else {
        assert(!(row->flags & MPD_HLS_LIVE_HAS_RANGE));
    }
}

static void check_borrowed_segment_urls(void)
{
    static const uint8_t text[] =
        "#EXTM3U\r\n#EXT-X-TARGETDURATION:4\r\n#EXT-X-MEDIA-SEQUENCE:10\r\n"
        "#EXTINF:4,\r\n " SIGNED_MEDIA " \r\n"
        "#EXTINF:4,\r\n" SIGNED_MEDIA "\r\n"
        "#EXTINF:4,\r\n#EXT-X-BYTERANGE:8@0\r\n" SIGNED_MEDIA "\r\n"
        "#EXTINF:4,\r\n#EXT-X-BYTERANGE:8\r\n" SIGNED_MEDIA "\r\n";
    static const uint8_t base[] = "https://example.test/a/playlist.m3u8";
    fixture_source fixture = {.text = text, .length = sizeof text - 1};
    uint8_t window[96], retained[512], pending[16];
    const mpd_hls_seekable_source source = {
        .read_at = read_at, .context = &fixture, .length = fixture.length,
        .window = window, .window_capacity = sizeof window, .retained = retained,
        .retained_capacity = sizeof retained, .pending = pending, .pending_capacity = sizeof pending
    };
    mpd_hls_prepared_media_source prepared;
    assert(mpd_hls_prepare_media_source_utf8(&source, base, sizeof base - 1, &prepared) == 0);
    const mpd_hls_live_workspace media = {0};
    uint8_t tiny[2], full[2][sizeof SIGNED_MEDIA - 1];
    mpd_hls_stream_row_workspace rows = {.segment_urls = {tiny, tiny + 1}, .url_capacity = 1};
    borrowed_url_check check = {.window = window, .window_size = sizeof window};
    mpd_hls_live_snapshot result;
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &media, &rows,
        check_borrowed_url, &check, &result) == MPD_HLS_CAPACITY && check.count == 2);
    rows = (mpd_hls_stream_row_workspace){.segment_urls = {full[0], full[1]}, .url_capacity = sizeof full[0]};
    check.count = 0;
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &media, &rows,
        check_borrowed_url, &check, &result) == 0 && check.count == 4 && result.segment_count == 4);
}

static void check_borrowed_part(void *context, bool part, int32_t ordinal, const mpd_hls_live_segment *row)
{
    borrowed_url_check *check = context;
    assert(part == (check->count++ == 0) && ordinal == 0 && row->sequence == 0);
    assert(row->duration == (part ? 1.0 : 4.0));
    assert((row->flags & MPD_HLS_LIVE_SUPERSEDED) == (part ? MPD_HLS_LIVE_SUPERSEDED : 0));
    assert(row->url.length == sizeof SIGNED_MEDIA - 1 &&
        memcmp(row->url.bytes, SIGNED_MEDIA, sizeof SIGNED_MEDIA - 1) == 0);
    assert((uintptr_t)row->url.bytes - (uintptr_t)check->window < (uint32_t)check->window_size);
}

static void check_borrowed_part_url(void)
{
    static const uint8_t text[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "#EXT-X-PART:DURATION=1,URI=\"" SIGNED_MEDIA "\"\n"
        "#EXTINF:4,\n" SIGNED_MEDIA "\n";
    static const uint8_t base[] = "https://example.test/a/playlist.m3u8";
    fixture_source fixture = {.text = text, .length = sizeof text - 1, .whole_reads = true};
    uint8_t window[256], retained[512];
    mpd_hls_seekable_source source = {
        .read_at = read_at, .context = &fixture, .length = fixture.length,
        .window = window, .window_capacity = sizeof window, .retained = retained,
        .retained_capacity = sizeof retained
    };
    const mpd_hls_live_workspace media = {0};
    mpd_hls_live_segment part;
    uint8_t tiny[3];
    const mpd_hls_stream_row_workspace rows = {.segment_urls = {tiny, tiny + 1}, .part_urls = tiny + 2,
        .parts = &part, .part_capacity = 1, .url_capacity = 1};
    borrowed_url_check check = {.window = window, .window_size = sizeof window};
    mpd_hls_prepared_media_source prepared;
    mpd_hls_live_snapshot result;
    assert(mpd_hls_prepare_media_source_utf8(&source, base, sizeof base - 1, &prepared) == 0);
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &media, &rows,
        check_borrowed_part, &check, &result) == 0 && check.count == 2);

    fixture.whole_reads = false;
    check.count = 0;
    assert(mpd_hls_prepare_media_source_utf8(&source, base, sizeof base - 1, &prepared) == 0);
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &media, &rows,
        check_borrowed_part, &check, &result) == MPD_HLS_CAPACITY && check.count == 0);
}

int main(void)
{
    check_borrowed_segment_urls();
    check_borrowed_part_url();
    static const uint8_t playlist[] =
        "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:7\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"keys/current\",IV=0x1\n"
        "#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"8@0\"\n"
        "#EXT-X-PART:DURATION=0.25,URI=\"clip.mp4\",BYTERANGE=\"8@0\",INDEPENDENT=YES\n"
        "#EXT-X-PART:DURATION=0.25,URI=\"clip.mp4\",BYTERANGE=\"8\"\n"
        "#EXT-X-MAP:URI=\"init-next.mp4\",BYTERANGE=\"8@8\"\n"
        "#EXT-X-PART:DURATION=0.25,URI=\"clip.mp4\",BYTERANGE=\"8@16\"\n"
        "#EXT-X-PROGRAM-DATE-TIME:2023-02-01T10:20:30Z\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:32@0\nclip.mp4\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:32\nclip.mp4\n"
        "#EXT-X-PART:DURATION=0.25,URI=\"pre-discontinuity.mp4\"\n"
        "#EXT-X-DISCONTINUITY\n"
        "#EXT-X-PART:DURATION=0.25,URI=\"part-tail.mp4\"\n"
        "#EXT-X-RENDITION-REPORT:URI=\"other.m3u8\"\n";
    static const uint8_t base[] = "https://example.test/a/media.m3u8";
    fixture_source fixture = {.text = playlist, .length = sizeof playlist - 1};
    uint8_t window[128], retained[1024], pending[256];
    const mpd_hls_seekable_source input = {.read_at = read_at, .context = &fixture, .length = fixture.length,
        .window = window, .retained = retained, .pending = pending, .window_capacity = sizeof window,
        .retained_capacity = sizeof retained, .pending_capacity = sizeof pending};
    mpd_hls_prepared_media_source prepared;
    assert(mpd_hls_prepare_media_source_utf8(&input, base, sizeof base - 1, &prepared) == 0);

    uint8_t reference_text[4096], metadata[2048], segment_urls[2][url_capacity], part_urls[part_capacity * url_capacity];
    mpd_hls_live_map reference_maps[4], maps[4];
    mpd_hls_live_key reference_keys[4], keys[4];
    mpd_hls_live_declaration reference_declarations[8], declarations[8];
    mpd_hls_live_segment parts[part_capacity];
    mpd_hls_line reference_urls[2][row_capacity];
    mpd_hls_compact_run reference_runs[2][row_capacity];
    const mpd_hls_compact_workspace reference_work = {
        .media = {.maps = reference_maps, .map_capacity = 4, .keys = reference_keys, .key_capacity = 4,
            .declarations = reference_declarations, .declaration_capacity = 8,
            .bytes = reference_text, .byte_capacity = sizeof reference_text},
        .segments = {.urls = reference_urls[0], .runs = reference_runs[0], .capacity = row_capacity,
            .url_capacity = row_capacity, .run_capacity = row_capacity},
        .parts = {.urls = reference_urls[1], .runs = reference_runs[1], .capacity = row_capacity,
            .url_capacity = row_capacity, .run_capacity = row_capacity}
    };
    const mpd_hls_live_workspace work = {.maps = maps, .map_capacity = 4, .keys = keys, .key_capacity = 4,
        .declarations = declarations, .declaration_capacity = 8, .bytes = metadata, .byte_capacity = sizeof metadata};
    mpd_hls_stream_row_workspace rows = {.segment_urls = {segment_urls[0], segment_urls[1]},
        .parts = parts, .part_urls = part_urls, .url_capacity = url_capacity, .part_capacity = part_capacity};
    mpd_hls_compact_snapshot reference;
    assert(mpd_hls_read_prepared_compact_media_source_utf8(&prepared, &reference_work, &reference) == 0);
    visit_state state = {.reference = &reference};
    mpd_hls_live_snapshot result;
    fixture.read_bytes = 0;
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &work, &rows, check_row, &state, &result) == 0);
    assert(fixture.read_bytes == fixture.length);
    assert(state.segments == 2 && state.parts == 5 && result.segment_count == 2 && result.part_count == 5);
    assert(result.duration == reference.media.duration && result.map_count == 2 && result.key_count == 1 &&
        result.declaration_count == reference.media.declaration_count);
    for (int32_t i = 0; i < result.map_count; ++i) {
        compare_url(reference.segments.prefix, reference.media.maps[i].url, result.maps[i].url);
        assert(result.maps[i].range.start == reference.media.maps[i].range.start &&
            result.maps[i].range.end == reference.media.maps[i].range.end && result.maps[i].key == reference.media.maps[i].key);
    }
    compare_url(reference.segments.prefix, reference.media.keys[0].fields[MPD_HLS_LIVE_KEY_URI],
        result.keys[0].fields[MPD_HLS_LIVE_KEY_URI]);
    assert(result.keys[0].has_iv == 1 && memcmp(result.keys[0].iv, reference.media.keys[0].iv, sizeof result.keys[0].iv) == 0);
    for (int32_t i = 0; i < result.declaration_count; ++i) {
        if (reference.media.declarations[i].url.length)
            compare_url(reference.segments.prefix, reference.media.declarations[i].url, result.declarations[i].url);
        assert(result.declarations[i].last_msn == reference.media.declarations[i].last_msn &&
            result.declarations[i].last_part == reference.media.declarations[i].last_part);
    }

    uint8_t map_url[url_capacity], key_text[2 * url_capacity];
    mpd_hls_stream_metadata_workspace meta = {.map_url = map_url, .key_text = key_text,
        .map_url_capacity = sizeof map_url, .key_text_capacity = sizeof key_text, .map = check_map, .key = check_key};
    const mpd_hls_live_workspace streamed_metadata = {.declarations = declarations, .declaration_capacity = 8,
        .bytes = metadata, .byte_capacity = sizeof metadata};
    state = (visit_state){.reference = &reference};
    assert(mpd_hls_visit_prepared_media_source_with_metadata_utf8(&prepared, &streamed_metadata, &rows,
        &meta, check_row, &state, &result) == 0);
    assert(state.maps == 2 && state.keys == 1 && state.segments == 2 && state.parts == 5);
    assert(result.map_count == 2 && result.key_count == 1 && !result.maps && !result.keys);
    meta.key_text_capacity = 1;
    state = (visit_state){.reference = &reference};
    assert(mpd_hls_visit_prepared_media_source_with_metadata_utf8(&prepared, &streamed_metadata, &rows,
        &meta, check_row, &state, &result) == MPD_HLS_CAPACITY);
    assert(state.keys == 0 && state.maps == 0 && result.key_count == 0 && result.map_count == 0);

    rows.part_capacity = 1;
    state = (visit_state){.reference = &reference};
    assert(mpd_hls_visit_prepared_media_source_utf8(&prepared, &work, &rows, check_row, &state, &result) == MPD_HLS_CAPACITY);
    assert(result.segment_count == 0 && result.part_count == 0);

    // The first two IDs have the same 32-bit hash and are in different windows.
    static const uint8_t dates[] =
        "\xef\xbb\xbf#EXTM3U\r\n#EXT-X-TARGETDURATION:4\r\n"
        "#EXT-X-DATERANGE:ID=\"5za1aeb8d\",START-DATE=\"2026-03-05T00:00:00Z\",X-OLD=\"from first\"\r\n"
        "#EXT-X-SERVER-CONTROL:HOLD-BACK=12\r\n"
        "#EXT-X-DATERANGE:ID=\"ojrpbtpzn\",START-DATE=\"2026-03-05T00:00:01Z\"\r\n"
        "#EXT-X-DATERANGE:ID=\"unused\",ID=\"exact\",X-DUPLICATE=\"yes\"\r\n"
        "#EXT-X-DATERANGE:ID=\"\",X-EMPTY=\"yes\"\r\n"
        "#EXT-X-DATERANGE:ID=\"5za1aeb8d\",X-MIDDLE=\"retained\",X-LATEST=\"old\"\r\n"
        "#EXT-X-DISCONTINUITY\r\n#EXT-X-DISCONTINUITY-SEQUENCE:3\r\n#EXT-X-MEDIA-SEQUENCE:7\r\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"keys/current\",IV=0x1\r\n"
        "#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"8@0\"\r\n"
        "#EXT-X-PART:DURATION=0.25,URI=\"part.mp4\"\r\n"
        "#EXT-X-PROGRAM-DATE-TIME:2026-03-05T00:00:00Z\r\n"
        "#EXTINF:4,\r\nclip.mp4\r\n"
        "#EXT-X-RENDITION-REPORT:URI=\"other.m3u8\"\r\n"
        "#EXT-X-DATERANGE:ID=\"5za1aeb8d\",X-LATEST=\"new\"";
    assert(mpd_hls_read_compact_media_utf8(dates, sizeof dates - 1, base, sizeof base - 1,
        NULL, &reference_work, &reference) == 0);
    assert(reference.media.declaration_count == 6 && reference.media.declarations[2].id.length == 9 &&
        reference.media.declarations[3].id.length == 5 && !reference.media.declarations[4].id.length);
    fixture = (fixture_source){.text = dates, .length = sizeof dates - 1};
    mpd_hls_seekable_source declaration_input = input;
    declaration_input.length = fixture.length;
    mpd_hls_source_date_range date_index[4];
    mpd_hls_source_date_update updates[2];
    int32_t buckets[2], positions[2];
    uint8_t lookup[128], merged[256];
    mpd_hls_stream_declaration_workspace declaration_work = {
        .dates = date_index, .date_capacity = 4, .updates = updates, .update_capacity = 2,
        .buckets = buckets, .bucket_capacity = 2, .positions = positions, .position_capacity = 2,
        .lookup = lookup, .lookup_capacity = sizeof lookup, .merged = merged,
        .merged_capacity = reference.media.declarations[0].attributes.length, .declaration = check_declaration};
    state = (visit_state){.reference = &reference};
    assert(mpd_hls_visit_media_source_with_declarations_utf8(&declaration_input, base, sizeof base - 1,
        &work, &rows, &declaration_work, check_row, &state, &result) == 0);
    assert(!result.declarations && result.declaration_count == 6 && state.declarations == 6 &&
        result.hold_back == reference.media.hold_back && result.map_count == 1 && result.key_count == 1);
    check_map(&state, 0, result.maps);
    check_key(&state, 0, result.keys);

    state = (visit_state){.reference = &reference};
    --declaration_work.merged_capacity;
    assert(mpd_hls_visit_media_source_with_declarations_utf8(&declaration_input, base, sizeof base - 1,
        &work, &rows, &declaration_work, check_row, &state, &result) == MPD_HLS_CAPACITY);
    assert(!state.declarations && !result.declaration_count);
    ++declaration_work.merged_capacity;
    --declaration_work.update_capacity;
    state = (visit_state){.reference = &reference};
    assert(mpd_hls_visit_media_source_with_declarations_utf8(&declaration_input, base, sizeof base - 1,
        &work, &rows, &declaration_work, check_row, &state, &result) == MPD_HLS_CAPACITY);
    assert(!state.declarations && !result.declaration_count);
    check_repeated_metadata();
    check_wide_ignored_metadata();
    puts("HLS source visitor preserves segments, finalized parts, ranges, keys, maps, and reports.");
}
