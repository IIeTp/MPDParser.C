#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"

#include "mpd-hls-compact.h"

enum { rows = 4096, token_size = 32, final_rows = 8, prefix_rows = rows - 1 };

static const uint8_t base[] = "https://cdn.example.test/a/b/index.m3u8?auth=playlist#x";
static const char directory[] = "https://cdn.example.test/a/b/";
static uint32_t random_state = 733;

static char hex_char(bool uppercase)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return (uppercase ? "0123456789ABCDEF" : "0123456789abcdef")[random_state & 15u];
}

static void setup_repeat(char *name, int32_t index, int32_t mode)
{
    if (mode == 0) {
        sprintf(name, "clip-%08d.m4s?auth=a%%2F%08d&exp=123#track", index, 101 + 7 * index);
        return;
    }
    char signature[token_size + 1];
    for (int32_t i = 0; i < token_size; ++i)
        signature[i] = hex_char(mode == 1 || index % 2 == 0);
    signature[token_size] = 0;
    sprintf(name, "clip-%d.m4s?auth=%s&exp=123#track", index, signature);
}

static void check_mixed_long_urls(typeof(&mpd_hls_measure_packed_media_utf8) measure,
    typeof(&mpd_hls_read_packed_media_utf8) read, typeof(&mpd_hls_write_compact_media_row_utf8) write,
    bool long_parts)
{
    enum { count = 128, prefix = 1536 };
    char wide_base[prefix + 64];
    int32_t directory_bytes = sprintf(wide_base, "https://long.example.test/");
    memset(wide_base + directory_bytes, 'x', prefix);
    directory_bytes += prefix;
    const int32_t base_bytes = directory_bytes + sprintf(wide_base + directory_bytes, "/index.m3u8?x=5");
    ++directory_bytes;
    char playlist[count * 160];
    int32_t used = sprintf(playlist, "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n"
        "#EXT-X-PART-INF:PART-TARGET=1\n");
    for (int32_t i = 0; i < count; ++i) {
        char long_ref[64], short_ref[64];
        const char *path = i % 23 == 1 ? "https://other.example.test/" : "./";
        sprintf(long_ref, "%sfull-%04d.m4s?sig=a%%2Fb", path, i);
        sprintf(short_ref, "https://packed.example.test/q/short-%04d.m4s", i);
        used += sprintf(playlist + used, "#EXT-X-PART:DURATION=1,URI=\"%s\"\n#EXTINF:4,\n%s\n",
            long_parts ? long_ref : short_ref, long_parts ? short_ref : long_ref);
    }

    mpd_hls_packed_media_storage plan;
    const uint8_t *input = (const uint8_t *)playlist, *url = (const uint8_t *)wide_base;
    assert(measure(input, used, url, base_bytes, NULL, NULL, &plan) == 0);
    assert(plan.media.rows.segments == count && plan.media.rows.parts == count && plan.media.text_bytes < 8192);
    assert(long_parts ? (plan.segments.bytes > 0 && plan.parts.bytes == 0) :
        (plan.segments.bytes == 0 && plan.parts.bytes > 0));
    uint8_t bytes[8192];
    mpd_hls_line segment_urls[count], part_urls[count];
    mpd_hls_compact_run segment_runs[count], part_runs[count];
    mpd_hls_live_declaration declaration;
    const mpd_hls_compact_workspace workspace = {
        .media = {.bytes = bytes, .byte_capacity = plan.media.text_bytes,
            .declarations = &declaration, .declaration_capacity = 1},
        .segments = {.runs = segment_runs, .run_capacity = count, .urls = segment_urls,
            .url_capacity = plan.media.segment_urls, .capacity = count},
        .parts = {.runs = part_runs, .run_capacity = count, .urls = part_urls,
            .url_capacity = plan.media.part_urls, .capacity = count}
    };
    mpd_hls_compact_snapshot snapshot;
    assert(read(input, used, url, base_bytes, NULL, &workspace, &plan, &snapshot) == 0);
    memset(playlist, 0, (size_t)used);
    assert(snapshot.media.segment_count == count && snapshot.media.part_count == count);
    for (int32_t i = 0; i < count; ++i) {
        char expected[prefix + 128];
        int32_t expected_bytes = 0;
        if (i % 23 == 1) {
            expected_bytes = sprintf(expected, "https://other.example.test/");
        } else {
            memcpy(expected, wide_base, (size_t)directory_bytes);
            expected_bytes = directory_bytes;
        }
        expected_bytes += sprintf(expected + expected_bytes, "full-%04d.m4s?sig=a%%2Fb", i);
        uint8_t output[sizeof expected];
        assert(write(&snapshot, long_parts, i, NULL, NULL, 0) == expected_bytes);
        assert(write(&snapshot, long_parts, i, NULL, output, sizeof output) == expected_bytes);
        assert(!memcmp(expected, output, (size_t)expected_bytes));
        expected_bytes = sprintf(expected, "https://packed.example.test/q/short-%04d.m4s", i);
        assert(write(&snapshot, !long_parts, i, NULL, output, sizeof output) == expected_bytes);
        assert(!memcmp(expected, output, (size_t)expected_bytes));
    }
}

