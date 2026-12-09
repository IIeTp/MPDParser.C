#include "mpd-hls-compact.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    mpd_hls_line urls[4];
    mpd_hls_compact_run runs[2];
    mpd_hls_live_map maps[1];
    mpd_hls_compact_span history[2];
    uint8_t text[256];
} storage;

static mpd_hls_compact_workspace workspace(storage *block, int32_t rows, int32_t history)
{
    return (mpd_hls_compact_workspace){
        .media = {.maps = block->maps, .map_capacity = 1, .bytes = block->text, .byte_capacity = sizeof block->text},
        .segments = {
            .urls = block->urls, .runs = block->runs, .capacity = rows,
            .url_capacity = rows, .run_capacity = 2
        },
        .history = block->history, .history_capacity = history
    };
}

static int32_t read(const char *source, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *work, mpd_hls_compact_snapshot *result)
{
    static const char base[] = "https://cdn.test/live/media.m3u8";
    return mpd_hls_read_compact_media_utf8((const uint8_t *)source, (int32_t)strlen(source),
        (const uint8_t *)base, sizeof base - 1, previous, work, result);
}

static bool exact_url(mpd_hls_live_text prefix, mpd_hls_live_text url, const char *expected)
{
    uint8_t bytes[96];
    const int32_t length = (int32_t)strlen(expected);
    return mpd_hls_write_prefixed_url_utf8(prefix, url, bytes, sizeof bytes) == length &&
        memcmp(bytes, expected, (size_t)length) == 0;
}

static bool media_row(const mpd_hls_compact_snapshot *view, int32_t ordinal, int64_t msn, int64_t start)
{
    static const char expected[] = "https://cdn.test/live/clip.m4s?auth=a%2F1#track";
    uint8_t bytes[sizeof expected - 1];
    mpd_hls_live_segment row;
    return mpd_hls_write_compact_media_row_utf8(view, false, ordinal, &row, bytes, sizeof bytes) == (int32_t)sizeof bytes &&
        row.sequence == msn && row.duration == 4 && row.discontinuity == 0 &&
        row.map == 0 && row.key == -1 && row.part_index == -1 &&
        row.flags == (MPD_HLS_LIVE_DURATION_VALID | MPD_HLS_LIVE_RANGE_VALID | MPD_HLS_LIVE_HAS_RANGE) &&
        row.range.start == start && row.range.end == start + 5 &&
        memcmp(bytes, expected, sizeof bytes) == 0;
}

static bool init_map(const mpd_hls_compact_snapshot *view)
{
    return view->media.map_count == 1 && view->media.maps[0].key == -1 &&
        exact_url(view->segments.prefix, view->media.maps[0].url, "https://cdn.test/live/init.mp4");
}

static bool shares(const mpd_hls_compact_span *span, const storage *block, int32_t first, int32_t count)
{
    return span->first == first && span->count == count &&
        span->rows.runs == block->runs && span->rows.text == block->text;
}

static int fail(const char *message)
{
    fprintf(stderr, "HLS compact delta: %s\n", message);
    return 1;
}

typedef struct {
    const mpd_hls_compact_snapshot *view;
    uint8_t *output;
    bool part, query, include_fields, valid;
    int32_t next, stop_at;
} visit_check;

static bool compare_visit(void *context, int32_t ordinal, const mpd_hls_live_segment *row,
    const uint8_t *url, int32_t size)
{
    visit_check *state = context;
    uint8_t bytes[128];
    mpd_hls_live_segment expected;
    const int32_t count = mpd_hls_write_compact_media_row_utf8(state->view, state->part, ordinal,
        state->include_fields ? &expected : NULL, state->query ? NULL : bytes, state->query ? 0 : sizeof bytes);
    state->valid = state->valid && ordinal == state->next++ && count > 0 && size == count &&
        (state->query ? url == NULL : url == state->output && memcmp(url, bytes, (size_t)size) == 0) &&
        (state->include_fields ? row && row->url.bytes == url && row->url.length == expected.url.length &&
            memcmp(&row->duration, &expected.duration, sizeof row->duration) == 0 &&
            row->sequence == expected.sequence && row->program_date_time == expected.program_date_time &&
            row->range.start == expected.range.start && row->range.end == expected.range.end &&
            row->discontinuity == expected.discontinuity && row->part_index == expected.part_index &&
            row->map == expected.map && row->key == expected.key && row->flags == expected.flags : row == NULL);
    if (state->valid && state->output)
        state->output[0] ^= UINT8_MAX;
    return state->valid && ordinal != state->stop_at;
}

static bool visits_match(const mpd_hls_compact_snapshot *view, bool part)
{
    const int32_t total = part ? view->media.part_count : view->media.segment_count;
    const int32_t first = total > 2 ? 1 : 0;
    const int32_t count = total - first;
    uint8_t url[128];
    visit_check fields = {.view = view, .output = url, .part = part, .include_fields = true, .valid = true,
        .next = first, .stop_at = -1};
    visit_check query = {.view = view, .part = part, .query = true, .valid = true, .next = first, .stop_at = -1};
    visit_check early = fields;
    visit_check single = fields;
    early.stop_at = first;
    return mpd_hls_visit_compact_media_rows_utf8(view, part, first, count, url, sizeof url, true,
        compare_visit, &fields) == count && fields.valid && fields.next == total &&
        mpd_hls_visit_compact_media_rows_utf8(view, part, first, count, NULL, 0, false,
            compare_visit, &query) == count && query.valid && query.next == total &&
        mpd_hls_visit_compact_media_rows_utf8(view, part, total, 0, url, sizeof url, true,
            compare_visit, &fields) == 0 && fields.next == total &&
        mpd_hls_visit_compact_media_rows_utf8(view, part, first, count + 1, url, sizeof url, true,
            compare_visit, &fields) == MPD_HLS_INVALID && fields.next == total &&
        (count == 0 || (mpd_hls_visit_compact_media_rows_utf8(view, part, first, 1, url, sizeof url, true,
            compare_visit, &single) == 1 && single.valid && single.next == first + 1 &&
            mpd_hls_visit_compact_media_rows_utf8(view, part, first, count, url, 0, true,
            compare_visit, &early) == MPD_HLS_CAPACITY && early.next == first &&
            mpd_hls_visit_compact_media_rows_utf8(view, part, first, count, url, sizeof url, true,
                compare_visit, &early) == 1 && early.valid && early.next == first + 1));
}

