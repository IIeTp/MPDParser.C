#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native-test-platform.h"

#include "mpd-hls-compact.h"

typedef struct {
    typeof(&mpd_hls_measure_media_storage_utf8) measure;
    typeof(&mpd_hls_measure_packed_media_utf8) measure_packed;
    typeof(&mpd_hls_read_compact_media_utf8) read;
    typeof(&mpd_hls_read_packed_media_utf8) read_packed;
    typeof(&mpd_hls_write_compact_media_row_utf8) row;
} media_api;

typedef enum {
    constant, periodic, palette, many_unique, wide_unique, separate_runs, ascending, descending, outlier,
    decimal_shuffle, shuffle_outlier, decimal_limit, decimal_overflow
} duration_pattern;

static const char *const recurring[] = {
    "0.1", "1.0000000000000000", "1.0000000000000002", "0.333333333333333",
    "6.003", "0.2", "2.71828182845904"
};

static const uint8_t base[] = "https://cdn.test/live/media.m3u8";
enum { first_sequence = 2000, skip_parts = 13 };

typedef struct {
    char *text;
    int32_t bytes;
    mpd_hls_packed_media_storage plan;
    mpd_hls_compact_workspace workspace;
    mpd_hls_compact_snapshot view;
} test_playlist;

static uint64_t double_bits(double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static const char *duration_at(duration_pattern pattern, int32_t index, char digits[32])
{
    if (pattern == constant)
        return recurring[0];
    if (pattern == periodic)
        return recurring[(uint32_t)index % (sizeof recurring / sizeof *recurring)];
    uint32_t permuted = (uint32_t)index + 1;
    permuted ^= permuted << 13;
    permuted ^= permuted >> 17;
    permuted ^= permuted << 5;
    if (pattern == palette)
        return recurring[(permuted >> 3) % (sizeof recurring / sizeof *recurring)];
    if (pattern == wide_unique && index == 2047)
        return "0.00001";
    if (pattern == ascending || pattern == descending || pattern == outlier) {
        const int32_t fraction = pattern == outlier && index == 129 ? 10001 : pattern == descending ? 9000 - index : index;
        snprintf(digits, 32, "2.%05" PRId32, fraction);
        return digits;
    }
    if (pattern == decimal_shuffle || pattern == shuffle_outlier) {
        if (pattern == shuffle_outlier && index == 2048)
            return "0.00001";
        const uint32_t fraction = (__builtin_bitreverse32((uint32_t)index) >> 20) ^ UINT32_C(0x505);
        snprintf(digits, 32, "2.%05" PRIu32 "%s", fraction, index > 32 && index % 29 == 0 ? "00" : "");
        return digits;
    }
    if (pattern == decimal_limit || pattern == decimal_overflow) {
        const uint32_t fraction = pattern == decimal_overflow && index == 2048 ? 65536u
            : index & 1 ? 65535u - (uint32_t)index / 2 : (uint32_t)index / 2;
        snprintf(digits, 32, "2.%05" PRIu32, fraction);
        return digits;
    }
    // Multiplication by an odd number permutes the low 16 bits. Distinct test
    // rows therefore have different decimal values, even after binary rounding.
    const uint32_t fraction = ((uint32_t)index * 513 + 47) & UINT16_MAX;
    snprintf(digits, 32, "3.%05" PRIu32, fraction);
    return digits;
}

static void *allocate(int32_t count, size_t width)
{
    if (!count)
        return NULL;
    void *result = count > 0 && (size_t)count <= SIZE_MAX / width ? calloc((size_t)count, width) : NULL;
    if (!result) {
        fputs("HLS duration test allocation failed.\n", stderr);
        exit(EXIT_FAILURE);
    }
    return result;
}

static void free_playlist(test_playlist *list)
{
    free(list->text);
    free(list->workspace.media.bytes);
    free(list->workspace.segments.urls);
    free(list->workspace.segments.runs);
    free(list->workspace.parts.urls);
    free(list->workspace.parts.runs);
    free(list->workspace.history);
}

static bool part_present(bool parts, int32_t index)
{
    return parts && index % skip_parts == 3;
}

static bool make_playlist(test_playlist *list, duration_pattern pattern,
    int32_t first, int32_t skip, int32_t fresh, bool parts)
{
    const int32_t capacity = 192 * fresh + 256;
    list->text = allocate(capacity, 1);
    int32_t size = snprintf(list->text, (size_t)capacity, "#EXTM3U\n#EXT-X-VERSION:9\n"
        "#EXT-X-TARGETDURATION:7\n#EXT-X-MEDIA-SEQUENCE:%d\n", first_sequence + first);
    if (size < 0 || size >= capacity)
        return false;
    if (skip) {
        const int32_t written = snprintf(list->text + size, (size_t)(capacity - size),
            "#EXT-X-SKIP:SKIPPED-SEGMENTS=%d\n", skip);
        if (written < 0 || written >= capacity - size)
            return false;
        size += written;
    }
    for (int32_t i = first + skip; i < first + skip + fresh; ++i) {
        const char *part = "";
        char part_lines[128];
        if (part_present(parts, i)) {
            char first_part[32], second_part[32];
            const char *first_duration = pattern == decimal_shuffle ? duration_at(pattern, 2 * i, first_part) : "0.1";
            const char *second_duration = pattern == decimal_shuffle ? duration_at(pattern, 2 * i + 1, second_part) : "0.2";
            const int32_t written = snprintf(part_lines, sizeof part_lines,
                "#EXT-X-PART:DURATION=%s,URI=\"part.m4s\"\n#EXT-X-PART:DURATION=%s,URI=\"part.m4s\"\n",
                first_duration, second_duration);
            if (written < 0 || written >= (int32_t)sizeof part_lines)
                return false;
            part = part_lines;
        }
        const char *discontinuity = pattern == separate_runs ? "#EXT-X-DISCONTINUITY\n" : "";
        char digits[32];
        const char *duration = duration_at(pattern, i, digits);
        const int32_t written = snprintf(list->text + size, (size_t)(capacity - size),
            "%s%s#EXTINF:%s,\nchunk.m4s\n", discontinuity, part, duration);
        if (written < 0 || written >= capacity - size)
            return false;
        size += written;
    }
    list->bytes = size;
    return true;
}

static int32_t read_playlist(const media_api *api, const test_playlist *list,
    const mpd_hls_compact_snapshot *previous, bool packed, mpd_hls_compact_snapshot *view)
{
    const uint8_t *input = (const uint8_t *)list->text;
    return packed
        ? api->read_packed(input, list->bytes, base, sizeof base - 1, previous, &list->workspace, &list->plan, view)
        : api->read(input, list->bytes, base, sizeof base - 1, previous, &list->workspace, view);
}

static bool open_playlist(const media_api *api, test_playlist *list, const mpd_hls_compact_snapshot *previous, bool packed)
{
    const uint8_t *input = (const uint8_t *)list->text;
    mpd_hls_media_storage *size = &list->plan.media;
    const int32_t measured = packed
        ? api->measure_packed(input, list->bytes, base, sizeof base - 1, previous, NULL, &list->plan)
        : api->measure(input, list->bytes, base, sizeof base - 1, size);
    if (measured != 0 || size->rows.maps || size->rows.keys || size->rows.declarations) {
        fprintf(stderr, "HLS duration sizing (%s): %d.\n", packed ? "packed" : "compact", measured);
        return false;
    }
    list->workspace = (mpd_hls_compact_workspace){
        .media = {.bytes = allocate(size->text_bytes, 1), .byte_capacity = size->text_bytes},
        .segments = {
            .capacity = size->rows.segments, .run_capacity = size->segment_runs, .url_capacity = size->segment_urls,
            .urls = allocate(size->segment_urls, sizeof(mpd_hls_line)),
            .runs = allocate(size->segment_runs, sizeof(mpd_hls_compact_run))
        },
        .parts = {
            .capacity = size->rows.parts, .run_capacity = size->part_runs, .url_capacity = size->part_urls,
            .urls = allocate(size->part_urls, sizeof(mpd_hls_line)),
            .runs = allocate(size->part_runs, sizeof(mpd_hls_compact_run))
        },
        .history = allocate(size->history_spans, sizeof(mpd_hls_compact_span)), .history_capacity = size->history_spans,
        .storage = packed ? NULL : size
    };
    const int32_t status = read_playlist(api, list, previous, packed, &list->view);
    if (status != 0)
        fprintf(stderr, "HLS duration reading (%s): %d.\n", packed ? "packed" : "compact", status);
    return status == 0;
}

static bool read_plain_duration(const media_api *api, const char *duration, double *value)
{
    uint8_t input[128], bytes[64];
    const int32_t length = snprintf((char *)input, sizeof input,
        "#EXTM3U\n#EXT-X-TARGETDURATION:7\n#EXTINF:%s,\nchunk.m4s\n", duration);
    if (length <= 0 || length >= (int32_t)sizeof input)
        return false;
    mpd_hls_compact_run run;
    const mpd_hls_compact_workspace workspace = {
        .media = {.bytes = bytes, .byte_capacity = sizeof bytes},
        .segments = {.runs = &run, .capacity = 1, .run_capacity = 1}
    };
    mpd_hls_compact_snapshot view;
    mpd_hls_live_segment row;
    if (api->read(input, length, base, sizeof base - 1, NULL, &workspace, &view) != 0 ||
        api->row(&view, false, 0, &row, NULL, 0) <= 0)
        return false;
    *value = row.duration;
    return true;
}

static bool check_duration_boundaries(const media_api *api)
{
    static const struct { const char *text; double expected; } cases[] = {
        {"4", 4},
        {"4,title,with,commas", 4},
        {"0.0", 0},
        {"1.25,part", 1.25},
        {"0.125", 0.125},
        {"0.125,x", 0.125},
        {"0.125 ,x", 0.125},
        {"2.0001", 2.0001},
        {"3.00123", 3.00123},
        {"5.666667,,", 5.666667},
        {"9.1234567", 9.1234567},
        {"9.12345678", 9.12345678},
        {"10.250,title", 10.25},
        {" .5 ,title", 0.5},
        {"12.", 12},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        double actual;
        if (!read_plain_duration(api, cases[i].text, &actual) ||
            double_bits(actual) != double_bits(cases[i].expected)) {
            fprintf(stderr, "HLS duration boundary differs for '%s'.\n", cases[i].text);
            return false;
        }
    }
    // Wide inputs use the original sequence of binary64 roundings for each digit.
    for (unsigned zeros = 0; zeros <= 3; ++zeros) {
        for (unsigned seed = 0; seed < 10; ++seed) {
            char text[64];
            memset(text, '0', zeros);
            text[zeros] = '1';
            text[zeros + 1] = '.';
            double expected = 1, scale = 1;
            for (unsigned width = 1; width <= 48; ++width) {
                const unsigned digit = (seed + width * 7) % 10;
                text[zeros + 1 + width] = (char)('0' + digit);
                text[zeros + 2 + width] = '\0';
                scale *= 0.1;
                expected += digit * scale;
                if (zeros + 2 + width <= 16)
                    continue;
                double actual;
                if (!read_plain_duration(api, text, &actual) || double_bits(actual) != double_bits(expected)) {
                    fprintf(stderr, "Wide HLS duration differs for '%s'.\n", text);
                    return false;
                }
            }
        }
    }
    return true;
}

static bool check_rows(const media_api *api, const mpd_hls_compact_snapshot *view,
    duration_pattern pattern, int32_t first, int32_t count, bool parts)
{
    static const char segment_url[] = "https://cdn.test/live/chunk.m4s";
    static const char part_url[] = "https://cdn.test/live/part.m4s";
    if (view->media.segment_count != count || view->media.media_sequence != first_sequence + first)
        return false;
    int32_t part_ordinal = 0;
    double total = 0.0;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t index = first + i, sequence = first_sequence + index;
        char digits[32];
        uint8_t url[64];
        mpd_hls_live_segment row;
        double expected;
        if (!read_plain_duration(api, duration_at(pattern, index, digits), &expected))
            return false;
        total += expected;
        if (api->row(view, false, i, &row, url, sizeof url) != (int32_t)sizeof segment_url - 1 ||
            memcmp(url, segment_url, sizeof segment_url - 1) != 0 ||
            row.sequence != sequence || row.part_index != -1 || !(row.flags & MPD_HLS_LIVE_DURATION_VALID) ||
            double_bits(row.duration) != double_bits(expected)) {
            fprintf(stderr, "HLS duration mismatch at sequence %d.\n", sequence);
            return false;
        }
        if (!part_present(parts, index))
            continue;
        for (int32_t p = 0; p < 2; ++p) {
            double expected_part = p ? 0.2 : 0.1;
            if (pattern == decimal_shuffle &&
                !read_plain_duration(api, duration_at(pattern, 2 * index + p, digits), &expected_part))
                return false;
            if (api->row(view, true, part_ordinal++, &row, url, sizeof url) != (int32_t)sizeof part_url - 1 ||
                memcmp(url, part_url, sizeof part_url - 1) != 0 || row.sequence != sequence || row.part_index != p ||
                !(row.flags & MPD_HLS_LIVE_SUPERSEDED) || double_bits(row.duration) != double_bits(expected_part))
                return false;
        }
    }
    return part_ordinal == view->media.part_count && double_bits(total) == double_bits(view->media.duration);
}