static void check_unpacked_sum_overflow(typeof(&mpd_hls_measure_packed_media_utf8) measure)
{
    enum { count = 1100, directory_bytes = 2 * 1024 * 1024 };
    char playlist[count * 32];
    int32_t used = sprintf(playlist, "#EXTM3U\n#EXT-X-TARGETDURATION:4\n");
    for (int32_t i = 0; i < count; ++i)
        used += sprintf(playlist + used, "#EXTINF:4,\n%sclip-%04d.m4s\n", i == count - 1 ? "nested/" : "", i);

    char *wide_base = malloc(directory_bytes + 64);
    assert(wide_base);
    const int32_t host = sprintf(wide_base, "https://long.example.test/");
    memset(wide_base + host, 'x', directory_bytes);
    const int32_t base_bytes = host + directory_bytes +
        sprintf(wide_base + host + directory_bytes, "/index.m3u8");
    assert((int64_t)base_bytes * count > INT32_MAX);

    mpd_hls_packed_media_storage plan;
    assert(measure((const uint8_t *)playlist, used, (const uint8_t *)wide_base, base_bytes, NULL, NULL, &plan) == 0);
    assert(plan.media.rows.segments == count && plan.media.segment_urls == count && plan.segments.bytes == 0);
    assert(plan.media.text_bytes > directory_bytes && plan.media.text_bytes < 2 * directory_bytes + count * 64);
    free(wide_base);
}

static void check_hex_widths(typeof(&mpd_hls_measure_packed_media_utf8) measure,
    typeof(&mpd_hls_read_packed_media_utf8) read, typeof(&mpd_hls_write_compact_media_row_utf8) write)
{
    enum { count = 96, max_digits = 258 };
    static const int32_t widths[] = {16, 18, 30, 32, 34, 62, 64, 66, 254, 256, 258};
    char playlist[count * (max_digits + 64)];
    char tokens[count][max_digits + 1];
    uint8_t arena[count * (max_digits + 96)];
    mpd_hls_line offsets[count];
    mpd_hls_compact_run timing[count];
    for (size_t w = 0; w < sizeof widths / sizeof *widths; ++w) {
        const int32_t width = widths[w];
        for (int32_t mode = 0; mode < 4; ++mode) {
            random_state = UINT32_C(733);
            int32_t used = sprintf(playlist, "#EXTM3U\n#EXT-X-TARGETDURATION:4\n");
            for (int32_t i = 0; i < count; ++i) {
                char *token = tokens[i];
                for (int32_t j = 0; j < width; ++j)
                    token[j] = i == 0 ? (char)('0' + j % 10) : hex_char(mode != 0);
                if (i == count / 2 && mode >= 2) {
                    token[0] = 'A';
                    token[width - 1] = mode == 2 ? 'b' : 'z';
                }
                token[width] = 0;
                used += sprintf(playlist + used, "#EXTINF:4,\nclip-%03d.m4s?auth=%s&end=123\n", i, token);
            }

            const uint8_t *input = (const uint8_t *)playlist;
            mpd_hls_packed_media_storage plan;
            assert(measure(input, used, base, sizeof base - 1, NULL, NULL, &plan) == 0);
            assert(plan.media.rows.segments == count && plan.media.text_bytes <= (int32_t)sizeof arena);
            const mpd_hls_compact_workspace workspace = {
                .media = {.bytes = arena, .byte_capacity = plan.media.text_bytes},
                .segments = {.runs = timing, .run_capacity = count, .urls = offsets,
                    .url_capacity = plan.media.segment_urls, .capacity = count}
            };
            mpd_hls_compact_snapshot snapshot;
            assert(read(input, used, base, sizeof base - 1, NULL, &workspace, &plan, &snapshot) == 0);
            memset(playlist, 0, (size_t)used);
            for (int32_t i = 0; i < count; ++i) {
                char expected[max_digits + 96];
                const int32_t length = sprintf(expected, "%sclip-%03d.m4s?auth=%s&end=123", directory, i, tokens[i]);
                uint8_t output[sizeof expected];
                assert(write(&snapshot, false, i, NULL, NULL, 0) == length);
                memset(output, 0xcc, sizeof output);
                assert(write(&snapshot, false, i, NULL, output, length - 1) == MPD_HLS_CAPACITY);
                assert(write(&snapshot, false, i, NULL, output, length) == length);
                assert(!memcmp(expected, output, (size_t)length) && output[length] == 0xcc);
            }
        }
    }
}

