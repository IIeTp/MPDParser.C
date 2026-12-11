#include "mpdparser.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { record_capacity = 12, url_capacity = 128 };
static const uint8_t base[] = "https://example.test/a/media.m3u8";

typedef struct {
    mpd_hls_live_map maps[8];
    mpd_hls_live_key keys[8];
    mpd_hls_live_declaration declarations[8];
    uint8_t bytes[2048], segment_urls[2][url_capacity], part_urls[3 * url_capacity];
    mpd_hls_live_segment parts[3];
} visit_memory;

typedef struct {
    visit_memory memory;
    mpd_hls_line urls[2][record_capacity];
    mpd_hls_compact_run runs[2][record_capacity];
    mpd_hls_compact_span history[record_capacity];
} compact_memory;

typedef struct {
    const uint8_t *text;
    int32_t length, read_bytes;
} source_memory;

typedef struct {
    const mpd_hls_compact_snapshot *reference;
    int32_t count[2];
} visit_check;

static int32_t read_at(void *context, int32_t offset, uint8_t *output, int32_t capacity)
{
    source_memory *source = context;
    if (offset >= source->length)
        return 0;
    const int32_t left = source->length - offset;
    const int32_t limit = capacity < 17 ? capacity : 17;
    const int32_t count = left < limit ? left : limit;
    memcpy(output, source->text + offset, (size_t)count);
    source->read_bytes += count;
    return count;
}

static mpd_hls_live_workspace media_work(visit_memory *memory)
{
    return (mpd_hls_live_workspace){.maps = memory->maps, .map_capacity = 8, .keys = memory->keys, .key_capacity = 8,
        .declarations = memory->declarations, .declaration_capacity = 8,
        .bytes = memory->bytes, .byte_capacity = sizeof memory->bytes};
}

static mpd_hls_stream_row_workspace row_work(visit_memory *memory)
{
    return (mpd_hls_stream_row_workspace){.segment_urls = {memory->segment_urls[0], memory->segment_urls[1]},
        .parts = memory->parts, .part_urls = memory->part_urls, .url_capacity = url_capacity,
        .part_capacity = sizeof memory->parts / sizeof *memory->parts};
}

static mpd_hls_compact_workspace compact_work(compact_memory *memory)
{
    return (mpd_hls_compact_workspace){.media = media_work(&memory->memory),
        .segments = {.urls = memory->urls[0], .runs = memory->runs[0], .capacity = record_capacity,
            .url_capacity = record_capacity, .run_capacity = record_capacity},
        .parts = {.urls = memory->urls[1], .runs = memory->runs[1], .capacity = record_capacity,
            .url_capacity = record_capacity, .run_capacity = record_capacity},
        .history = memory->history, .history_capacity = record_capacity};
}

static int32_t read_compact(const source_memory *source, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *work, mpd_hls_compact_snapshot *result)
{
    mpd_hls_packed_media_storage plan;
    int32_t status = mpd_hls_measure_packed_media_utf8(source->text, source->length,
        base, sizeof base - 1, previous, NULL, &plan);
    if (status < 0)
        return status;
    return mpd_hls_read_packed_media_utf8(source->text, source->length,
        base, sizeof base - 1, previous, work, &plan, result);
}

static void check_row(void *context, bool part, int32_t ordinal, const mpd_hls_live_segment *row)
{
    visit_check *check = context;
    assert(ordinal == check->count[part]);
    ++check->count[part];
    uint8_t url[url_capacity];
    mpd_hls_live_segment expected;
    const int32_t bytes = mpd_hls_write_compact_media_row_utf8(check->reference, part, ordinal, &expected, url, sizeof url);
    assert(bytes > 0 && bytes == row->url.length && memcmp(row->url.bytes, url, (size_t)bytes) == 0);
    assert(row->duration == expected.duration && row->sequence == expected.sequence &&
        row->program_date_time == expected.program_date_time && row->discontinuity == expected.discontinuity &&
        row->part_index == expected.part_index && row->range.start == expected.range.start &&
        row->range.end == expected.range.end && row->map == expected.map && row->key == expected.key &&
        row->flags == expected.flags && row->declared_bitrate_kbps == expected.declared_bitrate_kbps);
}