static bool check_storage(const test_playlist *list, duration_pattern pattern, int32_t rows)
{
    const mpd_hls_media_storage *size = &list->plan.media;
    const int32_t bytes = size->segment_durations.bytes;
    const bool encoded = pattern != constant && pattern != separate_runs;
    const int32_t expected_runs = pattern == separate_runs ? rows : 1;
    if (size->segment_runs != expected_runs || list->view.segments.run_count != expected_runs ||
        (encoded ? bytes <= 0 : bytes != 0) || size->text_bytes < list->view.media.bytes_used ||
        (pattern == periodic && bytes >= rows / 2) ||
        (pattern == palette && bytes >= rows * 2) ||
        (pattern == many_unique && bytes != rows * 2 + 13) ||
        ((pattern == ascending || pattern == descending) && bytes != 13 + 24 * ((rows + 127) / 128)) ||
        (pattern == outlier && bytes != rows * 2 + 13) ||
        (pattern == decimal_shuffle && bytes != rows * 2 + 13) ||
        (pattern == decimal_limit && bytes != rows * 2 + 13) ||
        (pattern == decimal_overflow && bytes != rows * 7 + 7) ||
        (pattern == shuffle_outlier && bytes != rows * 8 + 5) ||
        (pattern == wide_unique && bytes < rows * (int32_t)sizeof(double))) {
        fprintf(stderr, "HLS duration storage pattern %d: %d bytes, %d runs (measured %d).\n",
            pattern, bytes, list->view.segments.run_count, size->segment_runs);
        return false;
    }
    return true;
}