static void check_owned_long_urls(typeof(&mpd_hls_measure_packed_media_utf8) measure,
    typeof(&mpd_hls_read_packed_media_utf8) read, typeof(&mpd_hls_write_compact_media_row_utf8) write, bool relative)
{
    enum { uri_bytes = 1380 };
    char first[uri_bytes + 1], other[uri_bytes + 1];
    const char *origin = relative ? "clip?token=" : "HtTpS://source.test/a/../clip?token=";
    const size_t origin_length = strlen(origin);
    memcpy(first, origin, origin_length);
    memset(first + origin_length, 'a', uri_bytes - origin_length);
    first[uri_bytes] = 0;
    memcpy(other, first, sizeof other);
    if (!relative)
        other[8] = 'X';
    other[uri_bytes - 1] = 'B';
    char playlist[6 * (uri_bytes + 96) + 256];
    const int32_t length = sprintf(playlist,
        "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:100\n"
        "#EXT-X-PART-INF:PART-TARGET=1\n#EXT-X-SERVER-CONTROL:CAN-SKIP-UNTIL=24\n"
        "#EXT-X-PART:DURATION=1,URI=\"  %s  \",BYTERANGE=\"4@8\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"%s\",BYTERANGE=\"4\"\n"
        "#EXT-X-PART:DURATION=1,URI=\"%s\"\n"
        "#EXTINF:4,\n#EXT-X-BYTERANGE:4@16\n  %s  \n#EXTINF:4,\n#EXT-X-BYTERANGE:4\n%s\n"
        "#EXTINF:4,\n%s\n", first, first, other, first, first, other);

    mpd_hls_packed_media_storage plan;
    const uint8_t *input = (const uint8_t *)playlist;
    assert(measure(input, length, base, sizeof base - 1, NULL, NULL, &plan) == 0);
    mpd_hls_compact_run segment_runs[4], part_runs[4];
    mpd_hls_live_declaration declarations[4];
    mpd_hls_line segment_urls[3], part_urls[3];
    uint8_t *bytes = malloc((size_t)plan.media.text_bytes);
    uint8_t output[uri_bytes + sizeof directory];
    assert(bytes);
    const int32_t prefix_bytes = relative ? sizeof directory - 1 : 0;
    const int32_t url_bytes = uri_bytes + prefix_bytes;
    const mpd_hls_compact_workspace workspace = {
        .media = {.bytes = bytes, .byte_capacity = plan.media.text_bytes,
            .declarations = declarations, .declaration_capacity = 4},
        .segments = {.runs = segment_runs, .run_capacity = 4, .capacity = 3,
            .urls = segment_urls, .url_capacity = plan.media.segment_urls},
        .parts = {.runs = part_runs, .run_capacity = 4, .capacity = 3,
            .urls = part_urls, .url_capacity = plan.media.part_urls}
    };
    mpd_hls_compact_snapshot snapshot;
    assert(read(input, length, base, sizeof base - 1, NULL, &workspace, &plan, &snapshot) == 0);
    memset(playlist, 0, (size_t)length);
    for (int32_t part = 0; part < 2; ++part) {
        for (int32_t i = 0; i < 3; ++i) {
            mpd_hls_live_segment row;
            assert(write(&snapshot, part != 0, i, NULL, NULL, 0) == url_bytes);
            assert(write(&snapshot, part != 0, i, &row, output, url_bytes - 1) == MPD_HLS_CAPACITY);
            assert(write(&snapshot, part != 0, i, &row, output, url_bytes) == url_bytes);
            assert(!memcmp(directory, output, (size_t)prefix_bytes));
            assert(!memcmp(i == 2 ? other : first, output + prefix_bytes, uri_bytes));
            if (i < 2) {
                const int64_t start = (part ? 8 : 16) + 4 * i;
                assert(row.range.start == start && row.range.end == start + 4);
            }
        }
    }

    static const uint8_t alternate_base[] = "https://alt.example.test/a/b/index.m3u8";
    for (int32_t different_base = 0; different_base < (relative ? 2 : 1); ++different_base) {
        const uint8_t *next_base = different_base ? alternate_base : base;
        const int32_t base_length = different_base ? sizeof alternate_base - 1 : sizeof base - 1;
        char delta[uri_bytes + 256];
        const int32_t delta_bytes = sprintf(delta, "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n"
            "#EXT-X-MEDIA-SEQUENCE:101\n#EXT-X-SKIP:SKIPPED-SEGMENTS=1\n#EXTINF:4,\n#EXT-X-BYTERANGE:4\n%s\n", first);
        mpd_hls_packed_media_storage delta_plan;
        const uint8_t *new_input = (const uint8_t *)delta;
        assert(measure(new_input, delta_bytes, next_base, base_length, &snapshot, NULL, &delta_plan) == 0);
        uint8_t *next_bytes = malloc((size_t)delta_plan.media.text_bytes);
        assert(next_bytes);
        mpd_hls_compact_run next_runs[4];
        mpd_hls_live_declaration next_declarations[4];
        mpd_hls_compact_span history[4];
        mpd_hls_line next_urls[2];
        const mpd_hls_compact_workspace next = {
            .media = {.bytes = next_bytes, .byte_capacity = delta_plan.media.text_bytes,
                .declarations = next_declarations, .declaration_capacity = 4},
            .segments = {.runs = next_runs, .run_capacity = 4, .capacity = 1,
                .urls = next_urls, .url_capacity = delta_plan.media.segment_urls},
            .history = history, .history_capacity = 4
        };
        mpd_hls_compact_snapshot updated;
        assert(read(new_input, delta_bytes, next_base, base_length, &snapshot, &next, &delta_plan, &updated) == 0);
        memset(delta, 0, (size_t)delta_bytes);
        assert(updated.history_segments == 1 && updated.media.segment_count == 2);
        for (int32_t i = 0; i < 2; ++i) {
            mpd_hls_live_segment row;
            assert(write(&updated, false, i, &row, output, url_bytes) == url_bytes);
            if (i == 1 && different_base) {
                assert(!memcmp(alternate_base, output, (size_t)prefix_bytes));
                assert((row.flags & MPD_HLS_LIVE_HAS_RANGE) == 0);
            } else {
                assert(!memcmp(directory, output, (size_t)prefix_bytes));
                assert((row.flags & MPD_HLS_LIVE_HAS_RANGE) && row.range.start == 20 + i * 4 && row.range.end == 24 + i * 4);
            }
            assert(!memcmp(first, output + prefix_bytes, uri_bytes));
        }
        free(next_bytes);
    }
    free(bytes);
}