#define M3U_HEADER "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n"
#define SIGNED_RANGE "#EXTINF:4,\n#EXT-X-BYTERANGE:5\nclip.m4s?auth=a%2F1#track\n"

static bool long_history(void)
{
    enum { window = 80, updates = 72 };
    const int64_t first_msn = INT64_MAX - window - updates;
    char full[8192], delta[updates][256];
    const int header = snprintf(full, sizeof full, M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:%" PRId64 "\n"
        "#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@100\nclip.m4s?auth=a%%2F1#track\n", first_msn);
    static const char range[] = SIGNED_RANGE;
    if (header < 0 || (size_t)header + (window - 1) * (sizeof range - 1) >= sizeof full)
        return false;
    size_t length = (size_t)header;
    for (int32_t i = 1; i < window; ++i) {
        memcpy(full + length, range, sizeof range - 1);
        length += sizeof range - 1;
    }
    full[length] = '\0';

    storage blocks[updates + 1];
    mpd_hls_compact_span history[2][window - 1];
    mpd_hls_compact_workspace seed = workspace(&blocks[0], window, 0);
    seed.segments.urls = NULL;
    seed.segments.url_capacity = 0;
    mpd_hls_compact_snapshot previous;
    if (read(full, NULL, &seed, &previous) != 0)
        return false;

    for (int32_t step = 1; step <= updates; ++step) {
        const int32_t row = step - 1;
        const int64_t msn = first_msn + step;
        const int written = snprintf(delta[row], sizeof delta[row], M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:%" PRId64 "\n"
            "#EXT-X-SKIP:SKIPPED-SEGMENTS=%d\n%s", msn, window - 1, range);
        if (written < 0 || (size_t)written >= sizeof delta[row])
            return false;
        mpd_hls_compact_workspace work = workspace(&blocks[step], 1, 0);
        work.history = history[row % 2];
        work.history_capacity = window - 1;

        mpd_hls_compact_snapshot next;
        if (read(delta[row], &previous, &work, &next) != 0 || next.history_count != step ||
            next.history_segments != window - 1 || next.media.segment_count != window)
            return false;
        previous = next;
    }

    // The seed contributes a sliced multi-row span. Later owners contribute one row each.
    if (previous.history[0].first != updates || previous.history[0].count != window - updates)
        return false;
    for (int32_t i = 0; i < window; ++i) {
        if (!media_row(&previous, i, first_msn + updates + i, 100 + 5 * (updates + i)))
            return false;
    }
    return visits_match(&previous, false);
}

typedef struct {
    mpd_hls_line segment_urls[8], part_urls[8];
    mpd_hls_compact_run segment_runs[8], part_runs[8];
    mpd_hls_compact_span history[8];
    mpd_hls_live_map maps[8];
    mpd_hls_live_key keys[8];
    mpd_hls_live_declaration declarations[8];
    uint8_t text[4096];
} complex_storage;

static mpd_hls_compact_workspace complex_workspace(complex_storage *block)
{
    return (mpd_hls_compact_workspace){
        .media = {.maps = block->maps, .map_capacity = 8, .keys = block->keys, .key_capacity = 8,
            .declarations = block->declarations, .declaration_capacity = 8,
            .bytes = block->text, .byte_capacity = sizeof block->text},
        .segments = {.urls = block->segment_urls, .runs = block->segment_runs, .capacity = 8,
            .url_capacity = 8, .run_capacity = 8},
        .parts = {.urls = block->part_urls, .runs = block->part_runs, .capacity = 8,
            .url_capacity = 8, .run_capacity = 8},
        .history = block->history, .history_capacity = 8
    };
}

static bool get_row(const mpd_hls_compact_snapshot *view, bool part, int32_t ordinal, const char *url,
    mpd_hls_live_segment *row)
{
    uint8_t bytes[128];
    const int32_t length = (int32_t)strlen(url);
    return mpd_hls_write_compact_media_row_utf8(view, part, ordinal, row, bytes, sizeof bytes) == length &&
        memcmp(bytes, url, (size_t)length) == 0;
}

static bool matches_text(mpd_hls_live_text text, const char *expected)
{
    const int32_t length = (int32_t)strlen(expected);
    return text.length == length && memcmp(text.bytes, expected, (size_t)length) == 0;
}

static bool encrypted_init(const mpd_hls_compact_snapshot *view, const mpd_hls_live_segment *row)
{
    if (row->map < 0 || row->map >= view->media.map_count ||
        row->key < 0 || row->key >= view->media.key_count)
        return false;
    const mpd_hls_live_map *map = view->media.maps + row->map;
    const mpd_hls_live_key *key = view->media.keys + row->key;
    return map->key == row->key && map->range.start == 4 && map->range.end == 14 &&
        matches_text(key->fields[MPD_HLS_LIVE_KEY_METHOD], "AES-128") &&
        key->has_iv == 1 && key->iv[15] == 2 &&
        exact_url(view->segments.prefix, map->url, "https://cdn.test/live/active/init.mp4") &&
        exact_url(view->segments.prefix, key->fields[MPD_HLS_LIVE_KEY_URI], "https://cdn.test/live/active/key.bin");
}