static bool full_case(const media_api *api, duration_pattern pattern, int32_t rows, bool packed)
{
    test_playlist list = {0};
    bool ok = make_playlist(&list, pattern, 0, 0, rows, false) &&
        open_playlist(api, &list, NULL, packed) && check_storage(&list, pattern, rows) &&
        check_rows(api, &list.view, pattern, 0, rows, false);
    if (ok && (pattern == palette || pattern == many_unique || pattern == ascending || pattern == decimal_shuffle)) {
        // The text arena contains the duration codec as well as media URLs.
        // The workspace remains unusable if even one byte is missing.
        list.workspace.media.byte_capacity = list.view.media.bytes_used - 1;
        mpd_hls_compact_snapshot rejected;
        ok = read_playlist(api, &list, NULL, packed, &rejected) == MPD_HLS_CAPACITY &&
            rejected.media.segment_count == 0 && rejected.segments.count == 0;
        list.workspace.media.byte_capacity = list.plan.media.text_bytes;
    }
    if (ok && pattern == ascending) {
        char *changed = strstr(list.text, "2.00129,");
        if (changed) {
            memcpy(changed, "2.10001", sizeof "2.10001" - 1);
            mpd_hls_compact_snapshot rejected;
            ok = read_playlist(api, &list, NULL, packed, &rejected) == MPD_HLS_INVALID &&
                rejected.media.segment_count == 0 && rejected.segments.count == 0;
        } else {
            ok = false;
        }
    }
    free_playlist(&list);
    return ok;
}