enum { signed_url_capacity = 640 };

typedef struct {
    char (*urls)[signed_url_capacity];
    int32_t next;
    bool relative, parts;
} signed_visit;

static int32_t signed_expected(char *output, const char *url, bool relative)
{
    const char *tail = url[0] == '.' ? url + 2 : url;
    return sprintf(output, "%s%s", relative ? directory : "", tail);
}

static bool visit_signed_url(void *context, int32_t ordinal, const mpd_hls_live_segment *row, const uint8_t *url,
    int32_t length)
{
    signed_visit *state = context;
    char expected[signed_url_capacity];
    assert(ordinal == state->next++);
    const int32_t expected_length = signed_expected(expected, state->urls[ordinal], state->relative);
    assert(row && row->duration == (state->parts ? 1 : 4));
    assert(url && length == expected_length && memcmp(url, expected, (size_t)length) == 0);
    return true;
}

static int32_t check_signed_affixes(typeof(&mpd_hls_measure_packed_media_utf8) measure,
    typeof(&mpd_hls_read_packed_media_utf8) read, typeof(&mpd_hls_write_compact_media_row_utf8) write,
    typeof(&mpd_hls_visit_compact_media_rows_utf8) visit,
    bool relative, int32_t mode)
{
    enum { count = 130, padding = 70000, width = 128, url_capacity = signed_url_capacity };
    const bool variable = mode >= 6;
    const bool wide_split = mode == 7;
    char directory_path[402];
    memset(directory_path, 'x', sizeof directory_path - 2);
    directory_path[sizeof directory_path - 2] = '/';
    directory_path[sizeof directory_path - 1] = 0;
    char *playlist = malloc(count * (2 * url_capacity + 96) + padding + 128);
    assert(playlist);
    char urls[count][url_capacity];
    char *at = playlist + sprintf(playlist, "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-PART-INF:PART-TARGET=1\n");
    for (int32_t i = 0; i < count; ++i) {
        if (i == 16) {
            *at++ = '#';
            memset(at, 'x', padding);
            at += padding;
            *at++ = '\n';
        }
        const bool repeat = mode < 8 && i == 64;
        if (repeat) {
            strcpy(urls[i], urls[i - 1]);
        } else {
            static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
            char token[width + 1];
            // An early row still has the first token width, but its shared
            // literal is too far into the path for a one-byte split offset.
            const bool long_path = wide_split && i == 1;
            // Break the period only near the end. The same token suffix remains valid.
            const int32_t extra = mode == 9 && i == count - 2 ? 4 : 0;
            const int32_t token_width = variable ? 84 + (long_path ? 0 : 4 * (i % 12)) + extra : width;
            for (int32_t j = 0; j < token_width; ++j)
                token[j] = mode >= 4 ? alphabet[(j * 33 + i * 19) & 63]
                    : i == 0 ? (char)('0' + j % 10) : hex_char(mode == 1);
            if (i == count / 2 && mode >= 2 && mode != 4 && !variable)
                token[width / 2] = mode == 2 ? 'B' : mode == 3 ? 'z' : '+';
            token[token_width] = 0;
            const char *name = mode == 10 && i == count - 2 ? "q" : i % 3 == 1 ? "long" : "a";
            const char *nested = long_path ? directory_path : "";
            const char *token_tail = variable ? "" : "-a";
            // Vary the leading digit across cycles so no ordinal digit becomes a shared literal.
            const int32_t ordinal = mode == 11 ? 10000 + (i / 12 % 2) * 80000 + i : i;
            if (relative)
                sprintf(urls[i], "%s%s%s-%05d.m4s?signature=%s%s&expires=18446744073709551615#video",
                    i % 2 ? "./" : "", nested, name, ordinal, token, token_tail);
            else
                sprintf(urls[i], "https://%s.example.test/%s%s-%05d.m4s?signature=%s%s&expires=18446744073709551615#video",
                    name, nested, i % 2 ? "part" : "full", i, token, token_tail);
        }
        at += sprintf(at, "#EXT-X-PART:DURATION=1,URI=\"%s\"\n#EXTINF:4,\n#EXT-X-BYTERANGE:%s\n%s\n",
            urls[i], repeat ? "4" : "4@16", urls[i]);
    }

    const uint8_t *input = (const uint8_t *)playlist;
    const int32_t length = (int32_t)(at - playlist);
    mpd_hls_packed_media_storage plan;
    assert(measure(input, length, base, sizeof base - 1, NULL, NULL, &plan) == 0);
    if (mode < 2 || mode == 4) {
        assert(plan.segments.bytes > 0 && plan.parts.bytes > 0);
        assert(plan.media.text_bytes < count * 250);
    }
    if (variable && !wide_split) {
        // The fixed-width token alone takes over 16 KiB per absolute lane
        // and over 13 KiB per relative lane without the shared inner literal.
        const int32_t bound = (relative ? 13 : 16) * 1024;
        assert(plan.segments.bytes > 0 && plan.segments.bytes < bound);
        assert(plan.parts.bytes > 0 && plan.parts.bytes < bound);
    }
    uint8_t *arena = malloc((size_t)plan.media.text_bytes);
    uint8_t output[url_capacity];
    mpd_hls_line segment_urls[count], part_urls[count];
    mpd_hls_compact_run segments[count], parts[count];
    mpd_hls_live_declaration declaration;
    assert(arena);
    mpd_hls_compact_workspace workspace = {
        .media = {.bytes = arena, .byte_capacity = plan.media.text_bytes,
            .declarations = &declaration, .declaration_capacity = 1},
        .segments = {.runs = segments, .run_capacity = count, .capacity = count,
            .urls = segment_urls, .url_capacity = plan.media.segment_urls},
        .parts = {.runs = parts, .run_capacity = count, .capacity = count,
            .urls = part_urls, .url_capacity = plan.media.part_urls}
    };
    mpd_hls_compact_snapshot snapshot;
    uint8_t mutable_base[sizeof base];
    memcpy(mutable_base, base, sizeof base);
    if (variable) {
        --workspace.media.byte_capacity;
        assert(read(input, length, mutable_base, sizeof mutable_base - 1, NULL, &workspace, &plan,
            &snapshot) == MPD_HLS_CAPACITY);
        ++workspace.media.byte_capacity;
    }
    assert(read(input, length, mutable_base, sizeof mutable_base - 1, NULL, &workspace, &plan, &snapshot) == 0);
    memset(mutable_base, 0, sizeof mutable_base);
    test_clear_bytes(playlist, (size_t)length);
    free(playlist);
    for (int32_t i = 0; i < count; ++i) {
        char expected[url_capacity + sizeof directory];
        const int32_t url_bytes = signed_expected(expected, urls[i], relative);
        mpd_hls_live_segment row;
        assert(url_bytes < (int32_t)sizeof output);
        assert(write(&snapshot, true, i, NULL, output, url_bytes) == url_bytes);
        assert(!memcmp(expected, output, (size_t)url_bytes));
        memset(output, 0xcc, sizeof output);
        assert(write(&snapshot, false, i, &row, output, url_bytes - 1) == MPD_HLS_CAPACITY);
        assert(output[0] == 0xcc);
        assert(write(&snapshot, false, i, &row, output, url_bytes) == url_bytes);
        assert(output[url_bytes] == 0xcc);
        assert(!memcmp(expected, output, (size_t)url_bytes));
        const int32_t start = mode < 8 && i == 64 ? 20 : 16;
        assert(row.range.start == start && row.range.end == start + 4);
    }
    if (variable) {
        enum { first = count - 8, skip = 7 };
        for (int part = 0; part < 2; ++part) {
            signed_visit state = {.urls = urls, .next = first, .relative = relative, .parts = part != 0};
            const int32_t size = write(&snapshot, state.parts, first, NULL, NULL, 0);
            assert(visit(&snapshot, state.parts, first, skip, output, size - 1, true, visit_signed_url,
                &state) == MPD_HLS_CAPACITY && state.next == first);
            assert(visit(&snapshot, state.parts, first, skip, output, sizeof output, true, visit_signed_url,
                &state) == skip && state.next == first + skip);
        }

        uint8_t delta[256];
        const int32_t delta_bytes = sprintf((char *)delta, "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n"
            "#EXT-X-MEDIA-SEQUENCE:%d\n#EXT-X-SKIP:SKIPPED-SEGMENTS=%d\n#EXTINF:4,\n./next.m4s\n", first, skip);
        mpd_hls_packed_media_storage updated_plan;
        assert(measure(delta, delta_bytes, base, sizeof base - 1, &snapshot, NULL, &updated_plan) == 0);
        uint8_t updated_arena[256];
        mpd_hls_compact_run updated_runs[2];
        mpd_hls_live_declaration updated_declaration;
        mpd_hls_compact_span history[2];
        const mpd_hls_compact_workspace updated_workspace = {
            .media = {.bytes = updated_arena, .byte_capacity = sizeof updated_arena,
                .declarations = &updated_declaration, .declaration_capacity = 1},
            .segments = {.runs = updated_runs, .run_capacity = 2, .capacity = 1},
            .history = history, .history_capacity = 2
        };
        mpd_hls_compact_snapshot updated;
        assert(read(delta, delta_bytes, base, sizeof base - 1, &snapshot, &updated_workspace, &updated_plan,
            &updated) == 0);
        assert(updated.history_segments == skip && updated.media.segment_count == skip + 1);
        for (int32_t i = 0; i < skip; ++i) {
            char expected[url_capacity];
            const int32_t size = signed_expected(expected, urls[first + i], relative);
            assert(write(&updated, false, i, NULL, output, size) == size);
            assert(memcmp(expected, output, (size_t)size) == 0);
        }
    }
    free(arena);
    if (mode >= 8)
        assert(plan.segments.bytes == plan.parts.bytes);
    return plan.segments.bytes;
}