static bool retained_date_range(const mpd_hls_compact_snapshot *view)
{
    int32_t ranges = 0;
    for (int32_t i = 0; i < view->media.declaration_count; ++i) {
        const mpd_hls_live_declaration *row = view->media.declarations + i;
        if (row->kind == MPD_HLS_TAG_DATE_RANGE) {
            ++ranges;
            if (!matches_text(row->id, "retain") || !matches_text(row->attributes,
                "ID=\"retain\",END-DATE=\"2025-01-01T04:05:10Z\",START-DATE=\"2025-01-01T04:05:06Z\""))
                return false;
        }
    }
    return ranges == 1;
}

static int32_t read_generation(const char *source, bool packed, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *work, const mpd_hls_packed_media_storage *plan, mpd_hls_compact_snapshot *result)
{
    static const uint8_t base[] = "https://cdn.test/live/media.m3u8";
    if (!packed)
        return read(source, previous, work, result);
    return mpd_hls_read_packed_media_utf8((const uint8_t *)source, (int32_t)strlen(source),
        base, sizeof base - 1, previous, work, plan, result);
}

static bool range_column_history(void)
{
    static const char rows[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:20\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@100\nclip.m4s?auth=a%2F1#track\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:7@105\nclip.m4s?auth=a%2F1#track\n";
    static const char delta[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:20\n#EXT-X-SKIP:SKIPPED-SEGMENTS=2\n" SIGNED_RANGE;
    static const uint8_t base[] = "https://cdn.test/live/media.m3u8";
    static const char url[] = "https://cdn.test/live/clip.m4s?auth=a%2F1#track";
    // A long comment reaches packed sizing with only two media rows.
    char full[4098];
    memcpy(full, rows, sizeof rows - 1);
    memset(full + sizeof rows - 1, '#', sizeof full - sizeof rows - 1);
    full[sizeof full - 2] = '\n';
    full[sizeof full - 1] = '\0';
    mpd_hls_packed_media_storage legacy, packed;
    if (mpd_hls_measure_packed_media_utf8((const uint8_t *)full, sizeof full - 1,
            base, sizeof base - 1, NULL, NULL, &legacy) != 0 ||
        mpd_hls_measure_packed_media_with_ranges_utf8((const uint8_t *)full, sizeof full - 1,
            base, sizeof base - 1, NULL, NULL, &packed) != 0 ||
        legacy.media.segment_runs != 2 || legacy.media.segment_durations.bytes != 0 ||
        packed.media.segment_runs != 1 || packed.media.segment_durations.bytes != 20)
        return false;

    storage seed_block, delta_block;
    mpd_hls_compact_workspace seed_work = workspace(&seed_block, 2, 0);
    seed_work.media.byte_capacity = packed.media.text_bytes - 1;
    seed_work.segments.run_capacity = packed.media.segment_runs;
    seed_work.segments.url_capacity = packed.media.segment_urls;
    mpd_hls_compact_snapshot seed, next;
    if (read_generation(full, true, NULL, &seed_work, &packed, &seed) != MPD_HLS_CAPACITY)
        return false;
    ++seed_work.media.byte_capacity;
    if (read_generation(full, true, NULL, &seed_work, &packed, &seed) != 0 ||
        seed.segments.run_count != 1 || seed.segments.count != 2 || !visits_match(&seed, false))
        return false;

    const mpd_hls_compact_workspace delta_work = workspace(&delta_block, 1, 1);
    if (read(delta, &seed, &delta_work, &next) != 0 || next.history_segments != 2 ||
        next.history_count != 1 || !shares(next.history, &seed_block, 0, 2))
        return false;
    memset(&seed, 0, sizeof seed);
    static const int64_t ends[] = {100, 105, 112, 117};
    for (int32_t ordinal = 0; ordinal < 3; ++ordinal) {
        mpd_hls_live_segment row;
        if (!get_row(&next, false, ordinal, url, &row) || row.range.start != ends[ordinal] ||
            row.range.end != ends[ordinal + 1] || row.sequence != 20 + ordinal || row.duration != 4 ||
            !(row.flags & MPD_HLS_LIVE_HAS_RANGE))
            return false;
    }
    return visits_match(&next, false);
}

static bool complex_history(bool packed)
{
    char full[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:20\n#EXT-X-DISCONTINUITY-SEQUENCE:3\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"expired/key.bin\",IV=0x1\n#EXT-X-MAP:URI=\"expired/init.mp4\"\n"
        "#EXTINF:4,\nexpired.m4s\n#EXT-X-DISCONTINUITY\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"active/key.bin\",IV=0x2\n"
        "#EXT-X-MAP:URI=\"active/init.mp4\",BYTERANGE=\"10@4\"\n"
        "#EXT-X-PROGRAM-DATE-TIME:2025-01-01T04:05:06Z\n"
        "#EXT-X-DATERANGE:ID=\"retain\",START-DATE=\"2025-01-01T04:05:06Z\"\n"
        "#EXT-X-DATERANGE:ID=\"expired\",START-DATE=\"2025-01-01T04:05:06Z\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@100\nclip.m4s\n"
        "#EXT-X-PART:DURATION=1,URI=\"old-22.m4s\",INDEPENDENT=YES\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5\nclip.m4s\n"
        "#EXT-X-PART:DURATION=1,URI=\"discard-23.m4s\"\n";
    char first[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:21\n#EXT-X-DISCONTINUITY-SEQUENCE:4\n"
        "#EXT-X-PLAYLIST-TYPE:EVENT\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=2,RECENTLY-REMOVED-DATERANGES=\"expired\"\n"
        "#EXT-X-DATERANGE:ID=\"retain\",END-DATE=\"2025-01-01T04:05:10Z\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"new-23.m4s\",GAP=YES\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5\n./clip.m4s\n"
        "#EXT-X-PART:DURATION=1,URI=\"discard-24.m4s\"\n"
        "#EXT-X-RENDITION-REPORT:URI=\"other.m3u8\",LAST-MSN=23\n";
    char second[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:22\n#EXT-X-DISCONTINUITY-SEQUENCE:4\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=2,RECENTLY-REMOVED-DATERANGES=\"\"\n"
        "#EXT-X-KEY:METHOD=NONE\n#EXT-X-MAP:URI=\"clear/init.mp4\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"new-24.m4s\"\n#EXTINF:4,\nclear.m4s\n";
    static const uint8_t base[] = "https://cdn.test/live/media.m3u8";
    complex_storage blocks[3];
    mpd_hls_compact_snapshot views[3];
    char *inputs[] = {full, first, second};
    for (int32_t i = 0; i < 3; ++i) {
        mpd_hls_compact_workspace work = complex_workspace(blocks + i);
        work.segments.capacity = i ? 1 : 3;
        work.parts.capacity = i == 2 ? 1 : 2;
        const mpd_hls_compact_snapshot *previous = i ? views + i - 1 : NULL;
        mpd_hls_packed_media_storage plan;
        if (packed) {
            const uint8_t *input = (const uint8_t *)inputs[i];
            const int32_t length = (int32_t)strlen(inputs[i]);
            int32_t status = mpd_hls_measure_packed_media_utf8(input, length, base, sizeof base - 1, previous, NULL, &plan);
            if (status != 0 || plan.media.history_spans != i * 2 || plan.media.text_bytes > work.media.byte_capacity ||
                (uint32_t)plan.media.segment_runs > (uint32_t)work.segments.run_capacity ||
                (uint32_t)plan.media.part_runs > (uint32_t)work.parts.run_capacity) {
                fprintf(stderr, "HLS complex delta generation %d packed sizing: %d\n", i, status);
                return false;
            }
            work.media.byte_capacity = plan.media.text_bytes;
            work.media.map_capacity = plan.media.rows.maps;
            work.media.key_capacity = plan.media.rows.keys;
            work.media.declaration_capacity = plan.media.rows.declarations;
            work.segments.run_capacity = plan.media.segment_runs;
            work.parts.run_capacity = plan.media.part_runs;
        }
        work.history_capacity = i * 2;
        if (previous) {
            mpd_hls_compact_workspace short_work = work;
            --short_work.history_capacity;
            mpd_hls_compact_snapshot rejected;
            if (read_generation(inputs[i], packed, previous, &short_work, &plan, &rejected) != MPD_HLS_CAPACITY ||
                rejected.history_count || rejected.part_history_count || rejected.media.segment_count)
                return false;
        }
        const int32_t status = read_generation(inputs[i], packed, previous, &work, &plan, views + i);
        if (status != 0) {
            fprintf(stderr, "HLS complex delta generation %d (%s): %d\n", i, packed ? "packed" : "compact", status);
            return false;
        }
        if (views[i].history_segments != (i ? 2 : 0) || views[i].history_parts != i ||
            views[i].history_count != i || views[i].part_history_count != i)
            return false;
        // Each generation must outlive its input bytes, including metadata used by the next delta.
        memset(inputs[i], 0, strlen(inputs[i]));
    }

    const mpd_hls_compact_snapshot *one = views + 1, *two = views + 2;
    mpd_hls_live_segment row;
    const bool first_ok = one->media.segment_count == 3 && one->media.part_count == 3 && one->media.duration == 12 &&
        matches_text(one->media.playlist_type, "EVENT") && matches_text(one->media.removed_date_ranges, "expired") &&
        one->media.declaration_count == 2 && one->media.declarations[1].kind == MPD_HLS_TAG_RENDITION_REPORT &&
        matches_text(one->media.declarations[1].attributes, "URI=\"other.m3u8\",LAST-MSN=23") &&
        retained_date_range(one) &&
        get_row(one, false, 0, "https://cdn.test/live/clip.m4s", &row) && row.sequence == 21 &&
        row.program_date_time == INT64_C(638713011060000000) && row.discontinuity == 4 && encrypted_init(one, &row) &&
        get_row(one, true, 0, "https://cdn.test/live/old-22.m4s", &row) && row.sequence == 22 &&
        (row.flags & MPD_HLS_LIVE_SUPERSEDED) && (row.flags & MPD_HLS_LIVE_INDEPENDENT) && encrypted_init(one, &row) &&
        get_row(one, false, 2, "https://cdn.test/live/clip.m4s", &row) && row.sequence == 23 &&
        row.range.start == 110 && row.range.end == 115 && encrypted_init(one, &row);
    memset(views, 0, 2 * sizeof *views);
    for (int32_t i = 0; i < 2; ++i) {
        memset(blocks[i].history, 0, sizeof blocks[i].history);
        memset(blocks[i].maps, 0, sizeof blocks[i].maps);
        memset(blocks[i].keys, 0, sizeof blocks[i].keys);
        memset(blocks[i].declarations, 0, sizeof blocks[i].declarations);
    }
    return first_ok && visits_match(two, false) && visits_match(two, true) &&
        two->media.segment_count == 3 && two->media.part_count == 3 && two->media.duration == 12 &&
        retained_date_range(two) &&
        get_row(two, true, 0, "https://cdn.test/live/old-22.m4s", &row) && row.sequence == 22 &&
        (row.flags & MPD_HLS_LIVE_SUPERSEDED) && encrypted_init(two, &row) &&
        get_row(two, true, 1, "https://cdn.test/live/new-23.m4s", &row) && row.sequence == 23 &&
        (row.flags & MPD_HLS_LIVE_SUPERSEDED) && (row.flags & MPD_HLS_LIVE_GAP) && encrypted_init(two, &row) &&
        get_row(two, true, 2, "https://cdn.test/live/new-24.m4s", &row) && row.sequence == 24 &&
        (row.flags & MPD_HLS_LIVE_SUPERSEDED) && row.key == -1 && row.map >= 0 &&
        exact_url(two->segments.prefix, two->media.maps[row.map].url, "https://cdn.test/live/clear/init.mp4");
}

static int32_t append_signed_rows(char *text, int32_t used, int32_t capacity, int32_t first, int32_t end)
{
    for (int32_t i = first; i < end; ++i) {
        const int written = snprintf(text + used, (size_t)(capacity - used),
            "#EXTINF:4,\n./clip-%08d.m4s?auth=a%%2F%08d&exp=123#track\n", i, 101 + 7 * i);
        if (written < 0 || written >= capacity - used)
            return -1;
        used += written;
    }
    return used;
}

static bool packed_history(void)
{
    enum { seed_rows = 128, skipped = 2, fresh = 8, sequence = 100 };
    static const char header[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:100\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"active/key.bin\",IV=0x2\n"
        "#EXT-X-MAP:URI=\"active/init.mp4\",BYTERANGE=\"10@4\"\n";
    static const char prior_part[] = "#EXT-X-PART:DURATION=1,URI=\"prior.m4s\"\n";
    char seed[16384], delta[1024];
    memcpy(seed, header, sizeof header - 1);
    int32_t seed_size = append_signed_rows(seed, sizeof header - 1, sizeof seed, 0, seed_rows - skipped);
    if (seed_size < 0 || seed_size + (int32_t)sizeof prior_part >= (int32_t)sizeof seed)
        return false;
    memcpy(seed + seed_size, prior_part, sizeof prior_part - 1);
    seed_size = append_signed_rows(seed, seed_size + sizeof prior_part - 1, sizeof seed, seed_rows - skipped, seed_rows);
    const int32_t delta_header = snprintf(delta, sizeof delta, M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:%d\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=%d\n", sequence + seed_rows - skipped, skipped);
    if (seed_size < 0 || delta_header < 0 || delta_header >= (int32_t)sizeof delta)
        return false;
    const int32_t delta_size = append_signed_rows(delta, delta_header, sizeof delta, seed_rows, seed_rows + fresh);
    if (delta_size < 0)
        return false;

    static const uint8_t base[] = "https://cdn.test/live/media.m3u8";
    const uint8_t *full = (const uint8_t *)seed, *update = (const uint8_t *)delta;
    complex_storage storage[2];
    mpd_hls_packed_media_storage plan;
    mpd_hls_compact_snapshot previous, snapshot;
    mpd_hls_compact_workspace work = complex_workspace(storage);
    if (mpd_hls_measure_packed_media_utf8(full, seed_size, base, sizeof base - 1, NULL, NULL, &plan) != 0 ||
        plan.segments.bytes == 0 || plan.media.text_bytes > work.media.byte_capacity ||
        plan.media.segment_runs != 1 || plan.media.part_runs != 1)
        return false;
    work.segments.capacity = seed_rows;
    work.segments.urls = NULL;
    work.segments.url_capacity = 0;
    work.segments.run_capacity = plan.media.segment_runs;
    work.parts.run_capacity = plan.media.part_runs;
    work.media.byte_capacity = plan.media.text_bytes;
    if (mpd_hls_read_packed_media_utf8(full, seed_size, base, sizeof base - 1, NULL, &work, &plan, &previous) != 0)
        return false;

    work = complex_workspace(storage + 1);
    if (mpd_hls_measure_packed_media_utf8(update, delta_size, base, sizeof base - 1, &previous, NULL, &plan) != 0 ||
        plan.segments.bytes == 0 || plan.media.text_bytes > work.media.byte_capacity ||
        plan.media.segment_runs < 1 || plan.media.segment_runs > work.segments.run_capacity || plan.media.part_runs != 0)
        return false;
    work.segments.urls = NULL;
    work.segments.url_capacity = 0;
    work.segments.run_capacity = plan.media.segment_runs;
    work.parts.run_capacity = plan.media.part_runs;
    work.media.byte_capacity = plan.media.text_bytes;
    work.history_capacity = plan.media.history_spans;
    if (mpd_hls_read_packed_media_utf8(update, delta_size, base, sizeof base - 1, &previous, &work, &plan, &snapshot) != 0 ||
        snapshot.media.segment_count != skipped + fresh || snapshot.media.part_count != 1 ||
        snapshot.history_segments != skipped || snapshot.history_parts != 1 || snapshot.segments.run_count != 1)
        return false;
    mpd_hls_live_segment row;
    if (!get_row(&snapshot, true, 0, "https://cdn.test/live/prior.m4s", &row) ||
        row.sequence != sequence + seed_rows - skipped || !(row.flags & MPD_HLS_LIVE_SUPERSEDED) || !encrypted_init(&snapshot, &row))
        return false;
    for (int32_t i = 0; i < skipped + fresh; ++i) {
        const int32_t index = seed_rows - skipped + i;
        char expected[128];
        snprintf(expected, sizeof expected, "https://cdn.test/live/clip-%08d.m4s?auth=a%%2F%08d&exp=123#track",
            index, 101 + 7 * index);
        if (!get_row(&snapshot, false, i, expected, &row) || row.sequence != sequence + index ||
            !encrypted_init(&snapshot, &row))
            return false;
    }
    return visits_match(&snapshot, false) && visits_match(&snapshot, true);
}

static int32_t append_rotating_rows(char *text, int32_t used, int32_t capacity, int32_t first, int32_t end)
{
    for (int32_t i = first; i < end; ++i) {
        const int written = snprintf(text + used, (size_t)(capacity - used),
            "#EXT-X-KEY:METHOD=AES-128,URI=\"key-%d.bin\",IV=0x1\n#EXT-X-MAP:URI=\"map-%d.mp4\"\n"
            "#EXT-X-PART:DURATION=1,URI=\"part-%d.m4s\"\n#EXTINF:4,\nsegment-%d.m4s\n", i, i, i, i);
        if (written < 0 || written >= capacity - used)
            return -1;
        used += written;
    }
    return used;
}

static bool wide_metadata(void)
{
    enum { width = 24 };
    static const char delta[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:1\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=23,RECENTLY-REMOVED-DATERANGES=\"date-0\"\n"
        "#EXT-X-DATERANGE:ID=\"date-5\",END-DATE=\"2025-01-01T04:05:10Z\"\n";
    static const uint8_t base[] = "https://cdn.test/live/media.m3u8";
    char source[8192] = M3U_HEADER;
    int32_t used = (int32_t)strlen(source);
    for (int32_t i = 0; i < width; ++i) {
        const int32_t bytes = snprintf(source + used, sizeof source - (size_t)used,
            "#EXT-X-DATERANGE:ID=\"date-%d\",START-DATE=\"2025-01-01T04:05:06Z\"\n", i);
        if (bytes < 0 || bytes >= (int32_t)sizeof source - used)
            return false;
        used += bytes;
    }
    if (append_rotating_rows(source, used, sizeof source, 0, width) < 0)
        return false;
    mpd_hls_line urls[2][width];
    mpd_hls_compact_run runs[2][width];
    mpd_hls_live_map maps[2][width];
    mpd_hls_live_key keys[2][width];
    mpd_hls_live_declaration dates[2][width];
    mpd_hls_compact_span spans[2 * width];
    uint8_t text[2][8192];
    const mpd_hls_compact_workspace original = {
        .media = {.maps = maps[0], .map_capacity = width, .keys = keys[0], .key_capacity = width,
            .declarations = dates[0], .declaration_capacity = width, .bytes = text[0], .byte_capacity = sizeof text[0]},
        .segments = {.urls = urls[0], .runs = runs[0], .capacity = width, .url_capacity = width, .run_capacity = width},
        .parts = {.urls = urls[1], .runs = runs[1], .capacity = width, .url_capacity = width, .run_capacity = width}
    };
    mpd_hls_compact_snapshot seed, result;
    if (read(source, NULL, &original, &seed) != 0 || seed.media.key_count != width || seed.media.declaration_count != width)
        return false;
    mpd_hls_packed_media_storage plan;
    if (mpd_hls_measure_packed_media_utf8((const uint8_t *)delta, sizeof delta - 1, base, sizeof base - 1,
        &seed, NULL, &plan) != 0 || plan.media.history_spans > 2 * width || plan.media.text_bytes > (int32_t)sizeof text[1] ||
        plan.media.segment_runs != 0 || plan.media.part_runs != 0)
        return false;
    const mpd_hls_compact_workspace update = {
        .media = {.maps = maps[1], .map_capacity = width - 1, .keys = keys[1], .key_capacity = width - 1,
            .declarations = dates[1], .declaration_capacity = width - 1, .bytes = text[1], .byte_capacity = plan.media.text_bytes},
        .history = spans, .history_capacity = plan.media.history_spans
    };
    mpd_hls_live_segment segment, part;
    return read_generation(delta, true, &seed, &update, &plan, &result) == 0 &&
        result.media.segment_count == width - 1 && result.media.part_count == width - 1 &&
        result.media.map_count == width - 1 && result.media.key_count == width - 1 &&
        result.media.declaration_count == width - 1 && result.history_count == 1 && result.part_history_count == 1 &&
        get_row(&result, false, width - 2, "https://cdn.test/live/segment-23.m4s", &segment) &&
        get_row(&result, true, width - 2, "https://cdn.test/live/part-23.m4s", &part) &&
        segment.key == width - 2 && segment.key == part.key && segment.map == part.map &&
        matches_text(result.media.declarations[4].attributes,
            "ID=\"date-5\",END-DATE=\"2025-01-01T04:05:10Z\",START-DATE=\"2025-01-01T04:05:06Z\"");
}

static bool fractional_duration(void)
{
    static const char seed[] = M3U_HEADER
        "#EXTINF:0.1,\nchunk.m4s\n#EXTINF:0.1,\nchunk.m4s\n#EXTINF:0.1,\nchunk.m4s\n"
        "#EXTINF:0.1,\nchunk.m4s\n#EXTINF:0.1,\nchunk.m4s\n#EXTINF:0.1,\nchunk.m4s\n";
    static const char delta[] = M3U_HEADER "#EXT-X-SKIP:SKIPPED-SEGMENTS=6\n";
    complex_storage initial, next;
    const mpd_hls_compact_workspace initial_work = complex_workspace(&initial), next_work = complex_workspace(&next);
    mpd_hls_compact_snapshot previous, snapshot;
    return read(seed, NULL, &initial_work, &previous) == 0 &&
        previous.segments.run_count == 1 && read(delta, &previous, &next_work, &snapshot) == 0 &&
        snapshot.media.segment_count == 6 && snapshot.media.duration == previous.media.duration;
}

static bool expanded_delta(void)
{
    char seed[] = M3U_HEADER
        "#EXT-X-DATERANGE:ID=\"drop\",START-DATE=\"2025-01-01T04:05:06Z\"\n"
        "#EXT-X-DATERANGE:ID=\"keep\",START-DATE=\"2025-01-01T04:05:06Z\"\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin\",IV=0x1\n#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@10\nchunk.m4s\n";
    char delta[] = M3U_HEADER
        "#EXT-X-DEFINE:NAME=\"removed\",VALUE=\"drop\"\n"
        "#EXT-X-DEFINE:NAME=\"id\",VALUE=\"keep\"\n"
        "#EXT-X-DEFINE:NAME=\"media\",VALUE=\"./chunk.m4s\"\n"
        "#EXT-X-SKIP:SKIPPED-SEGMENTS=1,RECENTLY-REMOVED-DATERANGES=\"{$removed}\"\n"
        "#EXT-X-DATERANGE:ID=\"{$id}\",END-DATE=\"2025-01-01T04:05:10Z\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"part.m4s\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5\n{$media}\n"
        "#EXT-X-KEY:METHOD=NONE\n#EXT-X-PART:DURATION=1,URI=\"part.m4s\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5\n{$media}\n";
    static const uint8_t base[] = "https://cdn.test/live/media.m3u8";
    complex_storage initial, next;
    const mpd_hls_compact_workspace initial_work = complex_workspace(&initial);
    mpd_hls_compact_workspace work = complex_workspace(&next);
    mpd_hls_variable variables[3];
    mpd_hls_variable_workspace expansion = {.variables = variables, .variable_capacity = 3};
    uint8_t line[256];
    work.expansion = &expansion;
    work.line = line;
    work.line_capacity = sizeof line;
    mpd_hls_compact_snapshot previous, snapshot;
    mpd_hls_packed_media_storage plan;
    if (read(seed, NULL, &initial_work, &previous) != 0)
        return false;
    memset(seed, 0, sizeof seed);
    if (mpd_hls_measure_packed_media_utf8((const uint8_t *)delta, sizeof delta - 1, base, sizeof base - 1,
            &previous, &work, &plan) != 0 || plan.media.history_spans != 1 ||
        plan.media.text_bytes > work.media.byte_capacity || plan.media.rows.declarations > work.media.declaration_capacity ||
        plan.media.rows.keys != 1 || plan.media.segment_runs != 2 || plan.media.part_runs != 2)
        return false;
    work.media.byte_capacity = plan.media.text_bytes;
    work.media.key_capacity = plan.media.rows.keys;
    work.media.declaration_capacity = plan.media.rows.declarations;
    work.history_capacity = plan.media.history_spans;
    work.segments.capacity = plan.media.rows.segments;
    work.parts.capacity = plan.media.rows.parts;
    work.segments.run_capacity = plan.media.segment_runs;
    work.parts.run_capacity = plan.media.part_runs;
    if (read_generation(delta, true, &previous, &work, &plan, &snapshot) != 0)
        return false;
    memset(delta, 0, sizeof delta);
    memset(line, 0, sizeof line);
    mpd_hls_live_segment row;
    return snapshot.media.segment_count == 3 && snapshot.media.part_count == 2 && snapshot.media.declaration_count == 1 &&
        matches_text(snapshot.media.removed_date_ranges, "drop") &&
        matches_text(snapshot.media.declarations[0].attributes,
            "ID=\"keep\",END-DATE=\"2025-01-01T04:05:10Z\",START-DATE=\"2025-01-01T04:05:06Z\"") &&
        get_row(&snapshot, false, 1, "https://cdn.test/live/chunk.m4s", &row) &&
        row.map == 0 && row.key == 0 && row.range.start == 15 && row.range.end == 20 &&
        get_row(&snapshot, false, 2, "https://cdn.test/live/chunk.m4s", &row) &&
        row.map == 0 && row.key == -1 && row.range.start == 20 && row.range.end == 25 &&
        get_row(&snapshot, true, 0, "https://cdn.test/live/part.m4s", &row) && row.key == 0 &&
        get_row(&snapshot, true, 1, "https://cdn.test/live/part.m4s", &row) && row.key == -1;
}

static bool rotating_keys_and_maps(void)
{
    enum { width = 3, updates = 24 };
    complex_storage blocks[width + 1];
    char inputs[width + 1][1024];
    mpd_hls_compact_snapshot recent[2];
    for (int32_t step = 0; step <= updates; ++step) {
        const int32_t block = step % (width + 1), index = step % 2;
        char *input = inputs[block];
        const int32_t capacity = sizeof inputs[block];
        int32_t used = snprintf(input, (size_t)capacity, M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:%d\n", step);
        if (used < 0 || used >= capacity)
            return false;
        if (step) {
            const int32_t size = snprintf(input + used, (size_t)(capacity - used),
                "#EXT-X-SKIP:SKIPPED-SEGMENTS=%d\n", width - 1);
            if (size < 0 || size >= capacity - used)
                return false;
            used += size;
        }
        if (append_rotating_rows(input, used, capacity, step ? step + width - 1 : 0, step + width) < 0)
            return false;
        const mpd_hls_compact_snapshot *previous = step ? recent + (1 - index) : NULL;
        mpd_hls_compact_snapshot *view = recent + index;
        mpd_hls_compact_workspace work = complex_workspace(blocks + block);
        work.media.key_capacity = work.media.map_capacity = width;
        work.parts.capacity = work.segments.capacity = step ? 1 : width;
        if (read(input, previous, &work, view) != 0 || view->media.key_count != width || view->media.map_count != width ||
            view->media.segment_count != width || view->media.part_count != width)
            return false;
        for (int32_t ordinal = 0; ordinal < width; ++ordinal) {
            mpd_hls_live_segment segment, part;
            char segment_url[96], part_url[96], map_url[96], key_url[96];
            const int32_t sequence = step + ordinal;
            snprintf(segment_url, sizeof segment_url, "https://cdn.test/live/segment-%d.m4s", sequence);
            snprintf(part_url, sizeof part_url, "https://cdn.test/live/part-%d.m4s", sequence);
            snprintf(map_url, sizeof map_url, "https://cdn.test/live/map-%d.mp4", sequence);
            snprintf(key_url, sizeof key_url, "https://cdn.test/live/key-%d.bin", sequence);
            if (!get_row(view, false, ordinal, segment_url, &segment) || !get_row(view, true, ordinal, part_url, &part) ||
                segment.sequence != sequence || part.sequence != sequence || !(part.flags & MPD_HLS_LIVE_SUPERSEDED) ||
                segment.key < 0 || segment.key >= view->media.key_count || segment.key != part.key ||
                segment.map < 0 || segment.map >= view->media.map_count || segment.map != part.map)
                return false;
            const mpd_hls_live_map *map = view->media.maps + segment.map;
            const mpd_hls_live_key *key = view->media.keys + segment.key;
            if (map->key != segment.key ||
                !exact_url(view->segments.prefix, map->url, map_url) ||
                !exact_url(view->segments.prefix, key->fields[MPD_HLS_LIVE_KEY_URI], key_url))
                return false;
        }
    }
    return true;
}

int main(void)
{
    if (!range_column_history())
        return fail("packed range column retains exact rows and implicit offsets");
    if (!wide_metadata())
        return fail("wide retained metadata and date range sizing");
    if (!fractional_duration())
        return fail("retained fractional duration rounding");
    if (!expanded_delta())
        return fail("on-the-fly DEFINE in delta metadata");
    static const char full[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:20\n#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXTINF:4,\nolder.m4s\n#EXTINF:4,\n#EXT-X-BYTERANGE:5@100\n./clip.m4s?auth=a%2F1#track\n"
        SIGNED_RANGE SIGNED_RANGE;
    static const char delta1[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:21\n#EXT-X-SKIP:SKIPPED-SEGMENTS=3\n" SIGNED_RANGE;
    static const char delta2[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:22\n#EXT-X-SKIP:SKIPPED-SEGMENTS=3\n" SIGNED_RANGE;
    static const char delta3[] = M3U_HEADER "#EXT-X-MEDIA-SEQUENCE:24\n#EXT-X-SKIP:SKIPPED-SEGMENTS=2\n" SIGNED_RANGE;
    storage seed_block, first_block, second_block, third_block;
    const mpd_hls_compact_workspace seed_work = workspace(&seed_block, 4, 0);
    const mpd_hls_compact_workspace first_work = workspace(&first_block, 1, 1);
    mpd_hls_compact_workspace second_work = workspace(&second_block, 1, 1);
    const mpd_hls_compact_workspace third_work = workspace(&third_block, 1, 2);
    mpd_hls_compact_snapshot seed, first, second, third;

    if (read(full, NULL, &seed_work, &seed) != 0 || seed.media.segment_count != 4 ||
        seed.segments.count != 4 || seed.segments.run_count != 2 ||
        seed.segments.urls != seed_block.urls || seed.history_count != 0 || !init_map(&seed) ||
        !media_row(&seed, 3, 23, 110))
        return fail("direct seed rows");

    if (read(delta1, &seed, &first_work, &first) != 0)
        return fail("first delta");
    memset(&seed, 0, sizeof seed);
    if (first.media.segment_count != 4 || first.media.duration != 16 ||
        first.segments.count != 1 || first.history_segments != 3 ||
        first.history_count != 1 || first.history != first_block.history ||
        !shares(first.history, &seed_block, 1, 3) || first.history[0].rows.urls != seed_block.urls ||
        !init_map(&first) || !media_row(&first, 0, 21, 100) || !media_row(&first, 3, 24, 115))
        return fail("first delta history or implicit range");

    if (read(delta2, &first, &second_work, &second) != MPD_HLS_CAPACITY ||
        second.history_count != 0 || second.media.segment_count != 0 || !media_row(&first, 3, 24, 115))
        return fail("insufficient span capacity preserves the previous result");

    second_work.history_capacity = 2;
    if (read(delta2, &first, &second_work, &second) != 0)
        return fail("second delta");
    memset(&first, 0, sizeof first);
    memset(first_block.history, 0, sizeof first_block.history);
    if (second.media.segment_count != 4 || second.segments.count != 1 || second.history_segments != 3 ||
        second.history_count != 2 || second.history != second_block.history ||
        !shares(second.history, &seed_block, 2, 2) ||
        !shares(second.history + 1, &first_block, 0, 1) ||
        !init_map(&second) || !media_row(&second, 0, 22, 105) ||
        !media_row(&second, 1, 23, 110) || !media_row(&second, 2, 24, 115) ||
        !media_row(&second, 3, 25, 120))
        return fail("second delta flattens span ownership");

    if (read(delta3, &second, &third_work, &third) != 0)
        return fail("third delta");
    memset(&second, 0, sizeof second);
    memset(second_block.history, 0, sizeof second_block.history);
    memset(&seed_block, 0, sizeof seed_block);
    if (third.media.segment_count != 3 || third.segments.count != 1 || third.history_segments != 2 ||
        third.history_count != 2 || third.history != third_block.history ||
        !shares(third.history, &first_block, 0, 1) ||
        !shares(third.history + 1, &second_block, 0, 1) ||
        !init_map(&third) || !media_row(&third, 0, 24, 115) ||
        !media_row(&third, 1, 25, 120) || !media_row(&third, 2, 26, 125))
        return fail("third delta no longer references expired seed buffers");

    if (!long_history())
        return fail("large mixed history with consecutive media sequence numbers");
    if (!complex_history(false) || !complex_history(true))
        return fail("complex delta retains rows and metadata across generations");
    if (!packed_history())
        return fail("complex delta shares packed URL history");
    if (!rotating_keys_and_maps())
        return fail("rotating keys and maps stay bounded as expired arenas are reused");

    puts("HLS compact delta ownership and range checks passed.");
    return 0;
}