static bool delta_case(const media_api *api, duration_pattern pattern, bool initial_packed)
{
    enum { seed_count = 2048, first = 1537, skip = seed_count - first, extra = 64,
        next_first = 2009, next_skip = seed_count + extra - next_first, next_extra = 37 };
    test_playlist seed = {0}, delta = {0}, next = {0};
    bool ok = make_playlist(&seed, pattern, 0, 0, seed_count, true) &&
        open_playlist(api, &seed, NULL, initial_packed) && check_storage(&seed, pattern, seed_count) &&
        seed.plan.media.part_durations.bytes > 0 && seed.view.parts.run_count * 2 == seed.view.media.part_count &&
        check_rows(api, &seed.view, pattern, 0, seed_count, true);
    if (ok && pattern == decimal_shuffle)
        ok = seed.plan.media.part_durations.bytes == 2 * seed.view.media.part_count + 13;
    if (ok) {
        memset(&seed.plan, 0, sizeof seed.plan);
        ok = make_playlist(&delta, pattern, first, skip, extra, true) &&
            open_playlist(api, &delta, &seed.view, true) &&
            check_rows(api, &delta.view, pattern, first, skip + extra, true);
    }
    if (ok) {
        memset(&delta.plan, 0, sizeof delta.plan);
        ok = make_playlist(&next, pattern, next_first, next_skip, next_extra, true) &&
            open_playlist(api, &next, &delta.view, true);
    }
    if (ok) {
        memset(&seed.view, 0, sizeof seed.view);
        memset(&delta.view, 0, sizeof delta.view);
        memset(delta.workspace.history, 0, (size_t)delta.workspace.history_capacity * sizeof(mpd_hls_compact_span));
        ok = check_rows(api, &next.view, pattern, next_first, next_skip + next_extra, true);
    }
    free_playlist(&next);
    free_playlist(&delta);
    free_playlist(&seed);
    return ok;
}