static void compare_text(mpd_hls_live_text a, mpd_hls_live_text b)
{
    assert(a.length == b.length && (!a.length || memcmp(a.bytes, b.bytes, (size_t)a.length) == 0));
}

static void compare_url(mpd_hls_live_text prefix, mpd_hls_live_text expected, mpd_hls_live_text actual)
{
    uint8_t bytes[url_capacity];
    const int32_t length = mpd_hls_write_prefixed_url_utf8(prefix, expected, bytes, sizeof bytes);
    assert(length == actual.length && length >= 0);
    compare_text((mpd_hls_live_text){bytes, length}, actual);
}

static void check_variable_replay(void)
{
    static const uint8_t previous[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:19\n"
        "#EXT-X-BITRATE:1200\n"
        "#EXTINF:4,\nhttps://past.test/a.mp4\n"
        "#EXT-X-PART:DURATION=1,URI=\"https://past.test/b0.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@0\nhttps://past.test/b.mp4\n";
    static const uint8_t delta[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:20\n#EXT-X-SKIP:SKIPPED-SEGMENTS=1\n"
        "#EXT-X-PART:DURATION=1,URI=\"https://fresh.test/c0.mp4\"\n#EXTINF:4,\nhttps://fresh.test/c.mp4\n";
    static const uint8_t prior_template[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:19\n"
        "#EXT-X-DEFINE:IMPORT=\"origin\"\n"
        "#EXT-X-BITRATE:1200\n"
        "#EXTINF:4,\n{$origin}a.mp4\n"
        "#EXT-X-PART:DURATION=1,URI=\"{$origin}b0.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@0\n{$origin}b.mp4\n"
        "# Extra history after the last requested segment can be skipped.\n"
        "# It lives beyond the blocks fetched for replay of the retained interval.\n"
        "# An unchanged prepared source can be read again for later updates.\n"
        "# This final comment also crosses a block boundary when using short reads.\n";
    static const uint8_t update_template[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:20\n#EXT-X-SKIP:SKIPPED-SEGMENTS=1\n"
        "#EXT-X-DEFINE:NAME=\"origin\",VALUE=\"https://fresh.test/\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"{$origin}c0.mp4\"\n"
        "#EXTINF:4,\n{$origin}c.mp4\n";
    source_memory past = {.text = previous, .length = sizeof previous - 1};
    source_memory fresh = {.text = delta, .length = sizeof delta - 1};
    compact_memory ordinary_past, ordinary_fresh;
    const mpd_hls_compact_workspace previous_work = compact_work(&ordinary_past), update_work = compact_work(&ordinary_fresh);
    mpd_hls_compact_snapshot old, reference;
    assert(read_compact(&past, NULL, &previous_work, &old) == 0);
    assert(read_compact(&fresh, &old, &update_work, &reference) == 0);
    mpd_hls_live_segment segment;
    assert(mpd_hls_write_compact_media_row_utf8(&reference, false, 0, &segment, NULL, 0) > 0 &&
        mpd_hls_segment_bitrate_kbps(&segment) == 0);
    assert(mpd_hls_write_compact_media_row_utf8(&reference, false, 1, &segment, NULL, 0) > 0 &&
        mpd_hls_segment_bitrate_kbps(&segment) == 1200);

    past = (source_memory){.text = prior_template, .length = sizeof prior_template - 1};
    fresh = (source_memory){.text = update_template, .length = sizeof update_template - 1};
    uint8_t window[128], retained[512], pending[64], definitions[48], expanded[256];
    const mpd_hls_seekable_source first = {.read_at = read_at, .context = &past, .length = past.length,
        .window = window, .retained = retained, .pending = pending, .window_capacity = sizeof window,
        .retained_capacity = sizeof retained, .pending_capacity = sizeof pending};
    mpd_hls_seekable_source update = first;
    update.context = &fresh;
    update.length = fresh.length;
    static const uint8_t master_value[] = "https://past.test/";
    const mpd_hls_variable imported = {.name = (const uint8_t *)"origin", .name_length = 6,
        .value = master_value, .value_length = sizeof master_value - 1};
    const mpd_hls_variable_options options = {.master_variables = &imported, .master_variable_count = 1};
    mpd_hls_variable variable;
    const mpd_hls_source_variable_workspace expansion = {.variables = {.variables = &variable, .variable_capacity = 1},
        .definitions = definitions, .definition_capacity = sizeof definitions, .block = expanded,
        .block_capacity = sizeof expanded};
    const mpd_hls_source_variables past_variables = {.options = &options, .workspace = &expansion},
        fresh_variables = {.workspace = &expansion};
    mpd_hls_prepared_media_source prepared;
    assert(mpd_hls_prepare_media_source_with_context_utf8(&first, base, sizeof base - 1, &past_variables, &prepared) == 0);
    visit_memory visited_past, visited_fresh;
    const mpd_hls_live_workspace first_media = media_work(&visited_past), update_media = media_work(&visited_fresh);
    const mpd_hls_stream_row_workspace first_rows = row_work(&visited_past), update_rows = row_work(&visited_fresh);
    const mpd_hls_stream_history history = {.prepared = &prepared, .workspace = &first_media, .rows = &first_rows};
    visit_check check = {.reference = &reference};
    mpd_hls_live_snapshot result;
    assert(mpd_hls_visit_delta_source_with_context_utf8(&update, base, sizeof base - 1, &history,
        NULL, &fresh_variables, &update_media, &update_rows, check_row, &check, &result) == MPD_HLS_INVALID);
    assert(check.count[0] == 0 && check.count[1] == 0);
    past.read_bytes = 0;
    assert(mpd_hls_visit_delta_source_with_context_utf8(&update, base, sizeof base - 1, &history,
        &past_variables, &fresh_variables, &update_media, &update_rows, check_row, &check, &result) == 0);
    assert(check.count[0] == 2 && check.count[1] == 2 && result.segment_count == 2 && result.part_count == 2 &&
        past.read_bytes < past.length);
}

static void check_narrow_update(void)
{
    static const uint8_t previous[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:20\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:32@0\nlong-name-for-the-retained-segment.mp4\n";
    static const uint8_t delta[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:20\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=1\n#EXTINF:4,\n#EXT-X-BYTERANGE:8\ns.ts\n";
    source_memory past = {.text = previous, .length = sizeof previous - 1};
    source_memory fresh = {.text = delta, .length = sizeof delta - 1};
    compact_memory ordinary_past, ordinary_fresh;
    const mpd_hls_compact_workspace previous_work = compact_work(&ordinary_past), update_work = compact_work(&ordinary_fresh);
    mpd_hls_compact_snapshot old, reference;
    assert(read_compact(&past, NULL, &previous_work, &old) == 0);
    assert(read_compact(&fresh, &old, &update_work, &reference) == 0);

    uint8_t window[128], retained[128], pending[16];
    const mpd_hls_seekable_source first = {.read_at = read_at, .context = &past, .length = past.length,
        .window = window, .retained = retained, .pending = pending, .window_capacity = sizeof window,
        .retained_capacity = sizeof retained, .pending_capacity = sizeof pending};
    mpd_hls_seekable_source update = first;
    update.context = &fresh;
    update.length = fresh.length;
    mpd_hls_prepared_media_source prepared;
    assert(mpd_hls_prepare_media_source_utf8(&first, base, sizeof base - 1, &prepared) == 0);
    visit_memory visited_past;
    const mpd_hls_live_workspace first_media = media_work(&visited_past), update_media = {0};
    const mpd_hls_stream_row_workspace first_rows = row_work(&visited_past);
    const mpd_hls_stream_history history = {.prepared = &prepared, .workspace = &first_media, .rows = &first_rows};
    uint8_t urls[2][sizeof "https://example.test/a/s.ts" - 1];
    const mpd_hls_stream_row_workspace update_rows = {.segment_urls = {urls[0], urls[1]}, .url_capacity = sizeof urls[0]};
    visit_check check = {.reference = &reference};
    mpd_hls_live_snapshot result;
    assert(mpd_hls_visit_delta_source_utf8(&update, base, sizeof base - 1, &history,
        &update_media, &update_rows, check_row, &check, &result) == 0);
    assert(check.count[0] == 2 && check.count[1] == 0 && result.segment_count == 2);
}

int main(void)
{
    static const uint8_t previous[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:19\n"
        "#EXT-X-DATERANGE:ID=\"drop\",START-DATE=\"2026-01-01T00:00:00Z\"\n"
        "#EXT-X-DATERANGE:ID=\"stay\",START-DATE=\"2026-01-01T00:00:00Z\",X-OLD=\"yes\"\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"alpha.key\"\n#EXT-X-MAP:URI=\"a.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:32@0\nclip.mp4\n"
        "#EXT-X-PART:DURATION=1,URI=\"old-part.mp4\"\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"beta.key\"\n#EXT-X-MAP:URI=\"b.mp4\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"current-part.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:32\nclip.mp4\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:32\nclip.mp4\n"
        "#EXT-X-DATERANGE:ID=\"tail\",START-DATE=\"2026-01-02T00:00:00Z\"\n";
    static const uint8_t delta[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:20\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=2,RECENTLY-REMOVED-DATERANGES=\"drop\"\n"
        "#EXT-X-DATERANGE:ID=\"stay\",X-NEW=\"added\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"new-part.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:32\nclip.mp4\n"
        "#EXT-X-RENDITION-REPORT:URI=\"other.m3u8\"\n";
    source_memory past = {.text = previous, .length = sizeof previous - 1};
    source_memory fresh = {.text = delta, .length = sizeof delta - 1};
    compact_memory ordinary_past, ordinary_fresh;
    const mpd_hls_compact_workspace previous_work = compact_work(&ordinary_past), update_work = compact_work(&ordinary_fresh);
    mpd_hls_compact_snapshot old, reference;
    assert(read_compact(&past, NULL, &previous_work, &old) == 0);
    assert(read_compact(&fresh, &old, &update_work, &reference) == 0);

    uint8_t window[512], retained[1024], pending[64];
    mpd_hls_seekable_source first = {.read_at = read_at, .context = &past, .length = past.length,
        .window = window, .retained = retained, .pending = pending, .window_capacity = sizeof window,
        .retained_capacity = sizeof retained, .pending_capacity = sizeof pending};
    mpd_hls_seekable_source update = first;
    update.context = &fresh;
    update.length = fresh.length;
    mpd_hls_prepared_media_source prepared;
    assert(mpd_hls_prepare_media_source_utf8(&first, base, sizeof base - 1, &prepared) == 0);
    visit_memory visited_past, visited_fresh;
    const mpd_hls_live_workspace first_media = media_work(&visited_past), update_media = media_work(&visited_fresh);
    const mpd_hls_stream_row_workspace first_rows = row_work(&visited_past), update_rows = row_work(&visited_fresh);
    const mpd_hls_stream_history history = {.prepared = &prepared, .workspace = &first_media, .rows = &first_rows};
    visit_check check = {.reference = &reference};
    mpd_hls_live_snapshot result;
    assert(mpd_hls_visit_delta_source_utf8(&update, base, sizeof base - 1, &history,
        &update_media, &update_rows, check_row, &check, &result) == 0);
    assert(check.count[0] == 3 && check.count[1] == 3 && result.segment_count == 3 && result.part_count == 3);
    assert(result.duration == reference.media.duration && result.map_count == 2 && result.key_count == 2 &&
        result.declaration_count == reference.media.declaration_count && result.flags == reference.media.flags);
    compare_text(result.removed_date_ranges, reference.media.removed_date_ranges);
    for (int32_t i = 0; i < result.map_count; ++i) {
        compare_url(reference.segments.prefix, reference.media.maps[i].url, result.maps[i].url);
        assert(result.maps[i].key == reference.media.maps[i].key);
    }
    for (int32_t i = 0; i < result.key_count; ++i)
        compare_url(reference.segments.prefix, reference.media.keys[i].fields[MPD_HLS_LIVE_KEY_URI],
            result.keys[i].fields[MPD_HLS_LIVE_KEY_URI]);
    for (int32_t i = 0; i < result.declaration_count; ++i) {
        const mpd_hls_live_declaration a = reference.media.declarations[i], b = result.declarations[i];
        assert(a.kind == b.kind && a.last_msn == b.last_msn && a.last_part == b.last_part);
        compare_text(a.attributes, b.attributes);
        compare_text(a.id, b.id);
    }

    first.window_capacity = update.window_capacity = 128;
    assert(mpd_hls_prepare_media_source_utf8(&first, base, sizeof base - 1, &prepared) == 0);
    check = (visit_check){.reference = &reference};
    assert(mpd_hls_visit_delta_source_utf8(&update, base, sizeof base - 1, &history,
        &update_media, &update_rows, check_row, &check, &result) == 0);
    assert(check.count[0] == 3 && check.count[1] == 3);
    compare_text(result.removed_date_ranges, reference.media.removed_date_ranges);

    static const uint8_t stale[] = "#EXTM3U\n#EXT-X-MEDIA-SEQUENCE:18\n#EXT-X-SKIP:SKIPPED-SEGMENTS=1\n";
    static const uint8_t missing[] = "#EXTM3U\n#EXT-X-MEDIA-SEQUENCE:20\n#EXT-X-SKIP:SKIPPED-SEGMENTS=3\n";
    const source_memory malformed[] = {
        {.text = stale, .length = sizeof stale - 1}, {.text = missing, .length = sizeof missing - 1}};
    const int32_t expected[] = {MPD_HLS_LIVE_STALE, MPD_HLS_LIVE_MISSING_HISTORY};
    for (size_t i = 0; i < sizeof malformed / sizeof *malformed; ++i) {
        fresh = malformed[i];
        update.length = fresh.length;
        check = (visit_check){.reference = &reference};
        assert(mpd_hls_visit_delta_source_utf8(&update, base, sizeof base - 1, &history,
            &update_media, &update_rows, check_row, &check, &result) == expected[i]);
        assert(check.count[0] == 0 && check.count[1] == 0 && result.segment_count == 0 && result.part_count == 0);
    }

    static const uint8_t empty_prefix[] =
        "#EXTM3U\n#EXT-X-MEDIA-SEQUENCE:20\n#EXT-X-SKIP:SKIPPED-SEGMENTS=0\n#EXTINF:4,\nclip.mp4\n";
    fresh = (source_memory){.text = empty_prefix, .length = sizeof empty_prefix - 1};
    update.length = fresh.length;
    assert(read_compact(&fresh, &old, &update_work, &reference) == 0);
    check = (visit_check){.reference = &reference};
    past.read_bytes = 0;
    assert(mpd_hls_visit_delta_source_utf8(&update, base, sizeof base - 1, &history,
        &update_media, &update_rows, check_row, &check, &result) == 0);
    assert(check.count[0] == 1 && check.count[1] == 0 && past.read_bytes < past.length);
    check_variable_replay();
    check_narrow_update();
    puts("HLS delta streaming preserves retained rows, ranges, metadata order and DATE-RANGE updates.");
}
