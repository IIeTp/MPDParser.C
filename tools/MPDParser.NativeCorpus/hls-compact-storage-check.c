#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"
#include "mpd-hls-compact.h"
#include "mpd-hls-resolved.h"

static bool range_parsing_check(test_library library)
{
    enum { valid = 1, explicit_offset = 2 };
    typeof(&mpd_parse_hls_byte_range_utf8) parse =
        (typeof(parse))test_library_symbol(library, "mpd_parse_hls_byte_range_utf8");
    if (!parse)
        return false;
    static const struct {
        const char *text;
        int64_t implicit_offset;
        int32_t status;
        mpd_hls_byte_range range;
    } cases[] = {
        {"5", 10, valid, {10, 15}},
        {"5", INT64_MAX - 5, valid, {INT64_MAX - 5, INT64_MAX}},
        {"5", INT64_MAX - 4, 0, {-1, -1}},
        {"12x", 0, 0, {-1, -1}},
        {"15@+23", 0, valid | explicit_offset, {23, 38}},
        {"15@23e1", 0, valid | explicit_offset, {230, 245}},
        {"15@-1", 0, explicit_offset, {-1, -1}},
        {"1@0000000000000000", -1, valid | explicit_offset, {0, 1}},
        {"1@00000000000000000", -1, valid | explicit_offset, {0, 1}},
        {"05@0010", -1, valid | explicit_offset, {10, 15}},
        {" +5e1 \t@ 2.7 ", -1, valid | explicit_offset, {2, 52}},
        {"00000000000000000005@10", 0, valid | explicit_offset, {10, 15}},
        {"9223372036854775807@0", 0, valid | explicit_offset, {0, INT64_MAX}},
        {"1@9223372036854775806", 0, valid | explicit_offset, {INT64_MAX - 1, INT64_MAX}},
        {"2@9223372036854775806", 0, explicit_offset, {-1, -1}},
        {"1@2@3", 0, explicit_offset, {-1, -1}},
        {"5@", 0, explicit_offset, {-1, -1}},
        {"@5", 0, explicit_offset, {-1, -1}},
        {"0@5", 0, explicit_offset, {-1, -1}},
        {"5", -1, 0, {-1, -1}},
        {"", 0, 0, {-1, -1}}
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        const char *text = cases[i].text;
        mpd_hls_byte_range range = {-1, -1};
        const int32_t status = parse((const uint8_t *)text, (int32_t)strlen(text), cases[i].implicit_offset, &range);
        if (status != cases[i].status || range.start != cases[i].range.start || range.end != cases[i].range.end) {
            fprintf(stderr, "HLS byte range '%s': status %d, expected %d\n", text, status, cases[i].status);
            return false;
        }
    }
    // Cross the 18-byte fast path limit and exercise every split, including
    // short offsets and offsets large enough for a full eight-digit group.
    size_t checks = 0;
    int64_t size = 0;
    for (int32_t left = 1; left <= 18; ++left) {
        size = size * 10 + left % 10;
        int64_t offset = 0;
        for (int32_t right = 1; right <= 18; ++right) {
            offset = offset * 10 + (right + 5) % 10;
            const int32_t length = left + 1 + right;
            for (size_t shift = 0; shift < 16; ++shift) {
                uint8_t *storage = malloc(shift + length);
                if (!storage)
                    return false;
                uint8_t *text = storage + shift;
                for (int32_t i = 0; i < left; ++i)
                    text[i] = (uint8_t)('0' + (i + 1) % 10);
                text[left] = '@';
                for (int32_t i = 1; i <= right; ++i)
                    text[left + i] = (uint8_t)('0' + (i + 5) % 10);
                mpd_hls_byte_range range = {-1, -1};
                const int32_t status = parse(text, length, -1, &range);
                bool ok = status == (valid | explicit_offset) && range.start == offset && range.end == offset + size;
                for (int32_t i = 0; ok && i < length; ++i) {
                    if (i == left)
                        continue;
                    const uint8_t digit = text[i];
                    text[i] = 0xff;
                    range = (mpd_hls_byte_range){-1, -1};
                    ok = parse(text, length, -1, &range) == explicit_offset && range.start == -1 && range.end == -1;
                    text[i] = digit;
                }
                free(storage);
                if (!ok) {
                    fprintf(stderr, "HLS byte range failed for widths %d and %d at offset %zu\n", left, right, shift);
                    return false;
                }
                checks += (size_t)length;
            }
        }
    }
    printf("%zu HLS byte range width checks passed\n", checks);
    return true;
}

static bool has_text(mpd_hls_live_text text, const char *part)
{
    const size_t length = strlen(part);
    for (size_t i = 0; i + length <= (size_t)text.length; ++i) {
        if (memcmp(text.bytes + i, part, length) == 0)
            return true;
    }
    return false;
}