int test_main(int argc, test_path_char **argv)
{
    test_library library = argc == 2 ? test_library_open(argv[1]) : NULL;
    if (!library)
        return 2;
    const media_api api = {
        .measure = (typeof(api.measure))test_library_symbol(library, "mpd_hls_measure_media_storage_utf8"),
        .measure_packed = (typeof(api.measure_packed))test_library_symbol(library, "mpd_hls_measure_packed_media_utf8"),
        .read = (typeof(api.read))test_library_symbol(library, "mpd_hls_read_compact_media_utf8"),
        .read_packed = (typeof(api.read_packed))test_library_symbol(library, "mpd_hls_read_packed_media_utf8"),
        .row = (typeof(api.row))test_library_symbol(library, "mpd_hls_write_compact_media_row_utf8")
    };
    if (!api.measure || !api.measure_packed || !api.read || !api.read_packed || !api.row)
        return 2;
    if (!check_duration_boundaries(&api))
        return EXIT_FAILURE;
    for (int32_t packed = 0; packed <= 1; ++packed) {
        if (!full_case(&api, constant, 4096, packed != 0) ||
            !full_case(&api, periodic, 4096, packed != 0) ||
            !full_case(&api, palette, 8192, packed != 0) ||
            !full_case(&api, many_unique, 2048, packed != 0) ||
            !full_case(&api, wide_unique, 2048, packed != 0) ||
            !full_case(&api, separate_runs, 2048, packed != 0) ||
            !full_case(&api, ascending, 2049, packed != 0) ||
            !full_case(&api, descending, 2048, packed != 0) ||
            !full_case(&api, outlier, 2049, packed != 0) ||
            !full_case(&api, decimal_shuffle, 2049, packed != 0) ||
            !full_case(&api, shuffle_outlier, 2049, packed != 0) ||
            !full_case(&api, decimal_limit, 2049, packed != 0) ||
            !full_case(&api, decimal_overflow, 2049, packed != 0) ||
            !delta_case(&api, palette, packed != 0) ||
            !delta_case(&api, many_unique, packed != 0) ||
            !delta_case(&api, ascending, packed != 0) ||
            !delta_case(&api, decimal_shuffle, packed != 0))
            return EXIT_FAILURE;
    }
    test_library_close(library);
    puts("HLS exact duration compression and retained history passed.");
    return 0;
}