static void check_wide_affixes(typeof(&mpd_hls_measure_packed_media_utf8) measure,
    typeof(&mpd_hls_read_packed_media_utf8) read, typeof(&mpd_hls_write_compact_media_row_utf8) write)
{
    enum { count = 64, tail_bytes = 1110, capacity = 1280 };
    char tail[tail_bytes + 1];
    memset(tail, 'q', tail_bytes);
    tail[tail_bytes] = 0;
    uint8_t *source = malloc((size_t)count * capacity + 64);
    assert(source);
    int32_t used = sprintf((char *)source, "#EXTM3U\n#EXT-X-TARGETDURATION:4\n");
    for (int32_t i = 0; i < count; ++i)
        used += sprintf((char *)source + used, "#EXTINF:4,\nclip-%03d.m4s?state=%s\n", i, tail);

    mpd_hls_packed_media_storage plan;
    assert(measure(source, used, base, sizeof base - 1, NULL, NULL, &plan) == 0);
    assert(plan.segments.bytes > 0 && plan.media.text_bytes < 4 * 1024);
    assert(plan.media.segment_runs == 1 && plan.media.segment_urls == 0);
    uint8_t *arena = malloc((size_t)plan.media.text_bytes);
    assert(arena);
    mpd_hls_compact_run run;
    const mpd_hls_compact_workspace workspace = {
        .media = {.bytes = arena, .byte_capacity = plan.media.text_bytes},
        .segments = {.runs = &run, .run_capacity = 1, .capacity = count}
    };
    mpd_hls_compact_snapshot snapshot;
    assert(read(source, used, base, sizeof base - 1, NULL, &workspace, &plan, &snapshot) == 0);
    memset(source, 0, (size_t)used);
    free(source);

    for (int32_t i = 0; i < count; ++i) {
        char expected[capacity];
        uint8_t output[capacity];
        const int32_t length = sprintf(expected, "%sclip-%03d.m4s?state=%s", directory, i, tail);
        assert(write(&snapshot, false, i, NULL, NULL, 0) == length);
        assert(write(&snapshot, false, i, NULL, output, length - 1) == MPD_HLS_CAPACITY);
        assert(write(&snapshot, false, i, NULL, output, length) == length);
        assert(memcmp(expected, output, (size_t)length) == 0);
    }
    free(arena);
}