static bool repeated_url_storage_check(typeof(&mpd_hls_measure_media_storage_utf8) measure,
    typeof(&mpd_hls_read_compact_media_utf8) read, typeof(&mpd_hls_write_compact_media_row_utf8) write_row)
{
    static const uint8_t input[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "#EXTINF:4,\na.m4s\n#EXTINF:4,\nb.m4s\n#EXTINF:4,\na.m4s\n#EXTINF:4,\nb.m4s\n";
    static const uint8_t base[] = "https://cdn.test/live/index.m3u8";
    uint8_t bytes[128];
    mpd_hls_line urls[4];
    mpd_hls_compact_run timing[4];
    mpd_hls_media_storage size;
    if (measure(input, sizeof input - 1, base, sizeof base - 1, &size) != 0 || size.rows.segments != 4 ||
        (uint32_t)size.text_bytes > sizeof bytes || (uint32_t)size.segment_urls > 4 || size.segment_runs != 1)
        return false;
    const mpd_hls_compact_workspace work = {
        .media = {.bytes = bytes, .byte_capacity = size.text_bytes},
        .segments = {.urls = urls, .runs = timing, .capacity = 4, .url_capacity = size.segment_urls,
            .run_capacity = size.segment_runs}
    };
    mpd_hls_compact_snapshot view;
    if (read(input, sizeof input - 1, base, sizeof base - 1, NULL, &work, &view) != 0 ||
        view.media.bytes_used != size.text_bytes || view.segments.urls != urls)
        return false;
    static const char *const expected[] = {
        "https://cdn.test/live/a.m4s", "https://cdn.test/live/b.m4s"
    };
    uint8_t rendered[64];
    for (int32_t i = 0; i < 4; ++i) {
        const char *url = expected[i % 2];
        const int32_t length = (int32_t)strlen(url);
        if (write_row(&view, false, i, NULL, rendered, sizeof rendered) != length ||
            memcmp(rendered, url, (size_t)length) != 0)
            return false;
    }
    return urls[0].start == urls[2].start && urls[1].start == urls[3].start;
}

static bool indexed_date_range_storage_check(typeof(&mpd_hls_measure_media_storage_utf8) measure,
    typeof(&mpd_hls_read_compact_media_utf8) read)
{
    enum { ranges = 48 };
    static const uint8_t base[] = "https://cdn.test/live/index.m3u8";
    char source[4096] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n";
    size_t length = strlen(source);
    for (int32_t i = ranges; i > 0; --i) {
        const int written = snprintf(source + length, sizeof source - length,
            "#EXT-X-DATERANGE:ID=\"date-%02d\",X-ORIGINAL=\"kept\"\n", i - 1);
        if (written < 0 || (size_t)written >= sizeof source - length)
            return false;
        length += (size_t)written;
    }
    // Both IDs share an index bucket. Updating its head must keep the next link.
    static const char updates[] = "#EXT-X-DATERANGE:ID=\"date-20\",X-FIRST=\"earlier\"\n"
        "#EXT-X-DATERANGE:ID=\"date-20\",X-FIRST=\"latest\",X-CHAIN=\"kept\"\n"
        "#EXT-X-DATERANGE:ID=\"date-16\",X-NEXT=\"kept\"\n"
        "#EXTINF:4,\nchunk.mp4\n"
        "#EXT-X-RENDITION-REPORT:URI=\"other.m3u8\",LAST-MSN=42,LAST-PART=17\n";
    if (sizeof updates > sizeof source - length)
        return false;
    memcpy(source + length, updates, sizeof updates);
    length += sizeof updates - 1;

    uint8_t bytes[4096];
    mpd_hls_compact_run timing;
    mpd_hls_live_declaration declarations[ranges + 4];
    mpd_hls_media_storage plan;
    const uint8_t *input = (const uint8_t *)source;
    if (measure(input, (int32_t)length, base, sizeof base - 1, &plan) != 0 ||
        (uint32_t)plan.rows.declarations > sizeof declarations / sizeof *declarations ||
        (uint32_t)plan.text_bytes > sizeof bytes || plan.segment_runs != 1)
        return false;
    const mpd_hls_compact_workspace workspace = {
        .media = {.bytes = bytes, .byte_capacity = plan.text_bytes, .declarations = declarations,
            .declaration_capacity = plan.rows.declarations},
        .segments = {.runs = &timing, .capacity = 1, .run_capacity = 1}
    };
    mpd_hls_compact_snapshot view;
    if (read(input, (int32_t)length, base, sizeof base - 1, NULL, &workspace, &view) != 0 ||
        view.media.declaration_count != ranges + 1)
        return false;
    for (int32_t i = 0; i < ranges; ++i) {
        const mpd_hls_live_declaration *row = declarations + i;
        char id[16];
        const int id_length = snprintf(id, sizeof id, "date-%02d", ranges - i - 1);
        if (row->kind != MPD_HLS_TAG_DATE_RANGE || row->last_msn != -1 || row->last_part != -1 ||
            row->id.length != id_length || memcmp(row->id.bytes, id, (size_t)id_length) != 0 ||
            !has_text(row->attributes, "X-ORIGINAL=\"kept\""))
            return false;
    }
    const mpd_hls_live_text head = declarations[ranges - 1 - 20].attributes;
    const mpd_hls_live_text next = declarations[ranges - 1 - 16].attributes;
    return has_text(head, "X-FIRST=\"latest\"") && !has_text(head, "X-FIRST=\"earlier\"") &&
        has_text(head, "X-CHAIN=\"kept\"") && has_text(next, "X-NEXT=\"kept\"") &&
        declarations[ranges].kind == MPD_HLS_TAG_RENDITION_REPORT && declarations[ranges].last_msn == 42 &&
        declarations[ranges].last_part == 17;
}

static bool date_range_storage_check(typeof(&mpd_hls_measure_media_storage_utf8) measure,
    typeof(&mpd_hls_read_compact_media_utf8) read, bool exceed_table)
{
    static const char base[] = "https://cdn.test/live/index.m3u8";
    char source[4096] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "#EXT-X-DATERANGE:ID=\"one\",X-FIRST=\"kept\",X-SHARED=\"old\"\n"
        "#EXT-X-DATERANGE:ID=\"two\",X-ONE=\"1\"\n"
        "#EXT-X-DATERANGE:ID=\"two\",X-TWO=\"2\"\n"
        "#EXTINF:4,\nchunk.mp4\n";
    size_t length = strlen(source);
    if (exceed_table) {
        static const char extra[] = "#EXT-X-DATERANGE:ID=\"x-one\",X-META=\"keep\"\n"
            "#EXT-X-DATERANGE:ID=\"x-two\",X-META=\"keep\"\n"
            "#EXT-X-DATERANGE:ID=\"x-three\",X-META=\"keep\"\n";
        memcpy(source + length, extra, sizeof extra);
        length += sizeof extra - 1;
    }
    for (int i = 0; i < 40; ++i) {
        const int written = snprintf(source + length, sizeof source - length,
            "#EXT-X-DATERANGE:ID=\"one\",X-%02d=\"value\"\n", i);
        if (written < 0 || (size_t)written >= sizeof source - length)
            return false;
        length += (size_t)written;
    }
    const int written = snprintf(source + length, sizeof source - length,
        "#EXT-X-DATERANGE:ID=\"one\",X-SHARED=\"last\"\n");
    if (written < 0 || (size_t)written >= sizeof source - length)
        return false;
    length += (size_t)written;

    uint8_t bytes[4096];
    mpd_hls_live_declaration declarations[48];
    mpd_hls_media_storage size;
    if (measure((const uint8_t *)source, (int32_t)length, (const uint8_t *)base, sizeof base - 1, &size) != 0 ||
        size.rows.segments != 1 || (!exceed_table && size.rows.declarations != 2) ||
        (uint32_t)size.rows.declarations > sizeof declarations / sizeof *declarations || size.text_bytes <= 0 ||
        (size_t)size.text_bytes > sizeof bytes || (uint32_t)size.segment_urls > 1 || size.segment_runs != 1)
        return false;

    mpd_hls_line url;
    mpd_hls_compact_run timing;
    const mpd_hls_compact_workspace work = {
        .media = {.declarations = declarations, .declaration_capacity = size.rows.declarations,
            .bytes = bytes, .byte_capacity = size.text_bytes},
        .segments = {.urls = &url, .runs = &timing, .capacity = 1, .url_capacity = size.segment_urls,
            .run_capacity = size.segment_runs}
    };
    mpd_hls_compact_snapshot view;
    return read((const uint8_t *)source, (int32_t)length, (const uint8_t *)base, sizeof base - 1,
            NULL, &work, &view) == 0 && view.media.declaration_count == (exceed_table ? 5 : 2) &&
        has_text(declarations[0].attributes, "X-FIRST=\"kept\"") &&
        has_text(declarations[0].attributes, "X-00=\"value\"") &&
        has_text(declarations[0].attributes, "X-39=\"value\"") &&
        has_text(declarations[0].attributes, "X-SHARED=\"last\"") &&
        !has_text(declarations[0].attributes, "X-SHARED=\"old\"") &&
        has_text(declarations[1].attributes, "ID=\"two\",X-TWO=\"2\",X-ONE=\"1\"");
}

typedef struct {
    typeof(&mpd_hls_measure_media_storage_utf8) measure;
    typeof(&mpd_hls_read_compact_media_utf8) read;
    typeof(&mpd_hls_measure_packed_media_utf8) measure_packed;
    typeof(&mpd_hls_read_packed_media_utf8) read_packed;
    typeof(&mpd_hls_write_compact_media_row_utf8) write_row;
    typeof(&mpd_hls_write_prefixed_url_utf8) write_url;
} media_test_api;

static const uint8_t run_base[] = "https://cdn.test/live/index.m3u8";

static int32_t read_runs(const media_test_api *api, const uint8_t *input, int32_t length,
    const mpd_hls_compact_workspace *work, const mpd_hls_packed_media_storage *plan, mpd_hls_compact_snapshot *view)
{
    if (plan)
        return api->read_packed(input, length, run_base, sizeof run_base - 1, NULL, work, plan, view);
    return api->read(input, length, run_base, sizeof run_base - 1, NULL, work, view);
}

static bool regular_rows(const media_test_api *api, const mpd_hls_compact_snapshot *view, bool parts)
{
    mpd_hls_live_segment row;
    const int32_t last = view->media.segment_count - 1;
    uint8_t url[64];
    if (api->write_row(view, false, last, &row, url, sizeof url) <= 0 ||
        row.sequence != 100 + last || row.duration != 4 || row.range.start != 10 + 5 * last ||
        row.range.end != 15 + 5 * last ||
        row.flags != (MPD_HLS_LIVE_DURATION_VALID | MPD_HLS_LIVE_HAS_RANGE | MPD_HLS_LIVE_RANGE_VALID))
        return false;
    if (!parts)
        return view->media.part_count == 0;
    return view->media.part_count == 2 * view->media.segment_count &&
        view->parts.runs[0].parts_per_sequence == 2 &&
        api->write_row(view, true, view->media.part_count - 1, &row, url, sizeof url) > 0 &&
        row.sequence == 100 + last && row.part_index == 1 && row.duration == 1 &&
        row.flags == (MPD_HLS_LIVE_DURATION_VALID | MPD_HLS_LIVE_RANGE_VALID |
            MPD_HLS_LIVE_SUPERSEDED | MPD_HLS_LIVE_INDEPENDENT);
}

static bool matching_url(const media_test_api *api, mpd_hls_live_text prefix, mpd_hls_live_text url,
    const char *expected)
{
    uint8_t bytes[64];
    const int32_t length = api->write_url(prefix, url, bytes, sizeof bytes);
    return length == (int32_t)strlen(expected) && memcmp(bytes, expected, (size_t)length) == 0;
}

static bool transitioning_metadata(const media_test_api *api, const mpd_hls_compact_snapshot *view)
{
    static const struct {
        const char *map_url;
        const char *key_url;
        mpd_hls_byte_range map_range;
        char raw_iv[4];
        uint8_t iv[16];
    } expected[] = {
        {"https://cdn.test/live/init.mp4", "https://cdn.test/live/k.bin", {32, 48}, "0x1", {[15] = 1}},
        {"https://cdn.test/live/next-init.mp4", "https://cdn.test/keys/other.bin?token=a%2Fb",
            {2, 26}, "0x2", {[15] = 2}}
    };
    if (view->media.map_count != 2 || view->media.key_count != 2)
        return false;
    for (int32_t i = 0; i < 2; ++i) {
        const mpd_hls_live_map *map = view->media.maps + i;
        const mpd_hls_live_key *key = view->media.keys + i;
        const mpd_hls_live_text method = key->fields[MPD_HLS_LIVE_KEY_METHOD];
        const mpd_hls_live_text raw_iv = key->fields[MPD_HLS_LIVE_KEY_RAW_IV];
        if (map->key != i || map->flags != (MPD_HLS_LIVE_HAS_RANGE | MPD_HLS_LIVE_RANGE_VALID) ||
            map->range.start != expected[i].map_range.start || map->range.end != expected[i].map_range.end ||
            !matching_url(api, view->segments.prefix, map->url, expected[i].map_url) ||
            !matching_url(api, view->segments.prefix, key->fields[MPD_HLS_LIVE_KEY_URI], expected[i].key_url) ||
            method.length != 7 || memcmp(method.bytes, "AES-128", 7) != 0 ||
            raw_iv.length != 3 || memcmp(raw_iv.bytes, expected[i].raw_iv, 3) != 0 ||
            key->has_iv != 1 || memcmp(key->iv, expected[i].iv, sizeof key->iv) != 0) {
            fprintf(stderr, "HLS MAP/KEY content mismatch at row %d\n", i);
            return false;
        }
    }
    return true;
}

static bool transitioning_rows(const media_test_api *api, const mpd_hls_compact_snapshot *view)
{
    uint8_t url[64];
    mpd_hls_live_segment row;
    return view->media.segment_count == 5 && view->media.part_count == 8 &&
        transitioning_metadata(api, view) &&
        api->write_row(view, false, 1, &row, url, sizeof url) == sizeof "https://cdn.test/live/clip.mp4" - 1 &&
        memcmp(url, "https://cdn.test/live/clip.mp4", sizeof "https://cdn.test/live/clip.mp4" - 1) == 0 &&
        row.sequence == 8 && row.discontinuity == 2 &&
        row.range.start == 48 && row.range.end == 56 && row.map == 0 && row.key == 0 &&
        api->write_row(view, false, 2, &row, url, sizeof url) > 0 &&
        row.program_date_time == INT64_C(638713011060000000) && row.range.start == 56 &&
        api->write_row(view, false, 3, &row, url, sizeof url) > 0 &&
        row.sequence == 10 && row.program_date_time == -1 && row.discontinuity == 3 && row.map == 1 && row.key == 1 &&
        api->write_row(view, false, 4, &row, url, sizeof url) > 0 &&
        row.duration == 5 && (row.flags & MPD_HLS_LIVE_GAP) &&
        api->write_row(view, true, 6, &row, url, sizeof url) > 0 &&
        row.sequence == 10 && row.part_index == 0 && row.range.start == 17 && row.range.end == 20 &&
        (row.flags & (MPD_HLS_LIVE_GAP | MPD_HLS_LIVE_SUPERSEDED)) ==
            (MPD_HLS_LIVE_GAP | MPD_HLS_LIVE_SUPERSEDED) &&
        api->write_row(view, true, 7, &row, url, sizeof url) > 0 &&
        row.part_index == 1 && row.range.start == 20 && row.range.end == 23 &&
        (row.flags & MPD_HLS_LIVE_INDEPENDENT) && !(row.flags & MPD_HLS_LIVE_GAP);
}

static bool measured_runs(const media_test_api *api, const uint8_t *input, int32_t length,
    int32_t expected_segments, int32_t expected_parts, bool regular)
{
    enum { max_runs = 12 };
    for (int32_t packed = 0; packed <= 1; ++packed) {
        mpd_hls_packed_media_storage plan = {0};
        const int32_t status = packed
            ? api->measure_packed(input, length, run_base, sizeof run_base - 1, NULL, NULL, &plan)
            : api->measure(input, length, run_base, sizeof run_base - 1, &plan.media);
        const mpd_hls_media_storage size = plan.media;
        uint8_t bytes[1024];
        mpd_hls_compact_run segment_runs[max_runs], part_runs[max_runs];
        mpd_hls_line segment_urls[max_runs], part_urls[max_runs];
        mpd_hls_live_map maps[max_runs];
        mpd_hls_live_key keys[max_runs];
        mpd_hls_live_declaration declarations[max_runs];
        if (status != 0 || (!size.segment_durations.bytes && size.segment_runs < expected_segments) ||
            (!size.part_durations.bytes && size.part_runs < expected_parts) ||
            (regular && (size.segment_runs != expected_segments || size.part_runs != expected_parts)) ||
            size.segment_runs > max_runs || size.part_runs > max_runs ||
            (uint32_t)size.segment_urls > max_runs || (uint32_t)size.part_urls > max_runs ||
            (uint32_t)size.rows.declarations > max_runs ||
            (uint32_t)size.rows.maps > max_runs || (uint32_t)size.rows.keys > max_runs ||
            (uint32_t)size.text_bytes > sizeof bytes) {
            fprintf(stderr, "HLS run sizing (%s): %d, runs %d/%d, URLs %d/%d, bytes %d\n",
                packed ? "packed" : "compact", status, size.segment_runs, size.part_runs,
                size.segment_urls, size.part_urls, size.text_bytes);
            return false;
        }
        mpd_hls_compact_workspace work = {
            .media = {.maps = maps, .map_capacity = size.rows.maps, .keys = keys, .key_capacity = size.rows.keys,
                .declarations = declarations, .declaration_capacity = size.rows.declarations,
                .bytes = bytes, .byte_capacity = size.text_bytes},
            .segments = {.urls = segment_urls, .url_capacity = size.segment_urls, .capacity = size.rows.segments,
                .runs = segment_runs, .run_capacity = size.segment_runs},
            .parts = {.urls = part_urls, .url_capacity = size.part_urls, .capacity = size.rows.parts,
                .runs = part_runs, .run_capacity = size.part_runs},
            .storage = &size
        };
        mpd_hls_compact_snapshot view;
        const mpd_hls_packed_media_storage *packed_plan = packed ? &plan : NULL;
        const int32_t written = read_runs(api, input, length, &work, packed_plan, &view);
        if (written != 0 || (!size.segment_durations.bytes && view.segments.run_count != expected_segments) ||
            (!size.part_durations.bytes && view.parts.run_count != expected_parts) ||
            (regular ? !regular_rows(api, &view, expected_parts != 0) : !transitioning_rows(api, &view))) {
            fprintf(stderr, "HLS read with measured runs (%s): %d, wrote %d/%d\n", packed ? "packed" : "compact",
                written, view.segments.run_count, view.parts.run_count);
            return false;
        }
        const int32_t written_part_runs = view.parts.run_count;
        work.segments.run_capacity = view.segments.run_count - 1;
        if (read_runs(api, input, length, &work, packed_plan, &view) != MPD_HLS_CAPACITY || view.media.segment_count)
            return false;
        work.segments.run_capacity = size.segment_runs;
        if (written_part_runs) {
            work.parts.run_capacity = written_part_runs - 1;
            if (read_runs(api, input, length, &work, packed_plan, &view) != MPD_HLS_CAPACITY || view.media.part_count)
                return false;
            work.parts.run_capacity = size.part_runs;
        }
        --work.segments.capacity;
        if (read_runs(api, input, length, &work, packed_plan, &view) != MPD_HLS_CAPACITY || view.media.segment_count)
            return false;
        ++work.segments.capacity;
        if (work.parts.capacity) {
            --work.parts.capacity;
            if (read_runs(api, input, length, &work, packed_plan, &view) != MPD_HLS_CAPACITY || view.media.part_count)
                return false;
        }
    }
    return true;
}

#define RUN_HEADER "#EXTM3U\n#EXT-X-TARGETDURATION:5\n"
#define REPEATED_PART "#EXT-X-PART:DURATION=1,URI=\"part.m4s\",INDEPENDENT=YES\n"
#define RANGE_FIRST "#EXTINF:4,\n#EXT-X-BYTERANGE:5@10\nchunk.mp4\n"
#define RANGE_NEXT "#EXTINF:4,\n#EXT-X-BYTERANGE:5\nchunk.mp4\n"

static bool superseded_parts(const media_test_api *api)
{
#define TWO_PARTS REPEATED_PART REPEATED_PART
#define EIGHT_PARTS TWO_PARTS TWO_PARTS TWO_PARTS TWO_PARTS
#define COMPLETE_SEGMENT "#EXTINF:4,\nchunk.mp4\n"
    static const uint8_t source[] = RUN_HEADER "#EXT-X-MAP:URI=\"a.mp4\"\n" TWO_PARTS
        "#EXT-X-MAP:URI=\"b.mp4\"\n" EIGHT_PARTS EIGHT_PARTS EIGHT_PARTS COMPLETE_SEGMENT
        REPEATED_PART "#EXT-X-DISCONTINUITY\n" COMPLETE_SEGMENT
        REPEATED_PART "#EXT-X-MAP:URI=\"c.mp4\"\n" COMPLETE_SEGMENT
        REPEATED_PART COMPLETE_SEGMENT REPEATED_PART;
#undef COMPLETE_SEGMENT
#undef EIGHT_PARTS
#undef TWO_PARTS
    mpd_hls_compact_run segments[4], parts[30];
    mpd_hls_live_map maps[3];
    uint8_t bytes[256], url[64];
    const mpd_hls_compact_workspace workspace = {
        .media = {.maps = maps, .map_capacity = 3, .bytes = bytes, .byte_capacity = sizeof bytes},
        .segments = {.runs = segments, .run_capacity = 4, .capacity = 4},
        .parts = {.runs = parts, .run_capacity = 30, .capacity = 30}
    };
    mpd_hls_compact_snapshot view;
    if (read_runs(api, source, sizeof source - 1, &workspace, NULL, &view) != 0 ||
        view.media.part_count != 30 || view.media.segment_count != 4 || view.media.map_count != 3 ||
        view.parts.run_count == 0 || view.parts.runs[view.parts.run_count - 1].first != 28)
        return false;

    // MAP and discontinuity changes leave gaps. Rows 28 and 29 share a run, but only 28 is complete.
    for (int32_t i = 0; i < view.media.part_count; ++i) {
        const bool expected = (i >= 2 && i <= 25) || i == 28;
        mpd_hls_live_segment row;
        if (api->write_row(&view, true, i, &row, url, sizeof url) <= 0 ||
            ((row.flags & MPD_HLS_LIVE_SUPERSEDED) != 0) != expected)
            return false;
    }
    return true;
}

static bool large_run(const media_test_api *api, bool parts)
{
    static const char header[] = RUN_HEADER "#EXT-X-MEDIA-SEQUENCE:100\n";
    const char *first = parts ? REPEATED_PART REPEATED_PART RANGE_FIRST : RANGE_FIRST;
    const char *rest = parts ? REPEATED_PART REPEATED_PART RANGE_NEXT : RANGE_NEXT;
    const size_t first_length = strlen(first), rest_length = strlen(rest), rows = parts ? 128 : 32768;
    const size_t size = sizeof header - 1 + first_length + (rows - 1) * rest_length;
    uint8_t *text = malloc(size);
    if (!text)
        return false;
    memcpy(text, header, sizeof header - 1);
    memcpy(text + sizeof header - 1, first, first_length);
    for (size_t i = sizeof header - 1 + first_length; i < size; i += rest_length)
        memcpy(text + i, rest, rest_length);
    const bool correct = measured_runs(api, text, (int32_t)size, 1, parts ? 1 : 0, true);
    free(text);
    return correct;
}

static bool changing_runs(const media_test_api *api)
{
    static const uint8_t input[] = RUN_HEADER "#EXT-X-MEDIA-SEQUENCE:7\n#EXT-X-DISCONTINUITY-SEQUENCE:2\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"k.bin\",IV=0x1\n"
        "#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"16@32\"\n"
        REPEATED_PART REPEATED_PART "#EXTINF:4,\n#EXT-X-BYTERANGE:8@40\nclip.mp4\n"
        "#EXT-X-KEY:IV=0x1,URI=\"./k.bin\",METHOD=AES-128\n"
        "#EXT-X-MAP:URI=\"./init.mp4\",BYTERANGE=\"16@32\"\n"
        REPEATED_PART REPEATED_PART "#EXTINF:4,\n#EXT-X-BYTERANGE:8\nother/../clip.mp4\n"
        "#EXT-X-PROGRAM-DATE-TIME:2025-01-01T04:05:06Z\n"
        REPEATED_PART REPEATED_PART "#EXTINF:4,\n#EXT-X-BYTERANGE:8\nclip.mp4\n"
        "#EXT-X-DISCONTINUITY\n#EXT-X-KEY:METHOD=AES-128,URI=\"../keys/other.bin?token=a%2Fb\",IV=0x2\n"
        "#EXT-X-MAP:URI=\"next-init.mp4\",BYTERANGE=\"24@2\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"part.m4s\",GAP=YES,BYTERANGE=\"3@17\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"part.m4s\",INDEPENDENT=YES,BYTERANGE=\"3\"\n"
        "#EXTINF:5,\nclip.mp4\n#EXT-X-GAP\n#EXTINF:5,\nclip.mp4\n";
    return measured_runs(api, input, sizeof input - 1, 4, 3, false);
}

static bool changing_part_period(const media_test_api *api)
{
#define SEGMENT_TWO REPEATED_PART REPEATED_PART "#EXTINF:4,\nchunk.mp4\n"
#define SEGMENT_THREE REPEATED_PART SEGMENT_TWO
    static const uint8_t input[] = RUN_HEADER "#EXT-X-MAP:URI=\"init.mp4\"\n"
        SEGMENT_TWO SEGMENT_TWO "#EXT-X-MAP:URI=\"./init.mp4\"\n"
        SEGMENT_THREE SEGMENT_THREE SEGMENT_THREE;
#undef SEGMENT_THREE
#undef SEGMENT_TWO
    mpd_hls_media_storage plan;
    if (api->measure(input, sizeof input - 1, run_base, sizeof run_base - 1, &plan) != 0 ||
        plan.part_runs != 3 || plan.segment_runs < 1 || plan.segment_runs > 2 ||
        plan.rows.maps > 2 || plan.text_bytes > 256)
        return false;
    mpd_hls_compact_run segments[2], parts[3];
    mpd_hls_live_map maps[2];
    uint8_t bytes[256];
    const mpd_hls_compact_workspace workspace = {
        .media = {.maps = maps, .map_capacity = plan.rows.maps, .bytes = bytes, .byte_capacity = plan.text_bytes},
        .segments = {.runs = segments, .run_capacity = plan.segment_runs, .capacity = 5},
        .parts = {.runs = parts, .run_capacity = plan.part_runs, .capacity = 13}
    };
    mpd_hls_compact_snapshot view;
    uint8_t url[64];
    mpd_hls_live_segment row;
    return read_runs(api, input, sizeof input - 1, &workspace, NULL, &view) == 0 &&
        view.media.map_count == 1 && view.parts.run_count == 3 && view.segments.run_count == 1 &&
        api->write_row(&view, true, 12, &row, url, sizeof url) > 0 &&
        row.sequence == 4 && row.part_index == 2 && (row.flags & MPD_HLS_LIVE_SUPERSEDED);
}

static bool bitrate_runs(const media_test_api *api)
{
    static const uint8_t input[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
        "#EXTINF:4,\nchunk.mp4\n"
        "#EXT-X-BITRATE:1200\n#EXTINF:4,\nchunk.mp4\n#EXTINF:4,\nchunk.mp4\n"
        "#EXT-X-BITRATE:2400\n#EXTINF:4,\nchunk.mp4\n";
    mpd_hls_media_storage plan;
    if (api->measure(input, sizeof input - 1, run_base, sizeof run_base - 1, &plan) != 0 ||
        plan.rows.segments != 4 || plan.segment_runs != 3 || plan.segment_urls != 0) {
        fputs("HLS bitrate changes must split segment runs.\n", stderr);
        return false;
    }

    uint8_t bytes[128];
    mpd_hls_compact_run timing[3];
    if ((uint32_t)plan.text_bytes > sizeof bytes)
        return false;
    const mpd_hls_compact_workspace workspace = {
        .media = {.bytes = bytes, .byte_capacity = plan.text_bytes},
        .segments = {.runs = timing, .capacity = 4, .run_capacity = plan.segment_runs}
    };
    mpd_hls_compact_snapshot view;
    if (read_runs(api, input, sizeof input - 1, &workspace, NULL, &view) != 0 || view.segments.run_count != 3)
        return false;
    static const uint32_t expected[] = {0, 1200, 1200, 2400};
    for (int32_t i = 0; i < 4; ++i) {
        mpd_hls_live_segment row;
        if (api->write_row(&view, false, i, &row, NULL, 0) <= 0 ||
            mpd_hls_segment_bitrate_kbps(&row) != expected[i] || (row.flags & MPD_HLS_LIVE_SUPERSEDED))
            return false;
    }
    return true;
}

int test_main(int argc, test_path_char **argv)
{
    if (argc != 2)
        return 2;
    test_library library = test_library_open(argv[1]);
    if (!library)
        return 2;
    typeof(&mpd_hls_measure_media_storage_utf8) measure =
        (typeof(measure))test_library_symbol(library, "mpd_hls_measure_media_storage_utf8");
    typeof(&mpd_hls_read_compact_media_utf8) read =
        (typeof(read))test_library_symbol(library, "mpd_hls_read_compact_media_utf8");
    typeof(&mpd_hls_write_compact_media_row_utf8) write_row =
        (typeof(write_row))test_library_symbol(library, "mpd_hls_write_compact_media_row_utf8");
    typeof(&mpd_hls_measure_packed_media_utf8) measure_packed =
        (typeof(measure_packed))test_library_symbol(library, "mpd_hls_measure_packed_media_utf8");
    typeof(&mpd_hls_read_packed_media_utf8) read_packed =
        (typeof(read_packed))test_library_symbol(library, "mpd_hls_read_packed_media_utf8");
    typeof(&mpd_hls_write_prefixed_url_utf8) write_url =
        (typeof(write_url))test_library_symbol(library, "mpd_hls_write_prefixed_url_utf8");
    if (!measure || !read || !write_row || !measure_packed || !read_packed || !write_url) {
        fputs("Exact media storage API unavailable.\n", stderr);
        return 1;
    }
    static const char source[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MAP:URI=\"init.mp4\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:5@10\nchunk.mp4\n#EXTINF:4,\n#EXT-X-BYTERANGE:5\nchunk.mp4\n";
    static const char base[] = "https://cdn.test/live/index.m3u8";
    mpd_hls_media_storage size;
    if (measure((const uint8_t *)source, sizeof source - 1, (const uint8_t *)base, sizeof base - 1, &size) != 0 ||
        size.rows.segments != 2 || size.rows.maps != 1 || size.segment_urls != 0 || size.segment_runs != 1 ||
        size.text_bytes <= 0 || size.text_bytes > 80)
        return 1;
    mpd_hls_compact_run timing[2];
    mpd_hls_live_map map;
    uint8_t bytes[80];
    mpd_hls_compact_workspace work = {
        .media = {.maps = &map, .map_capacity = 1, .bytes = bytes, .byte_capacity = size.text_bytes},
        .segments = {.runs = timing, .capacity = 2, .run_capacity = size.segment_runs}
    };
    mpd_hls_compact_snapshot view;
    mpd_hls_live_segment row;
    uint8_t rendered[64];
    static const char expected[] = "https://cdn.test/live/chunk.mp4";
    if (read((const uint8_t *)source, sizeof source - 1, (const uint8_t *)base, sizeof base - 1,
        NULL, &work, &view) != 0 || view.media.bytes_used != size.text_bytes ||
        write_row(&view, false, 1, &row, rendered, sizeof rendered) != (int32_t)sizeof expected - 1 ||
        memcmp(rendered, expected, sizeof expected - 1) != 0 || row.range.start != 15 || row.range.end != 20)
        return 1;
    --work.media.byte_capacity;
    if (read((const uint8_t *)source, sizeof source - 1, (const uint8_t *)base, sizeof base - 1,
        NULL, &work, &view) != MPD_HLS_CAPACITY)
        return 1;
    if (!range_parsing_check(library) || !repeated_url_storage_check(measure, read, write_row) ||
        !date_range_storage_check(measure, read, false) || !date_range_storage_check(measure, read, true) ||
        !indexed_date_range_storage_check(measure, read))
        return 1;
    const media_test_api api = {measure, read, measure_packed, read_packed, write_row, write_url};
    if (!large_run(&api, false) || !large_run(&api, true) || !changing_runs(&api) ||
        !changing_part_period(&api) || !superseded_parts(&api) || !bitrate_runs(&api))
        return 1;
    puts("HLS exact arena test passed");
    return 0;
}