int test_main(int argc, test_path_char **argv)
{
    const test_library library = argc == 2 ? test_library_open(argv[1]) : NULL;
    assert(library);
    typeof(&mpd_hls_measure_packed_media_utf8) measure =
        (typeof(measure))test_library_symbol(library, "mpd_hls_measure_packed_media_utf8");
    typeof(&mpd_hls_read_packed_media_utf8) read =
        (typeof(read))test_library_symbol(library, "mpd_hls_read_packed_media_utf8");
    typeof(&mpd_hls_write_compact_media_row_utf8) write =
        (typeof(write))test_library_symbol(library, "mpd_hls_write_compact_media_row_utf8");
    typeof(&mpd_hls_visit_compact_media_rows_utf8) visit =
        (typeof(visit))test_library_symbol(library, "mpd_hls_visit_compact_media_rows_utf8");
    assert(measure && read && write && visit);
    check_mixed_long_urls(measure, read, write, false);
    check_mixed_long_urls(measure, read, write, true);
    check_wide_affixes(measure, read, write);
    check_unpacked_sum_overflow(measure);
    check_hex_widths(measure, read, write);
    check_owned_long_urls(measure, read, write, false);
    check_owned_long_urls(measure, read, write, true);
    for (int32_t mode = 0; mode <= 7; ++mode) {
        check_signed_affixes(measure, read, write, visit, false, mode);
        check_signed_affixes(measure, read, write, visit, true, mode);
    }

    for (int32_t relative = 0; relative < 2; ++relative) {
        const int32_t cycle = check_signed_affixes(measure, read, write, visit, relative != 0, 8);
        const int32_t mismatch = check_signed_affixes(measure, read, write, visit, relative != 0, 9);
        const int32_t late_literal = check_signed_affixes(measure, read, write, visit, relative != 0, 10);
        // A size change discards the cycle. An equal-size literal change
        // keeps the cycle and leaves the changed bytes in the owned packet.
        assert(mismatch - cycle > (130 - 12) * 4 + 4);
        assert(cycle < late_literal && late_literal < mismatch);
    }

    check_signed_affixes(measure, read, write, visit, true, 11);

    uint8_t *playlist = malloc((size_t)rows * 128);
    assert(playlist);
    for (int32_t mode = 0; mode < 3; ++mode) {
        random_state = 733;
        int32_t used = sprintf((char *)playlist, "#EXTM3U\n#EXT-X-TARGETDURATION:4\n");
        for (int32_t i = 0; i < rows; ++i) {
            char name[96];
            setup_repeat(name, i, mode);
            if (mode == 0)
                used += sprintf((char *)playlist + used, "#EXT-X-BYTERANGE:4@100\n");
            used += sprintf((char *)playlist + used, "#EXTINF:4,\n./%s\n", name);
        }
        mpd_hls_packed_media_storage plan;
        assert(measure(playlist, used, base, sizeof base - 1, NULL, NULL, &plan) == 0);
        const int32_t bound = mode == 0 ? 512 : mode == 1 ? 66 * 1024 : 200 * 1024;
        assert(plan.media.rows.segments == rows && plan.media.segment_urls == 0 && plan.media.text_bytes < bound);
        uint8_t *arena = malloc((size_t)plan.media.text_bytes);
        assert(arena);
        mpd_hls_compact_run runs[3];
        mpd_hls_compact_workspace workspace = {
            .media = {.bytes = arena, .byte_capacity = plan.media.text_bytes},
            .segments = {.runs = runs, .run_capacity = 3, .capacity = rows}
        };
        mpd_hls_compact_snapshot snapshot;
        --workspace.media.byte_capacity;
        assert(read(playlist, used, base, sizeof base - 1, NULL, &workspace, &plan, &snapshot) == MPD_HLS_CAPACITY);
        ++workspace.media.byte_capacity;
        assert(read(playlist, used, base, sizeof base - 1, NULL, &workspace, &plan, &snapshot) == 0);
        memset(playlist, 0, (size_t)used);
        random_state = 733;
        for (int32_t i = 0; i < rows; ++i) {
            char expected[128] = {0};
            int32_t prefix = sprintf(expected, "%s", directory);
            setup_repeat(expected + prefix, i, mode);
            int32_t size = (int32_t)strlen(expected);
            mpd_hls_live_segment row;
            uint8_t url[128];
            assert(write(&snapshot, false, i, &row, NULL, 0) == size);
            memset(url, 0xcc, sizeof url);
            assert(write(&snapshot, false, i, &row, url, size - 1) == MPD_HLS_CAPACITY && url[0] == 0xcc);
            assert(write(&snapshot, false, i, &row, url, size) == size);
            assert(row.sequence == i && row.duration == 4 && row.url.bytes == url && row.url.length == size);
            assert(!memcmp(expected, url, (size_t)size) && url[size] == 0xcc);
        }

        uint8_t delta[256];
        int32_t delta_bytes = sprintf((char *)delta, "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n"
            "#EXT-X-MEDIA-SEQUENCE:4088\n#EXT-X-SKIP:SKIPPED-SEGMENTS=7\n");
        char tail[96] = "tail.m4s";
        if (mode == 0) {
            setup_repeat(tail, prefix_rows - 1, mode);
            delta_bytes += sprintf((char *)delta + delta_bytes, "#EXT-X-BYTERANGE:6\n");
        }
        delta_bytes += sprintf((char *)delta + delta_bytes, "#EXTINF:4,\n./%s\n", tail);
        mpd_hls_packed_media_storage delta_plan;
        assert(measure(delta, delta_bytes, base, sizeof base - 1, &snapshot, NULL, &delta_plan) == 0);
        assert(delta_plan.media.rows.segments == 1);
        mpd_hls_compact_run delta_runs[2];
        mpd_hls_compact_span history[1];
        uint8_t delta_arena[256];
        mpd_hls_compact_workspace delta_work = {
            .media = {.bytes = delta_arena, .byte_capacity = sizeof delta_arena},
            .segments = {.runs = delta_runs, .run_capacity = 2, .capacity = 1},
            .history = history, .history_capacity = 1
        };
        mpd_hls_compact_snapshot merged;
        assert(read(delta, delta_bytes, base, sizeof base - 1, &snapshot, &delta_work, &delta_plan, &merged) == 0);
        memset(delta, 0, (size_t)delta_bytes);
        assert(merged.media.segment_count == final_rows && merged.history_segments == prefix_rows - 4088);
        for (int32_t i = 0; i < final_rows - 1; ++i) {
            uint8_t from_delta[128], from_previous[128];
            int32_t length = write(&snapshot, false, 4088 + i, NULL, from_previous, sizeof from_previous);
            assert(length > 0 && write(&merged, false, i, NULL, from_delta, sizeof from_delta) == length);
            assert(!memcmp(from_delta, from_previous, (size_t)length));
        }
        mpd_hls_live_segment new_row;
        uint8_t new_url[128];
        assert(write(&merged, false, final_rows - 1, &new_row, new_url, sizeof new_url) > 0);
        if (mode == 0)
            assert((new_row.flags & MPD_HLS_LIVE_HAS_RANGE) && new_row.range.start == 104 && new_row.range.end == 110);
        free(arena);
    }
    free(playlist);
    test_library_close(library);
    puts("packed HLS URL and retained delta parity passed");
    return 0;
}
