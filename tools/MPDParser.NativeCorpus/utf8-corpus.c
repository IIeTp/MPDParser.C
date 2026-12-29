#if defined(__linux__)
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdckdint.h>
#include <string.h>
#include <time.h>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/resource.h>
#endif

#include "native-test-platform.h"
#if defined(_WIN32)
#include <psapi.h>
#endif
#include "mpdparser.h"
#include "mpd_hls.h"
#include "dash-template-internal.h"
#include "dash-live-cases.h"
#include "hls-live-regression.h"
#include "hls-define-regression.h"
#include "hls-prefix-regression.h"
#include "corpus-memory.h"

#if defined(MPD_CORPUS_BENCH)
#include <stdatomic.h>
static void fail(const char *reason);
static _Atomic(const char *) sample_phase;
#if defined(MPD_CORPUS_SAMPLER)
static _Atomic(const char *) history_api;
static _Atomic(uintptr_t) history_return;
#endif
static bool sample_history;
static FILE *url_trace;

static void bench_phase(const char *phase)
{
    atomic_store_explicit(&sample_phase, phase, memory_order_relaxed);
    corpus_heap.phase = phase;
}

// Preserve the complete, length-delimited result across library versions.
static void record_url(const uint8_t *bytes, int32_t length)
{
    if (url_trace && (length < 0 || fwrite(&length, sizeof(length), 1, url_trace) != 1 ||
        (length && fwrite(bytes, 1, (size_t)length, url_trace) != (size_t)length)))
        fail("Cannot record HLS URL.");
}

static void record_hls_fixture(const char *path)
{
    const int32_t marker = -1;
    if (url_trace && fwrite(&marker, sizeof(marker), 1, url_trace) != 1)
        fail("Cannot record HLS fixture.");
    record_url((const uint8_t *)path, (int32_t)strlen(path));
}
#else
#define bench_phase(phase) ((void)0)
#define record_url(bytes, length) ((void)0)
#endif

enum { max_depth = 128 };

static struct {
    test_library candidate;
    typeof(&mpd_dash_read_snapshot_utf8) dash_snapshot;
    typeof(&mpd_dash_track_metadata_utf8) dash_metadata;
    typeof(&mpd_dash_read_timeline_rows_utf8) dash_read_timeline;
    typeof(&mpd_dash_read_source_snapshot_utf8) dash_source_snapshot;
    typeof(&mpd_dash_plan_source_track_utf8) dash_plan_source;
    typeof(&mpd_dash_plan_compact_snapshot_track_utf8) dash_plan_compact;
    typeof(&mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8) dash_plan_recipe;
    typeof(&mpd_dash_recipe_segment_utf8) dash_recipe_segment;
    typeof(&mpd_dash_compact_segment) dash_compact_segment;
    typeof(&mpd_dash_stream_compact_utf8) dash_stream;
    typeof(&mpd_dash_plan_snapshot_track_with_list_utf8) dash_plan_list;
    typeof(&mpd_classify_hls_playlist_utf8) hls_classify;
    typeof(&mpd_resolve_url_utf8) resolve_url;
    typeof(&mpd_hls_measure_master_storage_utf8) hls_measure_master;
    typeof(&mpd_hls_read_streamed_master_utf8) hls_streamed_master;
    typeof(&mpd_hls_streamed_master_track) hls_master_track;
    typeof(&mpd_hls_measure_media_storage_utf8) hls_measure_media;
    typeof(&mpd_hls_read_compact_media_utf8) hls_compact_media;
    typeof(&mpd_hls_measure_packed_media_utf8) hls_measure_packed;
    typeof(&mpd_hls_read_packed_media_utf8) hls_packed_media;
    typeof(&mpd_hls_prepare_packed_media_source_utf8) hls_prepare_source;
    typeof(&mpd_hls_read_prepared_packed_media_source_utf8) hls_read_source;
    typeof(&mpd_hls_prepare_packed_media_source_with_context_utf8) hls_prepare_context_source;
    typeof(&mpd_hls_read_prepared_packed_media_source_with_context_utf8) hls_read_context_source;
    typeof(&mpd_hls_write_compact_media_row_utf8) hls_write_row;
    typeof(&mpd_dash_read_utf8) dash_read;
    typeof(&mpd_find_dash_xml_control_utf8) find_control;
    typeof(&mpd_hls_expand_with_context_utf8) hls_expand;
    typeof(&mpd_hls_measure_expansion_utf8) hls_measure_expansion;
    hls_prefix_writer hls_prefix_write;
    typeof(&mpd_scan_dash_xml_utf8_resume) dash_scan;
    typeof(&mpd_scan_hls_events_utf8) hls_scan;
} api;

static void fail(const char *reason)
{
    fprintf(stderr, "%s\n", reason);
    exit(EXIT_FAILURE);
}

#include "corpus-content.h"

static void *array_malloc(size_t count, size_t width)
{
    if (count == 0)
        return NULL;
    if (count > SIZE_MAX / width)
        fail("Scratch size overflow.");
    void *result = resize_corpus_heap(NULL, count * width, corpus_work);
    if (!result)
        fail("Scratch allocation failed.");
    return result;
}

static test_symbol get_export(test_library library, const char *name)
{
    test_symbol result = test_library_symbol(library, name);
    if (!result) {
        fprintf(stderr, "Native export missing: %s\n", name);
        exit(EXIT_FAILURE);
    }
    return result;
}

static void load_api(const test_path_char *candidate_path)
{
    test_library candidate = test_library_open(candidate_path);
    if (!candidate)
        fail("Cannot load the candidate parsing library.");

    api.candidate = candidate;
    api.dash_snapshot = (typeof(api.dash_snapshot))get_export(candidate, "mpd_dash_read_snapshot_utf8");
    api.dash_metadata = (typeof(api.dash_metadata))get_export(candidate, "mpd_dash_track_metadata_utf8");
    api.dash_read_timeline = (typeof(api.dash_read_timeline))get_export(candidate, "mpd_dash_read_timeline_rows_utf8");
    api.dash_source_snapshot = (typeof(api.dash_source_snapshot))test_library_symbol(candidate, "mpd_dash_read_source_snapshot_utf8");
    api.dash_plan_source = (typeof(api.dash_plan_source))test_library_symbol(candidate, "mpd_dash_plan_source_track_utf8");
    if ((api.dash_source_snapshot == NULL) != (api.dash_plan_source == NULL))
        fail("The parsing library exposes an incomplete DASH source interface.");
    api.dash_plan_compact = (typeof(api.dash_plan_compact))get_export(candidate, "mpd_dash_plan_compact_snapshot_track_utf8");
    api.dash_plan_recipe = (typeof(api.dash_plan_recipe))get_export(candidate, "mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8");
    api.dash_recipe_segment = (typeof(api.dash_recipe_segment))get_export(candidate, "mpd_dash_recipe_segment_utf8");
    api.dash_compact_segment = (typeof(api.dash_compact_segment))get_export(candidate, "mpd_dash_compact_segment");
    api.dash_stream = (typeof(api.dash_stream))get_export(candidate, "mpd_dash_stream_compact_utf8");
    api.dash_plan_list = (typeof(api.dash_plan_list))get_export(candidate, "mpd_dash_plan_snapshot_track_with_list_utf8");
    api.hls_classify = (typeof(api.hls_classify))get_export(candidate, "mpd_classify_hls_playlist_utf8");
    api.resolve_url = (typeof(api.resolve_url))get_export(candidate, "mpd_resolve_url_utf8");
    api.hls_measure_master = (typeof(api.hls_measure_master))get_export(candidate, "mpd_hls_measure_master_storage_utf8");
    api.hls_streamed_master = (typeof(api.hls_streamed_master))get_export(candidate, "mpd_hls_read_streamed_master_utf8");
    api.hls_master_track = (typeof(api.hls_master_track))get_export(candidate, "mpd_hls_streamed_master_track");
    api.hls_measure_media = (typeof(api.hls_measure_media))get_export(candidate, "mpd_hls_measure_media_storage_utf8");
    api.hls_compact_media = (typeof(api.hls_compact_media))get_export(candidate, "mpd_hls_read_compact_media_utf8");
    api.hls_measure_packed = (typeof(api.hls_measure_packed))get_export(candidate, "mpd_hls_measure_packed_media_utf8");
    api.hls_packed_media = (typeof(api.hls_packed_media))get_export(candidate, "mpd_hls_read_packed_media_utf8");
    api.hls_prepare_source = (typeof(api.hls_prepare_source))test_library_symbol(candidate,
        "mpd_hls_prepare_packed_media_source_utf8");
    api.hls_read_source = (typeof(api.hls_read_source))test_library_symbol(candidate,
        "mpd_hls_read_prepared_packed_media_source_utf8");
    if ((api.hls_prepare_source == NULL) != (api.hls_read_source == NULL))
        fail("The parsing library exposes an incomplete HLS packed source interface.");
    api.hls_prepare_context_source = (typeof(api.hls_prepare_context_source))test_library_symbol(candidate,
        "mpd_hls_prepare_packed_media_source_with_context_utf8");
    api.hls_read_context_source = (typeof(api.hls_read_context_source))test_library_symbol(candidate,
        "mpd_hls_read_prepared_packed_media_source_with_context_utf8");
    if ((api.hls_prepare_context_source == NULL) != (api.hls_read_context_source == NULL))
        fail("The parsing library exposes an incomplete HLS source context interface.");
    api.hls_write_row = (typeof(api.hls_write_row))get_export(candidate, "mpd_hls_write_compact_media_row_utf8");
    api.dash_read = (typeof(api.dash_read))get_export(candidate, "mpd_dash_read_utf8");
    api.find_control = (typeof(api.find_control))get_export(candidate, "mpd_find_dash_xml_control_utf8");
    api.hls_expand = (typeof(api.hls_expand))get_export(candidate, "mpd_hls_expand_with_context_utf8");
    api.hls_measure_expansion = (typeof(api.hls_measure_expansion))get_export(candidate, "mpd_hls_measure_expansion_utf8");
    api.hls_prefix_write = (hls_prefix_writer)get_export(candidate, "mpd_hls_write_prefixed_url_utf8");
    api.dash_scan = (typeof(api.dash_scan))get_export(candidate, "mpd_scan_dash_xml_utf8_resume");
    api.hls_scan = (typeof(api.hls_scan))get_export(candidate, "mpd_scan_hls_events_utf8");
}

static FILE *open_fixture(const char *path, int32_t *length)
{
#if defined(_WIN32)
    wchar_t wide[2048];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
        sizeof(wide) / sizeof(*wide)))
        fail("Invalid corpus path.");
    FILE *file = _wfopen(wide, L"rb");
#else
    FILE *file = fopen(path, "rb");
#endif
    if (!file) {
        fprintf(stderr, "Cannot read fixture: %s\n", path);
        exit(EXIT_FAILURE);
    }
    if (fseek(file, 0, SEEK_END) != 0)
        fail("Cannot seek in fixture.");
    long size = ftell(file);
    if (size <= 0 || size >= INT32_MAX || fseek(file, 0, SEEK_SET) != 0)
        fail("Invalid fixture size.");
    *length = (int32_t)size;
    return file;
}

static uint8_t *read_file(const char *path, int32_t *length)
{
    FILE *file = open_fixture(path, length);
    uint8_t *data = resize_corpus_heap(NULL, (size_t)*length, corpus_source);
    if (!data)
        fail("Fixture buffer allocation failed.");
    if (fread(data, 1, (size_t)*length, file) != (size_t)*length)
        fail("Cannot load the complete fixture.");
    fclose(file);
    return data;
}

typedef struct {
    FILE *file;
    int32_t position;
} fixture_file;

static int32_t read_fixture_at(void *context, int32_t offset, uint8_t *output, int32_t length)
{
    fixture_file *input = context;
    mpd_profile_work("history.request", length);
    if (offset != input->position && fseek(input->file, offset, SEEK_SET) != 0)
        return -1;
    const size_t read = fread(output, 1, (size_t)length, input->file);
    if (ferror(input->file))
        return -1;
    mpd_profile_work(offset == input->position ? "history.sequential" :
        offset < input->position ? "history.backward" : "history.forward", read);
    input->position = offset + (int32_t)read;
    return (int32_t)read;
}

#if defined(MPD_CORPUS_BENCH)
// Attribute time in the file callback separately from parsing the seed.
// Only the sampling pass uses this callback. The timed path stays unchanged.
static int32_t sample_history_at(void *context, int32_t offset, uint8_t *output, int32_t length)
{
    const char *before = atomic_load_explicit(&sample_phase, memory_order_relaxed);
    const fixture_file *input = context;
    const char *phase = offset == input->position ? "hls-history-read" : "hls-history-seek-read";
#if defined(MPD_CORPUS_SAMPLER)
    // Keep the parser callback return separate from a libc return inside fread.
    const uintptr_t ret = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0));
    atomic_store_explicit(&history_return, ret, memory_order_relaxed);
#endif
    atomic_store_explicit(&sample_phase, phase, memory_order_relaxed);
    const int32_t result = read_fixture_at(context, offset, output, length);
    atomic_store_explicit(&sample_phase, before, memory_order_relaxed);
    return result;
}
#endif

static uint8_t *grow_dash_input(void *context, uint8_t *input, int32_t capacity)
{
    (void)context;
    return resize_corpus_heap(input, (size_t)capacity, corpus_source);
}

static size_t guard_page_size(void)
{
#if defined(_WIN32)
    SYSTEM_INFO details;
    GetSystemInfo(&details);
    return details.dwPageSize;
#else
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        fail("Unable to determine the system page size.");
    return (size_t)page;
#endif
}

static uint8_t *guarded_tail(size_t page, size_t bytes, void **reservation)
{
    if (bytes > page)
        fail("Guarded fixture exceeds one page.");

#if defined(_WIN32)
    uint8_t *pages = VirtualAlloc(NULL, page * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!pages)
        fail("Unable to allocate guard pages.");
    DWORD old_protection;
    if (!VirtualProtect(pages + page, page, PAGE_NOACCESS, &old_protection))
#else
    uint8_t *pages = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (pages == MAP_FAILED)
        fail("Unable to allocate guard pages.");
    if (mprotect(pages + page, page, PROT_NONE) != 0)
#endif
        fail("Unable to protect output boundary.");
    *reservation = pages;
    return pages + page - bytes;
}

static void release_guarded_tail(void *reservation, size_t page)
{
#if defined(_WIN32)
    (void)page;
    if (!VirtualFree(reservation, 0, MEM_RELEASE))
#else
    if (munmap(reservation, page * 2) != 0)
#endif
        fail("Unable to release guard pages.");
}

static bool guard_bounds(void)
{
    static const char xml_start[] = "<MPD><Period title=\"";
    static const char xml_end[] = "\xc3\xa9\xf0\x9f\x90\x88\"/></MPD>";
    static const char pi_start[] = "<?pi ";
    static const char comment_start[] = "<!--";
    static const char hls_start[] = "#EXTM3U\n#EXTINF:4,\n";
    static const char hls_end[] = "\xc3\xa9\xf0\x9f\x90\x88.m4s";
    const size_t page = guard_page_size();
    bool ok = true;

    for (int32_t padding = 0; padding <= 32; ++padding) {
        const size_t xml_size = sizeof(xml_start) - 1 + (size_t)padding + sizeof(xml_end) - 1;
        const size_t hls_size = sizeof(hls_start) - 1 + (size_t)padding + sizeof(hls_end) - 1;
        void *xml_pages, *hls_pages, *token_pages, *event_pages;
        uint8_t *xml = guarded_tail(page, xml_size, &xml_pages);
        uint8_t *hls = guarded_tail(page, hls_size, &hls_pages);

        memcpy(xml, xml_start, sizeof(xml_start) - 1);
        memset(xml + sizeof(xml_start) - 1, 'a', (size_t)padding);
        memcpy(xml + sizeof(xml_start) - 1 + padding, xml_end, sizeof(xml_end) - 1);
        memcpy(hls, hls_start, sizeof(hls_start) - 1);
        memset(hls + sizeof(hls_start) - 1, 'a', (size_t)padding);
        memcpy(hls + sizeof(hls_start) - 1 + padding, hls_end, sizeof(hls_end) - 1);
        mpd_xml_token *tokens = (mpd_xml_token *)guarded_tail(page, 4 * sizeof(*tokens), &token_pages);
        mpd_hls_event *events = (mpd_hls_event *)guarded_tail(page, 3 * sizeof(*events), &event_pages);
        int32_t exact_xml = api.dash_scan(xml, (int32_t)xml_size, tokens, 4, 0, NULL);
        int32_t short_xml = api.dash_scan(xml, (int32_t)xml_size, tokens + 1, 3, 0, NULL);
        int32_t exact_hls = (int32_t)(uint32_t)api.hls_scan(hls, (int32_t)hls_size, 0, events, 3, 0, NULL);
        int32_t short_hls = (int32_t)(uint32_t)api.hls_scan(hls, (int32_t)hls_size, 0, events + 1, 2, 0, NULL);
        const int32_t pair_size = (int32_t)sizeof(pi_start) - 1 + padding + 2;
        uint8_t *pair = xml + xml_size - (size_t)pair_size;
        memcpy(pair, pi_start, sizeof(pi_start) - 1);
        memset(pair + sizeof(pi_start) - 1, '?', (size_t)padding);
        memcpy(pair + pair_size - 2, "?>", 2);
        const int32_t valid_pi = api.dash_scan(pair, pair_size, tokens, 4, 0, NULL);
        pair[pair_size - 1] = '?';
        const int32_t invalid_pi = api.dash_scan(pair, pair_size, tokens, 4, 0, NULL);
        memcpy(pair, comment_start, sizeof(comment_start) - 1);
        memset(pair + sizeof(comment_start) - 1, 'a', (size_t)padding);
        memcpy(pair + pair_size - 3, "-->", 3);
        const int32_t valid_comment = api.dash_scan(pair, pair_size, tokens, 4, 0, NULL);
        pair[pair_size - 1] = 'a';
        const int32_t invalid_comment = api.dash_scan(pair, pair_size, tokens, 4, 0, NULL);
        ok = exact_xml == 4 && short_xml == -2 && exact_hls == 3 && short_hls == -2 &&
            valid_pi == 1 && invalid_pi == -1 && valid_comment == 1 && invalid_comment == -1 && ok;
        release_guarded_tail(xml_pages, page);
        release_guarded_tail(hls_pages, page);
        release_guarded_tail(token_pages, page);
        release_guarded_tail(event_pages, page);
    }
    printf("guard,synthetic/padded-buffer-ends,%d,%d\n", 33, ok);
    return ok;
}

static bool invalid_utf8(void)
{
    static const uint8_t bad[] = {
        '<', 'M', 'P', 'D', '>', 0xed, 0xa0, 0x80, '<', '/', 'M', 'P', 'D', '>'
    };
    static const uint8_t bad_hls[] = "#EXTM3U\n#EXTINF:4,\nseg\xff.m4s\n";
    mpd_xml_token tokens[64];
    mpd_hls_event events[64];
    int32_t count = api.dash_scan(bad, (int32_t)sizeof(bad), tokens, 64, 0, NULL);
    uint64_t hls_count = api.hls_scan(bad_hls, (int32_t)sizeof(bad_hls) - 1, 0, events, 64, 0, NULL);
    bool ok = count < 0 && (int32_t)(uint32_t)hls_count < 0;
    printf("invalid,synthetic/invalid-utf8,%d,%d,%d\n", count, (int32_t)(uint32_t)hls_count, ok);
    return ok;
}

static bool compare_bytes(const uint8_t *actual, int32_t length, const char *expected)
{
    size_t size = strlen(expected);
    return (size_t)length == size && memcmp(actual, expected, size) == 0;
}

static bool absolute_location(const uint8_t *bytes, int32_t size, int32_t offset, int32_t length)
{
    if (length == 0)
        return true;
    if (offset < 0 || offset > size || length < 0 || length > size - offset)
        return false;
    const uint8_t *text = bytes + offset;
    if ((unsigned)((text[0] | 32) - 'a') > 25)
        return false;
    for (int32_t i = 1; i < length; ++i) {
        unsigned ch = text[i];
        if (ch == ':')
            return i < length - 1;
        if ((ch | 32) - 'a' > 25 && ch - '0' > 9 && ch != '.' && ch != '-' && ch != '+')
            return false;
    }
    return false;
}

static bool check_location(const mpd_dash_plan_workspace *work, const mpd_dash_track_plan *plan, mpd_dash_location row)
{
    return absolute_location(work->urls, plan->url_bytes, row.offset, row.length) &&
        (!(row.flags & MPD_DASH_LOCATION_RANGE) || (row.first_byte >= 0 && row.last_byte >= row.first_byte));
}

static bool ends_with(const uint8_t *text, int32_t length, const char *suffix)
{
    size_t count = strlen(suffix);
    return length >= 0 && (size_t)length >= count && !memcmp(text + length - count, suffix, count);
}

static bool equal_dash_location(mpd_dash_location left, mpd_dash_location right)
{
    return left.offset == right.offset && left.length == right.length && left.first_byte == right.first_byte &&
        left.last_byte == right.last_byte && left.flags == right.flags;
}

static bool equal_dash_plan(const mpd_dash_track_plan *actual, const mpd_dash_track_plan *expected)
{
    return actual->segment_count == expected->segment_count && actual->url_bytes == expected->url_bytes &&
        actual->kind == expected->kind && actual->timescale == expected->timescale &&
        actual->presentation_time_offset == expected->presentation_time_offset &&
        equal_dash_location(actual->base_url, expected->base_url) && equal_dash_location(actual->media, expected->media) &&
        equal_dash_location(actual->initialization, expected->initialization) && equal_dash_location(actual->index, expected->index);
}

static bool equal_dash_segment(const mpd_dash_plan_segment *actual, const mpd_dash_plan_segment *expected)
{
    return equal_dash_location(actual->resource, expected->resource) && actual->number == expected->number &&
        actual->time == expected->time && actual->duration == expected->duration;
}

typedef struct {
    const mpd_dash_stream_snapshot *snapshot;
    const mpd_dash_source_workspace *workspace;
} dash_source_plan;

static int32_t plan_dash_track(const mpd_dash_snapshot *snapshot, const dash_source_plan *source, int32_t track,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *work, const mpd_dash_list_plan_workspace *list,
    mpd_dash_track_plan *result)
{
    if (!source)
        return api.dash_plan_list(snapshot, track, options, work, list, result);
    const mpd_dash_stream_workspace *replay = &source->workspace->stream;
    return api.dash_plan_source(source->snapshot, track, options, work, list, replay->input, replay->input_capacity,
        result);
}

static bool equal_list_output(const mpd_dash_plan_workspace *left, const mpd_dash_track_plan *actual,
    const mpd_dash_plan_workspace *right, const mpd_dash_track_plan *expected)
{
    if (!equal_dash_plan(actual, expected) ||
        (actual->url_bytes && memcmp(left->urls, right->urls, (size_t)actual->url_bytes) != 0))
        return false;
    for (int32_t i = 0; i < actual->segment_count; ++i) {
        if (!equal_dash_segment(left->segments + i, right->segments + i))
            return false;
    }
    return true;
}

static uint8_t *dash_comparison_urls(const mpd_dash_plan_workspace *work, int32_t length, uint8_t **allocation)
{
    if (length == 0)
        return NULL;
    // The used prefix remains the independent reference for the comparison.
    if (length <= work->url_capacity - length)
        return work->urls + length;
    return *allocation = array_malloc((size_t)length, 1);
}

static bool check_list_workspace(const mpd_dash_snapshot *snapshot, const dash_source_plan *source, int32_t track,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *work, const mpd_dash_list_plan_workspace *list,
    const mpd_dash_track_plan *expected)
{
    corpus_heap.phase = "dash-list-comparison";
    mpd_dash_plan_workspace compact = *work;
    compact.segment_capacity = expected->segment_count;
    compact.url_capacity = expected->url_bytes;
    mpd_dash_plan_segment *tail = work->segments + expected->segment_count;
    const int32_t spare = work->segment_capacity - expected->segment_count;
    mpd_dash_plan_segment *allocated_segments = NULL;
    uint8_t *allocated_urls = NULL;
    compact.segments = compact.segment_capacity <= spare ? tail :
        (allocated_segments = array_malloc((size_t)compact.segment_capacity, sizeof(*compact.segments)));
    compact.urls = dash_comparison_urls(work, compact.url_capacity, &allocated_urls);

    mpd_dash_track_plan actual;
    int32_t status = plan_dash_track(snapshot, source, track, options, &compact, list, &actual);
    if (status == MPD_DASH_CAPACITY && compact.url_capacity < work->url_capacity) {
        // URL deduplication can write a candidate before reusing a prior slot.
        release_corpus_heap(allocated_urls);
        compact.url_capacity = work->url_capacity;
        compact.urls = allocated_urls = array_malloc((size_t)compact.url_capacity, 1);
        status = plan_dash_track(snapshot, source, track, options, &compact, list, &actual);
    }
    bool same = status == 0 && equal_list_output(&compact, &actual, work, expected);
    if (same && expected->segment_count) {
        --compact.segment_capacity;
        same = plan_dash_track(snapshot, source, track, options, &compact, list, &actual) == MPD_DASH_CAPACITY;
        ++compact.segment_capacity;
    }
    if (same && expected->segment_count > 1) {
        mpd_dash_plan_options limited = *options;
        limited.max_references = 1;
        same = plan_dash_track(snapshot, source, track, &limited, &compact, list, &actual) == MPD_DASH_ITEM_LIMIT;
    }

    if (same) {
        mpd_dash_list_plan_workspace in_place = {.hash = list->hash, .hash_capacity = list->hash_capacity};
        if (compact.segment_capacity != list->reference_capacity) {
            release_corpus_heap(allocated_segments);
            allocated_segments = NULL;
            compact.segment_capacity = list->reference_capacity;
            compact.segments = compact.segment_capacity <= spare ? tail :
                (allocated_segments = array_malloc((size_t)compact.segment_capacity, sizeof(*compact.segments)));
        }
        status = plan_dash_track(snapshot, source, track, options, &compact, &in_place, &actual);
        if (status == MPD_DASH_CAPACITY && compact.url_capacity < work->url_capacity) {
            release_corpus_heap(allocated_urls);
            compact.url_capacity = work->url_capacity;
            compact.urls = allocated_urls = array_malloc((size_t)compact.url_capacity, 1);
            status = plan_dash_track(snapshot, source, track, options, &compact, &in_place, &actual);
        }
        same = status == 0 && equal_list_output(&compact, &actual, work, expected);
        if (same && expected->segment_count > 1) {
            mpd_dash_plan_options limited = *options;
            limited.max_references = 1;
            same = plan_dash_track(snapshot, source, track, &limited, &compact, &in_place, &actual) == MPD_DASH_ITEM_LIMIT;
        }
        if (same && expected->segment_count) {
            compact.segment_capacity = expected->segment_count - 1;
            same = plan_dash_track(snapshot, source, track, options, &compact, &in_place, &actual) == MPD_DASH_CAPACITY;
        }
    }

    release_corpus_heap(allocated_urls);
    release_corpus_heap(allocated_segments);
    return same;
}

static bool check_compact_template(const mpd_dash_snapshot *snapshot, int32_t track,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *work, const mpd_dash_track_plan *expected,
    bool reuse_urls)
{
    corpus_heap.phase = "dash-compact-comparison";
    const bool media_template = expected->kind == MPD_DASH_ADDRESS_TEMPLATE;
    const int32_t run_limit = media_template ? (work->run_capacity > 0 ? work->run_capacity : 1) : 0;
    // The single-slot workspace can point at final_run on the stack.
    const bool shared_runs = media_template && options->now_utc_ticks == 0 && work->run_capacity > 1;
    mpd_dash_compact_workspace packed = {
        .url_end_capacity = media_template ? expected->segment_count : 0,
        .run_capacity = shared_runs || run_limit < 16 ? run_limit : 16
    };
    packed.url_ends = array_malloc((size_t)packed.url_end_capacity, sizeof(*packed.url_ends));

    mpd_dash_plan_workspace target = *work;
    target.segments = NULL;
    target.segment_capacity = 0;
    target.source_runs = NULL;
    target.url_capacity = media_template ? expected->url_bytes : 0;
    uint8_t *allocated_urls = NULL;
    if (!media_template)
        target.urls = NULL;
    else if (!reuse_urls)
        target.urls = dash_comparison_urls(work, target.url_capacity, &allocated_urls);

    mpd_dash_compact_plan plan;
    int32_t status;
    for (;;) {
        packed.runs = shared_runs ? (void *)work->runs : array_malloc((size_t)packed.run_capacity, sizeof(*packed.runs));
        status = api.dash_plan_compact(snapshot, track, options, &target, &packed, &plan);
        if (status != MPD_DASH_CAPACITY || packed.run_capacity == run_limit)
            break;
        release_corpus_heap(packed.runs);
        packed.run_capacity = packed.run_capacity > run_limit / 2 ? run_limit : packed.run_capacity * 2;
    }
    bool same = status == MPD_DASH_COMPACT_UNSUPPORTED && expected->kind != MPD_DASH_ADDRESS_TEMPLATE;
    if (status == 0) {
        const mpd_dash_track_plan *actual = &plan.track;
        same = equal_dash_plan(actual, expected);
        if (same && actual->url_bytes && !reuse_urls)
            same = memcmp(target.urls, work->urls, (size_t)actual->url_bytes) == 0;
        for (int32_t i = actual->segment_count; same && i > 0;) {
            --i;
            mpd_dash_plan_segment segment;
            const mpd_dash_plan_segment *reference = work->segments + i;
            same = api.dash_compact_segment(&plan, &packed, i, &segment) == 0 &&
                equal_dash_segment(&segment, reference);
        }
    }

    release_corpus_heap(allocated_urls);
    if (!shared_runs)
        release_corpus_heap(packed.runs);
    release_corpus_heap(packed.url_ends);
    return same;
}


static bool equal_recipe_location(mpd_dash_location left, const uint8_t *left_urls,
    mpd_dash_location right, const uint8_t *right_urls)
{
    return left.length == right.length && left.first_byte == right.first_byte && left.last_byte == right.last_byte &&
        left.flags == right.flags && (!left.length || memcmp(left_urls + left.offset, right_urls + right.offset,
             (size_t)left.length) == 0);
}

static bool equal_recipe_rows(const mpd_dash_recipe_plan *recipe, const mpd_dash_recipe_workspace *saved,
    const uint8_t *stored_urls, const mpd_dash_plan_workspace *work, const mpd_dash_track_plan *plan,
    uint8_t *url, const int32_t *offsets)
{
    for (int32_t i = plan->segment_count; i > 0;) {
        --i;
        const mpd_dash_plan_segment *reference = work->segments + i;
        mpd_dash_plan_segment segment;
        if ((offsets && (reference->resource.offset != offsets[i] || !check_location(work, plan, reference->resource))) ||
            api.dash_recipe_segment(recipe, saved, stored_urls, i, url, recipe->max_url_bytes, &segment) !=
                reference->resource.length || segment.number != reference->number || segment.time != reference->time ||
            segment.duration != reference->duration ||
            !equal_recipe_location(segment.resource, url, reference->resource, work->urls))
            return false;
    }
    return true;
}

static bool equal_recipe_fixed_urls(const mpd_dash_track_plan *recipe, const uint8_t *stored_urls,
    const mpd_dash_track_plan *plan, const uint8_t *urls)
{
    return equal_recipe_location(plan->base_url, urls, recipe->base_url, stored_urls) &&
        equal_recipe_location(plan->media, urls, recipe->media, stored_urls) &&
        equal_recipe_location(plan->initialization, urls, recipe->initialization, stored_urls) &&
        equal_recipe_location(plan->index, urls, recipe->index, stored_urls);
}

typedef struct {
    mpd_dash_recipe_workspace workspace;
    mpd_dash_recipe_plan plan;
    uint8_t *urls;
} dash_recipe_check;

static void release_recipe_check(dash_recipe_check *recipe)
{
    release_corpus_heap(recipe->urls);
    release_corpus_heap(recipe->workspace.parts);
    release_corpus_heap(recipe->workspace.runs);
    *recipe = (dash_recipe_check){0};
}

static void trim_recipe_runs(dash_recipe_check *recipe)
{
    enum { minimum_savings_bytes = 4096 };
    const int32_t count = recipe->plan.run_count;
    if (count < 0 || count > recipe->workspace.run_capacity)
        fail("Invalid recipe run count.");
    if ((size_t)(recipe->workspace.run_capacity - count) * sizeof(*recipe->workspace.runs) < minimum_savings_bytes)
        return;
    if (count == 0) {
        release_corpus_heap(recipe->workspace.runs);
        recipe->workspace.runs = NULL;
    } else {
        void *runs = resize_corpus_heap(recipe->workspace.runs, (size_t)count * sizeof(*recipe->workspace.runs),
            corpus_work);
        if (!runs)
            return;
        recipe->workspace.runs = runs;
    }
    recipe->workspace.run_capacity = count;
}

static int32_t prepare_recipe_check(const mpd_dash_snapshot *snapshot, int32_t track,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *work, bool media_template, bool has_cycles,
    dash_recipe_check *recipe)
{
    corpus_heap.phase = "dash-recipe-comparison";
    const int32_t run_limit = media_template ? (work->run_capacity > 0 ? work->run_capacity : 1) : 0;
    const bool try_cycle = media_template && has_cycles && options->now_utc_ticks == 0;
    recipe->workspace = (mpd_dash_recipe_workspace){
        .run_capacity = try_cycle ? 0 : run_limit,
        .part_capacity = media_template ? work->part_capacity : 0
    };
    recipe->workspace.runs = array_malloc((size_t)recipe->workspace.run_capacity, sizeof(*recipe->workspace.runs));
    recipe->workspace.parts = array_malloc((size_t)recipe->workspace.part_capacity, sizeof(*recipe->workspace.parts));

    mpd_dash_plan_workspace stored = *work;
    stored.segments = NULL;
    stored.segment_capacity = 0;
    stored.source_runs = NULL;
    if (try_cycle) {
        stored.runs = NULL;
        stored.run_capacity = 0;
    }
    if (!media_template)
        stored.url_capacity = 0;
    else if (stored.url_capacity > 256)
        stored.url_capacity = 256;

    for (;;) {
        stored.urls = recipe->urls = array_malloc((size_t)stored.url_capacity, 1);
        int32_t status = api.dash_plan_recipe(snapshot, track, options, &stored, &recipe->workspace,
            NULL, 0, NULL, &recipe->plan);
        if (status == MPD_DASH_CAPACITY && try_cycle && recipe->workspace.run_capacity == 0) {
            // Other tracks in the same document can still need ordinary runs.
            stored.runs = work->runs;
            stored.run_capacity = work->run_capacity;
            recipe->workspace.run_capacity = run_limit;
            recipe->workspace.runs = array_malloc((size_t)run_limit, sizeof(*recipe->workspace.runs));
            status = api.dash_plan_recipe(snapshot, track, options, &stored, &recipe->workspace,
                NULL, 0, NULL, &recipe->plan);
        }
        if (status == 0)
            trim_recipe_runs(recipe);
        if (status != MPD_DASH_CAPACITY || stored.url_capacity == work->url_capacity)
            return status;
        release_corpus_heap(stored.urls);
        stored.url_capacity = stored.url_capacity > work->url_capacity / 2 ?
            work->url_capacity : 2 * stored.url_capacity;
    }
}

static bool check_recipe_template(const mpd_dash_snapshot *snapshot, const dash_source_plan *source, int32_t track,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *work, const mpd_dash_track_plan *expected,
    bool compare_single, bool has_cycles, dash_recipe_check *recipe, bool prepared)
{
    const bool reuse_urls = expected->kind == MPD_DASH_ADDRESS_TEMPLATE && expected->url_bytes > 32768;
    if (!reuse_urls && !check_compact_template(snapshot, track, options, work, expected, false))
        return false;
    const int32_t status = prepared ? 0 :
        prepare_recipe_check(snapshot, track, options, work,
            expected->kind == MPD_DASH_ADDRESS_TEMPLATE, has_cycles, recipe);
    if (status != 0)
        return status == MPD_DASH_COMPACT_UNSUPPORTED && expected->kind != MPD_DASH_ADDRESS_TEMPLATE;
    corpus_heap.phase = "dash-recipe-comparison";
    const mpd_dash_recipe_plan *plan = &recipe->plan;
    const mpd_dash_track_plan *actual = &plan->track;
    const uint8_t *stored_urls = recipe->urls;
    const mpd_dash_recipe_workspace *saved = &recipe->workspace;
    if (actual->kind != expected->kind || actual->timescale != expected->timescale ||
        actual->presentation_time_offset != expected->presentation_time_offset ||
        actual->segment_count != expected->segment_count || plan->max_url_bytes < 0 ||
        !equal_recipe_fixed_urls(actual, stored_urls, expected, work->urls))
        return false;
    uint8_t *url = actual->segment_count > 0 ? array_malloc((size_t)plan->max_url_bytes, 1) : NULL;
    bool same = equal_recipe_rows(plan, saved, stored_urls, work, expected, url, NULL);
    if (same && reuse_urls)
        same = check_compact_template(snapshot, track, options, work, expected, true) &&
            equal_recipe_fixed_urls(actual, stored_urls, expected, work->urls) &&
            equal_recipe_rows(plan, saved, stored_urls, work, expected, url, NULL);
    if (same && compare_single) {
        corpus_heap.phase = "dash-timeline-window-comparison";
        // The verified recipe supplies every row and URL after the single-buffer pass reuses the output.
        int32_t *offsets = array_malloc((size_t)actual->segment_count, sizeof(*offsets));
        for (int32_t i = 0; i < actual->segment_count; ++i)
            offsets[i] = work->segments[i].resource.offset;
        mpd_dash_plan_workspace single = *work;
        single.source_runs = NULL;
        single.segment_capacity = expected->segment_count;
        single.url_capacity = expected->url_bytes;
        mpd_dash_track_plan replay;
        same = plan_dash_track(snapshot, source, track, options, &single, NULL, &replay) == 0 &&
            equal_dash_plan(&replay, expected) &&
            equal_recipe_fixed_urls(actual, stored_urls, &replay, single.urls) &&
            equal_recipe_rows(plan, saved, stored_urls, &single, &replay, url, offsets);
        release_corpus_heap(offsets);
    }
    release_corpus_heap(url);
    return same;
}

static bool size_expanded_from_recipe(const mpd_dash_recipe_plan *plan, mpd_dash_plan_workspace *work)
{
    // The recipe already stores the fixed locations. Only variable media URLs
    // can require room for a different URL per segment in the expanded plan.
    int32_t bytes;
    if (plan->track.segment_count < 0 || plan->max_url_bytes < 0 || plan->track.url_bytes < 0 ||
        ckd_mul(&bytes, plan->constant_url.length > 0 ? 0 : plan->track.segment_count, plan->max_url_bytes) ||
        ckd_add(&bytes, bytes, plan->track.url_bytes))
        return false;
    if (plan->track.segment_count <= work->segment_capacity && bytes <= work->url_capacity)
        return false;
    if (plan->track.segment_count > work->segment_capacity) {
        release_corpus_heap(work->segments);
        work->segment_capacity = plan->track.segment_count;
        work->segments = array_malloc((size_t)work->segment_capacity, sizeof(*work->segments));
    }
    if (bytes > work->url_capacity) {
        release_corpus_heap(work->urls);
        work->url_capacity = bytes;
        work->urls = array_malloc((size_t)work->url_capacity, 1);
    }
    return true;
}

static int32_t dash_test_scratch_span(int32_t attribute, int32_t base_text, int32_t effective_url, int32_t previous)
{
    enum { scope_count = 4, extra_url_bytes = 8, minimum_span = 512, shortest_fixed_part = sizeof "$Bandwidth$" - 1 };
    const int64_t resolved = (int64_t)effective_url + attribute + (int64_t)scope_count * base_text +
        (scope_count + 1) * extra_url_bytes;
    // Binding a template can materialize repeated representation IDs and padded bandwidths.
    const int32_t numeric_bytes = DASH_TEMPLATE_MAX_WIDTH + 1;
    const int32_t substitution = attribute > numeric_bytes ? attribute : numeric_bytes;
    const int64_t bound = resolved + (resolved / shortest_fixed_part) * substitution;
    return bound >= previous ? previous : bound < minimum_span ? minimum_span : (int32_t)bound;
}

static void content_dash_attribute(const mpd_dash_snapshot *snapshot, int32_t index)
{
    content_integer(index > 0);
    if (index <= 0)
        return;
    if (index >= snapshot->document.token_count || snapshot->tokens[index].kind != MPD_XML_ATTRIBUTE)
        fail("Invalid DASH metadata attribute token.");
    const mpd_xml_token token = snapshot->tokens[index];
    content_span(snapshot->document.source, snapshot->document.source_length, token.offset, token.length);
}

static void content_dash_metadata(const mpd_dash_snapshot *snapshot, int32_t ordinal, const mpd_dash_plan_workspace *work)
{
    const mpd_dash_track track = snapshot->tracks[ordinal];
    const mpd_dash_document document = snapshot->document;
    mpd_dash_metadata metadata;
    int32_t roles[32];
    const int32_t status = api.dash_metadata(document.source, document.source_length, snapshot->tokens,
        snapshot->names, document.token_count, track.period, track.adaptation, track.representation,
        &metadata, roles, sizeof roles / sizeof *roles, work->scratch, work->scratch_capacity);
    CONTENT_INTEGERS(track.period_ordinal, status);
    if (status != 0)
        return;
    CONTENT_INTEGERS(metadata.bandwidth, metadata.width, metadata.height, metadata.flags, metadata.role_count);
    const int32_t fields[] = {metadata.period_id, metadata.adaptation_id, metadata.representation_id,
        metadata.mime_type, metadata.content_type, metadata.codecs, metadata.language, metadata.label};
    for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i)
        content_dash_attribute(snapshot, fields[i]);
    if (metadata.role_count < 0 || (size_t)metadata.role_count > sizeof roles / sizeof *roles)
        fail("Invalid DASH role count in the corpus.");
    for (int32_t i = 0; i < metadata.role_count; ++i)
        content_dash_attribute(snapshot, roles[i]);
}

static void content_dash_location(const mpd_dash_plan_workspace *work, const mpd_dash_track_plan *plan,
    mpd_dash_location location)
{
    content_integer(location.flags);
    if (location.flags & MPD_DASH_LOCATION_RANGE)
        CONTENT_INTEGERS(location.first_byte, location.last_byte);
    content_span(work->urls, plan->url_bytes, location.offset, location.length);
}

static void content_dash_plan(const mpd_dash_plan_workspace *work, const mpd_dash_track_plan *plan)
{
    CONTENT_INTEGERS(plan->kind, plan->timescale, plan->presentation_time_offset, plan->segment_count);
    content_dash_location(work, plan, plan->base_url);
    content_dash_location(work, plan, plan->media);
    content_dash_location(work, plan, plan->initialization);
    content_dash_location(work, plan, plan->index);
    for (int32_t i = 0; i < plan->segment_count; ++i) {
        const mpd_dash_plan_segment row = work->segments[i];
        CONTENT_INTEGERS(row.number, row.time, row.duration);
        content_dash_location(work, plan, row.resource);
    }
}

static bool check_dash_ready(const char *path, const mpd_dash_snapshot *snapshot, const dash_source_plan *source,
    uint64_t *segments_out, uint64_t *urls_out)
{
    corpus_heap.phase = "dash-plan";
    static const uint8_t base[] = "https://example.test/a/b/manifest.mpd?token=t%2Fx#position";
    const mpd_dash_document *document = &snapshot->document;
    const mpd_dash_live_metadata live = snapshot->live;
    CONTENT_INTEGERS(document->track_count, live.flags, live.availability_start_utc_ticks, live.publish_utc_ticks,
        live.buffer_depth_ticks, live.update_period_ticks, live.availability_time_offset_ticks,
        live.presentation_duration_ticks);
    bool clock = strstr(path, "synthetic/dynamic-") != NULL;
    bool sliced_timeline = strstr(path, "timeline-single-sliced.mpd") != NULL;
    bool sliced_list = strstr(path, "segmentlist-small-table.mpd") != NULL;
    const bool required_query = strstr(path, "mpeg-example_G28-1.mpd") ||
        strstr(path, "mpeg-example_G28-2.mpd") || strstr(path, "mpeg-example_G28-4.mpd");
    const mpd_dash_plan_options defaults = {
        .effective_url = base, .effective_url_length = (int32_t)sizeof(base) - 1,
        .max_references = 1000000, .max_declarations = 1000000,
        .first = (sliced_timeline || sliced_list) ? 2 : 0, .last = sliced_timeline ? 8 : sliced_list ? 4 : 0,
        .now_utc_ticks = clock ? snapshot->live.availability_start_utc_ticks + INT64_C(355000000) : 0
    };
    if (document->track_count == 0)
        return true;

    const int32_t tokens = document->token_count;
    const bool resident = !source || source->workspace->buffered;
    bool bounded_scratch = resident && (!source || source->snapshot->run_count == 0);
    int32_t run_capacity = 0, references = 0, longest_attribute = 0, longest_base_text = 0;
    int32_t timeline = -1, timeline_end = 0, pattern_capacity = 0;
    int32_t list_end = 0, preceding_references = 0, largest_list = 0;
    bool scoped_references = true, has_template = false, has_cycles = false;
    for (int32_t i = 0; i < tokens; ++i) {
        const mpd_xml_token *token = snapshot->tokens + i;
        if (token->kind != MPD_XML_OPEN) {
            if (resident && token->kind == MPD_XML_ATTRIBUTE && token->length > longest_attribute)
                longest_attribute = token->length;
            continue;
        }
        const uint32_t flags = (uint32_t)token->flags;
        const int32_t kind = snapshot->names[i].kind;
        int32_t *capacity;
        uint32_t rows = 1;
        if (kind == MPD_DASH_TIMELINEENTRY) {
            has_cycles |= (flags & MPD_XML_DASH_TIMELINE_CYCLE) != 0;
            if (flags & MPD_XML_DASH_TIMELINE_RUN)
                rows = flags >> MPD_XML_DASH_TIMELINE_RUN_SHIFT;
            else if (flags & MPD_XML_DASH_TIMELINE_REPEAT)
                rows = flags >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT;
            capacity = &run_capacity;
        } else if (kind == MPD_DASH_SEGMENTURL) {
            if (flags & MPD_XML_DASH_LIST_RUN) {
                rows = flags >> MPD_XML_DASH_LIST_RUN_SHIFT;
                bounded_scratch = false;
            }
            capacity = &references;
        } else {
            if (kind == MPD_DASH_SEGMENTTEMPLATE) {
                has_template = true;
            } else if (kind == MPD_DASH_SEGMENTTIMELINE) {
                timeline = i;
                timeline_end = snapshot->names[i].after_token;
            } else if (kind == MPD_DASH_OTHER && timeline >= 0 && i < timeline_end) {
                const mpd_xml_resolved name = snapshot->names[i];
                if (name.namespace_id == 1 && name.local_length == 7 &&
                    memcmp(document->source + name.local_offset, "Pattern", 7) == 0) {
                    // A Pattern can expand one S declaration into several timing runs.
                    int32_t required = 0;
                    const int32_t measured = api.dash_read_timeline(document->source, document->source_length,
                        snapshot->tokens, snapshot->names, tokens, timeline, NULL, 0, &required);
                    if (measured == MPD_DASH_CAPACITY && required > pattern_capacity)
                        pattern_capacity = required;
                    timeline = -1;
                }
            }
            if (kind == MPD_DASH_SEGMENTLIST && i >= list_end) {
                const int32_t previous_list = references - preceding_references;
                if (previous_list > largest_list)
                    largest_list = previous_list;
                preceding_references = references;
                list_end = snapshot->names[i].after_token;
                if (list_end <= i || list_end > tokens)
                    scoped_references = false;
            }
            if (kind == MPD_DASH_BASEURL && bounded_scratch && !(flags & MPD_XML_EMPTY)) {
                const int32_t after = snapshot->names[i].after_token;
                if (after > i + 1 && after <= tokens && snapshot->tokens[after - 1].kind == MPD_XML_CLOSE &&
                    token->offset >= 0 && snapshot->tokens[after - 1].offset >= token->offset) {
                    const int32_t text = snapshot->tokens[after - 1].offset - token->offset;
                    if (text > longest_base_text)
                        longest_base_text = text;
                } else {
                    bounded_scratch = false;
                }
            }
            continue;
        }

        if (rows == 0 || rows > (uint32_t)(INT32_MAX - *capacity))
            return false;
        *capacity += (int32_t)rows;
    }
    if (pattern_capacity > run_capacity)
        run_capacity = pattern_capacity;
    // A track reads one list. Keep the enclosing list's bound for nested lists
    // and preserve the planner's window/hash selection at its exact thresholds.
    if (scoped_references && references < defaults.max_declarations) {
        const int32_t last_list = references - preceding_references;
        if (last_list > largest_list)
            largest_list = last_list;
        const int32_t minimum = defaults.last < references ? defaults.last : references;
        references = largest_list > minimum ? largest_list : minimum;
    }
    // Duration-only templates need at most one run. List scratch is only needed for media rows.
    if (run_capacity == 0)
        run_capacity = 1;
    int32_t max_attribute = resident && snapshot->input_length > 32768 ? longest_attribute : 0;
    int32_t hash = references ? 2 : 0;
    if (source) {
        for (int32_t i = 0; i < source->snapshot->run_count; ++i) {
            const mpd_dash_stream_list_run *run = source->snapshot->runs + i;
            const int32_t bytes = run->longest_value_bytes == UINT16_MAX ? source->workspace->stream.input_capacity :
                run->longest_value_bytes;
            if (bytes > max_attribute)
                max_attribute = bytes;
        }
    }
    while (hash / 2 < references && hash <= INT32_MAX / 2)
        hash *= 2;
    if (hash / 2 < references || max_attribute > INT32_MAX / 5 - (int32_t)sizeof base)
        return false;
    const int32_t source_span = max_attribute + (int32_t)sizeof base;
    const int32_t previous_span = source_span > 32768 ? source_span : 32768;
    const int32_t scratch_span = bounded_scratch ? dash_test_scratch_span(longest_attribute, longest_base_text,
        defaults.effective_url_length, previous_span) : previous_span;
    enum { max_segment_workspace = 131072 };
    const int32_t segment_limit = !has_template && references < max_segment_workspace
        ? references : max_segment_workspace;
    const int32_t large_list_source = !has_template && source_span > 32768 && source &&
        source->snapshot->run_count > 0 ? source->snapshot->source.length : 0;

    mpd_dash_plan_workspace work = {
        .segment_capacity = 256, .url_capacity = source_span > 16384 ? source_span : 16384,
        .scratch_capacity = 5 * scratch_span,
        .part_capacity = 256, .run_capacity = run_capacity
    };
    const int32_t small_list_url_limit = !has_template && source_span <= 32768
        ? work.url_capacity * (max_segment_workspace / work.segment_capacity) : 0;
    work.segments = array_malloc((size_t)work.segment_capacity, sizeof(*work.segments));
    work.urls = array_malloc((size_t)work.url_capacity, 1);
    work.scratch = array_malloc((size_t)work.scratch_capacity, 1);
    work.parts = array_malloc((size_t)work.part_capacity, sizeof(*work.parts));
    work.runs = array_malloc((size_t)run_capacity, sizeof(*work.runs));
    // The full reference planner can normalize raw timeline rows in place.
    work.source_runs = work.runs;
    mpd_dash_timeline_run final_run;
    const mpd_dash_list_plan_workspace list = {
        .references = array_malloc((size_t)references, sizeof(mpd_dash_list_row)), .reference_capacity = references,
        .hash = array_malloc((size_t)hash, sizeof(uint32_t)), .hash_capacity = hash
    };

    bool ok = true;
    for (int32_t track = 0; track < document->track_count && ok; ++track) {
        corpus_heap.phase = "dash-plan";
        mpd_dash_track_plan plan;
        dash_recipe_check recipe = {0};
        bool prepared = false, tried_recipe = false;
        int32_t status;
        do {
            corpus_heap.phase = "dash-plan";
            status = plan_dash_track(snapshot, source, track, &defaults, &work, &list, &plan);
            if (status != MPD_DASH_CAPACITY || work.url_capacity > INT32_MAX / 2)
                break;
            if (has_template && !tried_recipe) {
                // Reuse the recipe required by the cross-check to size this retry.
                tried_recipe = true;
                prepared = prepare_recipe_check(snapshot, track, &defaults, &work, true, has_cycles, &recipe) == 0;
                corpus_heap.phase = "dash-plan";
                if (prepared && size_expanded_from_recipe(&recipe.plan, &work))
                    continue;
                if (!prepared)
                    release_recipe_check(&recipe);
            }
            if (small_list_url_limit && work.url_capacity >= small_list_url_limit)
                break;
            if (work.segment_capacity < segment_limit) {
                release_corpus_heap(work.segments);
                work.segment_capacity = work.segment_capacity > segment_limit / 2
                    ? segment_limit : work.segment_capacity * 2;
                work.segments = array_malloc((size_t)work.segment_capacity, sizeof(*work.segments));
            } else if (work.segment_capacity >= max_segment_workspace && source_span <= 32768) {
                break;
            }
            release_corpus_heap(work.urls);
            // A streamed list with very long values can need nearly its original
            // file size in expanded URLs. Try that size before doubling past it.
            const int32_t doubled = work.url_capacity * 2;
            work.url_capacity = large_list_source > work.url_capacity && large_list_source < doubled
                ? large_list_source : doubled;
            work.urls = array_malloc((size_t)work.url_capacity, 1);
        } while (true);

        content_dash_metadata(snapshot, track, &work);
        content_integer((uint64_t)status);
        if (required_query) {
            release_recipe_check(&recipe);
            ok = status == MPD_DASH_UNSUPPORTED_DECLARATION && !plan.segment_count && !plan.url_bytes;
            if (!ok)
                fprintf(stderr, "%s expected withheld media URLs for a required query descriptor, got %d.\n", path, status);
            continue;
        }
        if (strstr(path, "mpeg-example_G26-2.mpd") || (track >= 5 && strstr(path, "mpeg-example_G26-1.mpd"))) {
            release_recipe_check(&recipe);
            ok = status == MPD_DASH_UNSUPPORTED_DECLARATION;
            if (!ok)
                fprintf(stderr, "%s expected an unsupported subsequence template, got %d.\n", path, status);
            continue;
        }
        ok = status == 0 && plan.segment_count >= 0 && plan.segment_count <= work.segment_capacity &&
            plan.url_bytes >= 0 && plan.url_bytes <= work.url_capacity &&
            check_location(&work, &plan, plan.base_url) && check_location(&work, &plan, plan.media) &&
            check_location(&work, &plan, plan.initialization) && check_location(&work, &plan, plan.index);
        for (int32_t i = 0; ok && i < plan.segment_count; ++i) {
            mpd_dash_location row = work.segments[i].resource;
            ok = row.length > 0 && check_location(&work, &plan, row);
        }
        if (ok)
            content_dash_plan(&work, &plan);
        if (ok && strstr(path, "hex-number-") && plan.segment_count >= 1) {
            mpd_dash_location first = work.segments[0].resource;
            const char *suffix = strstr(path, "-upper.mpd") ? "000059D7.m4s" : "000059d7.m4s";
            ok = ends_with(work.urls + first.offset, first.length, suffix);
        }

        if (ok && strstr(path, "/float_duration.mpd")) {
            ok = plan.segment_count == 3007 && plan.timescale == 1000000 &&
                work.segments[0].number == 0 && work.segments[0].duration == 2000000 &&
                work.segments[3006].number == 3006 && work.segments[3006].time == INT64_C(6012000000);
        }

        const bool compare_single = ok && plan.kind == MPD_DASH_ADDRESS_TEMPLATE &&
            (strstr(path, "timeline-32768.mpd") || strstr(path, "dynamic-timeline.mpd") || sliced_timeline);

        if (ok && sliced_timeline) {
            static const int64_t times[] = {5, 6, 7, 8, 10, 12, 14};
            ok = plan.segment_count == (int32_t)(sizeof times / sizeof times[0]);
            for (int32_t i = 0; ok && i < plan.segment_count; ++i)
                ok = work.segments[i].number == i + 2 && work.segments[i].time == times[i];
        }
        if (ok && strcmp(path, "synthetic/pattern-timeline.mpd") == 0) {
            static const int64_t times[] = {7, 10, 13, 15, 18, 21};
            static const int64_t durations[] = {3, 3, 2, 3, 3, 2};
            ok = plan.segment_count == (int32_t)(sizeof times / sizeof *times);
            for (int32_t i = 0; ok && i < plan.segment_count; ++i)
                ok = work.segments[i].number == i + 1 && work.segments[i].time == times[i] &&
                    work.segments[i].duration == durations[i];
        }

        const bool compare_alternative = ok && track == 0 && strstr(path, "multi_baseurl_template");
        if (ok && prepared && defaults.first == 0 && defaults.now_utc_ticks == 0 &&
            recipe.plan.run_count == 1 && work.run_capacity > 1 && track == document->track_count - 1 &&
            !compare_alternative) {
            // With no leading skip or clock, the recipe consumes the full staged window.
            // Its successful timing checks make its run coalescing identical to the staging pass.
            release_corpus_heap(work.runs);
            work.runs = &final_run;
            work.source_runs = NULL;
            work.run_capacity = 1;
        }
        if (ok && !check_recipe_template(snapshot, source, track, &defaults, &work, &plan, compare_single,
                has_cycles, &recipe, prepared)) {
            fprintf(stderr, "%s DASH template comparisons differ for track %d.\n", path, track);
            ok = false;
        }
        release_recipe_check(&recipe);

        if (ok && clock) {
            bool offset = strstr(path, "dynamic-offset") != NULL;
            int32_t count = offset ? 5 : 4;
            int64_t time = offset ? 22 : 15;
            ok = plan.segment_count == count && work.segments[0].number == 4 &&
                work.segments[0].time == time && work.segments[count - 1].number == count + 3;
            if (ok) {
                mpd_dash_location first = work.segments[0].resource, last = work.segments[count - 1].resource;
                ok = ends_with(work.urls + first.offset, first.length, offset ? "edge/seg-4.m4s" : "seg-4.m4s") &&
                    ends_with(work.urls + last.offset, last.length, offset ? "edge/seg-8.m4s" : "seg-7.m4s");
            }
        }

        if (ok && compare_alternative) {
            mpd_dash_plan_options alternative = defaults;
            alternative.alternative = 1;
            mpd_dash_track_plan other;
            status = plan_dash_track(snapshot, source, track, &alternative, &work, &list, &other);
            ok = status == 0 && check_location(&work, &other, other.base_url) &&
                ends_with(work.urls + other.base_url.offset, other.base_url.length, "second.example.com/base/");
        }
        if (ok && plan.kind == MPD_DASH_ADDRESS_LIST)
            ok = check_list_workspace(snapshot, source, track, &defaults, &work, &list, &plan);
        if (ok && sliced_list) {
            ok = plan.segment_count == 3 && work.segments[0].number == 2 &&
                work.segments[0].resource.flags == MPD_DASH_LOCATION_RANGE &&
                work.segments[0].resource.first_byte == 30 && work.segments[0].resource.last_byte == 39 &&
                work.segments[1].resource.flags == MPD_DASH_LOCATION_RANGE &&
                work.segments[1].resource.first_byte == 20 && work.segments[1].resource.last_byte == 29 &&
                work.segments[2].resource.flags == 0 &&
                ends_with(work.urls + work.segments[0].resource.offset, work.segments[0].resource.length,
                    "init.MP4");
        }

        if (!ok) {
            fprintf(stderr, "%s resolved DASH track %d failed (%d, kind %d).\n", path, track, status, plan.kind);
        } else {
            *segments_out += (uint64_t)plan.segment_count;
            *urls_out += (uint64_t)plan.url_bytes;
        }
    }

    release_corpus_heap(work.segments);
    release_corpus_heap(work.urls);
    release_corpus_heap(work.scratch);
    release_corpus_heap(work.parts);
    if (work.runs != &final_run)
        release_corpus_heap(work.runs);
    release_corpus_heap(list.references);
    release_corpus_heap(list.hash);
    return ok;
}

static bool check_stream_timeline(const char *path, const uint8_t *input, int32_t length,
    const mpd_dash_workspace *scratch, int32_t tracks, uint64_t expected_segments, uint64_t expected_urls)
{
    uint8_t compact[1024];
    if (api.dash_stream(input, length, 32767, compact, sizeof compact) != 0)
        return false;
    int32_t written = api.dash_stream(input, length, 32768, compact, sizeof compact);
    if (written <= 0 || written >= length)
        return false;

    uint64_t segments = 0, urls = 0;
    mpd_dash_snapshot snapshot;
    const uint64_t expected = content_fingerprint;
    content_fingerprint = content_seed;
    const bool equal = api.dash_snapshot(compact, written, INT32_MAX, scratch, NULL, &snapshot) == 0 &&
        snapshot.document.track_count == tracks && check_dash_ready(path, &snapshot, NULL, &segments, &urls) &&
        segments == expected_segments && urls == expected_urls && content_fingerprint == expected;
    content_fingerprint = expected;
    return equal;
}


static void set_dash_test_tokens(mpd_dash_workspace *work, int32_t capacity)
{
    release_corpus_heap(work->tokens);
    release_corpus_heap(work->names);
    work->token_capacity = capacity;
    work->tokens = array_malloc((size_t)capacity, sizeof(*work->tokens));
    work->names = array_malloc((size_t)capacity, sizeof(*work->names));
}

[[gnu::noinline]] static int32_t count_dash_buffered_tokens(const uint8_t *input, int32_t length)
{
    mpd_xml_token block[1024];
    int32_t resume = 0, total = 0;
    for (;;) {
        mpd_xml_progress progress = {0};
        const int32_t written = api.dash_scan(input, length, block, sizeof block / sizeof *block, resume, &progress);
        if (written >= 0)
            return written <= INT32_MAX - total ? total + written : 0;
        // The standalone lexer cannot count a DOCTYPE or resume within an oversized opening tag.
        if (written != -2 || progress.written <= 0 || progress.written > INT32_MAX - total ||
            progress.offset <= (resume & INT32_MAX) || progress.offset > length)
            return 0;
        total += progress.written;
        resume = progress.offset | INT32_MIN;
    }
}

static int32_t prepare_dash_buffered_workspace(const uint8_t *input, int32_t length, mpd_xml_name *nesting,
    mpd_dash_workspace *work)
{
    bench_phase("dash-clean");
    const int32_t clean_capacity = api.find_control(input, length) < length ? length : 0;
    *work = (mpd_dash_workspace){
        .nesting = nesting, .max_depth = max_depth, .scope_capacity = 8,
        .clean = array_malloc((size_t)clean_capacity, 1), .clean_capacity = clean_capacity
    };
    work->scope = array_malloc((size_t)work->scope_capacity, sizeof(*work->scope));
    set_dash_test_tokens(work, 32);
    bool count_tokens = clean_capacity == 0 && length > MPD_DASH_STREAM_MAX_INPUT;
    for (;;) {
        bench_phase("dash-read");
        mpd_dash_document required = {0};
        const int32_t status = api.dash_read(input, length, INT32_MAX, work, &required);
        bench_phase("dash-resize");
        if (status == 0 || (status == MPD_DASH_CAPACITY && required.track_count > 0)) {
            if (required.token_count > 0 && required.token_count < work->token_capacity)
                set_dash_test_tokens(work, required.token_count);
            work->track_capacity = required.track_count;
            work->tracks = array_malloc((size_t)work->track_capacity, sizeof(*work->tracks));
            return 0;
        }
        if (status != MPD_DASH_CAPACITY)
            return status;
        if (required.token_count > 0) {
            if (work->scope_capacity > INT32_MAX / 2)
                return status;
            release_corpus_heap(work->scope);
            work->scope_capacity *= 2;
            work->scope = array_malloc((size_t)work->scope_capacity, sizeof(*work->scope));
        } else {
            if (count_tokens) {
                count_tokens = false;
                bench_phase("dash-count-tokens");
                const int32_t tokens = count_dash_buffered_tokens(input, length);
                bench_phase("dash-resize");
                if (tokens > work->token_capacity) {
                    set_dash_test_tokens(work, tokens);
                    continue;
                }
            }
            if (work->token_capacity >= length || work->token_capacity > INT32_MAX / 2)
                return status;
            set_dash_test_tokens(work, work->token_capacity * 2);
        }
    }
}

static void free_dash_buffered_workspace(const mpd_dash_workspace *work)
{
    release_corpus_heap(work->tokens);
    release_corpus_heap(work->names);
    release_corpus_heap(work->scope);
    release_corpus_heap(work->tracks);
    release_corpus_heap(work->clean);
}

static bool check_native_dash(const char *path, const uint8_t *bytes, int32_t length, int32_t *projected, uint64_t *segments, uint64_t *urls)
{
    corpus_heap.phase = "dash-buffered-snapshot";
    mpd_xml_name nesting[max_depth];
    mpd_dash_workspace work;
    int32_t status = prepare_dash_buffered_workspace(bytes, length, nesting, &work);
    mpd_dash_snapshot snapshot = {0};
    if (status == 0) {
        status = api.dash_snapshot(bytes, length, INT32_MAX, &work, NULL, &snapshot);
        const mpd_dash_document doc = snapshot.document;
        if (status == 0 && (doc.source != (work.clean ? work.clean : bytes) || doc.root < 0 ||
            doc.root >= doc.token_count || doc.token_count > work.token_capacity || doc.track_count > work.track_capacity)) {
            status = MPD_DASH_INVALID;
        }
        const bool compare_stream = strstr(path, "/timeline-32768.mpd") != NULL;
        if (status == 0 && !compare_stream) {
            release_corpus_heap(work.scope);
            work.scope = NULL;
            work.scope_capacity = 0;
        }
        if (status == 0 && !check_dash_ready(path, &snapshot, NULL, segments, urls))
            status = MPD_DASH_INVALID;
        if (status == 0 && compare_stream &&
            !check_stream_timeline(path, bytes, length, &work, doc.track_count, *segments, *urls))
            status = MPD_DASH_INVALID;
    }
    *projected = snapshot.document.track_count;
    free_dash_buffered_workspace(&work);
    return status == 0;
}

static bool check_native_dash_file(const char *path, FILE *file, int32_t length, int32_t *projected,
    uint64_t *segments, uint64_t *urls)
{
    corpus_heap.phase = "dash-source-snapshot";
    fixture_file input = {.file = file};
    const mpd_dash_source source = {.read_at = read_fixture_at, .context = &input, .length = length};
    const int32_t xml_capacity = length <= MPD_DASH_STREAM_MAX_INPUT ? 0 : 65536;
    const int32_t run_capacity = xml_capacity ? 64 : 0;
    mpd_dash_source_workspace storage = {
        .stream = {
            .xml = array_malloc((size_t)xml_capacity, 1), .xml_capacity = xml_capacity,
            .runs = array_malloc((size_t)run_capacity, sizeof(mpd_dash_stream_list_run)),
            .run_capacity = run_capacity
        }
    };
    mpd_xml_name nesting[max_depth];
    int32_t capacity = 64, status;
    bool ok = false;
    do {
        mpd_dash_workspace parse = {
            .tokens = array_malloc((size_t)capacity, sizeof(*parse.tokens)),
            .names = array_malloc((size_t)capacity, sizeof(*parse.names)), .token_capacity = capacity,
            .nesting = nesting, .max_depth = max_depth,
            .scope = array_malloc((size_t)capacity, sizeof(*parse.scope)), .scope_capacity = capacity,
            .tracks = array_malloc((size_t)capacity, sizeof(*parse.tracks)), .track_capacity = capacity,
            .clean = storage.stream.xml, .clean_capacity = storage.stream.xml_capacity
        };
        mpd_dash_stream_snapshot snapshot = {0};
        status = api.dash_source_snapshot(&source, INT32_MAX, &storage, &parse, grow_dash_input, NULL, &snapshot);
        if (status == 0) {
            const mpd_dash_document *document = &snapshot.snapshot.document;
            const bool no_replay = snapshot.source.read_at && snapshot.run_count == 0;
            const bool valid_source = document->source == storage.stream.xml ||
                (!no_replay && document->source == storage.stream.input);
            if (no_replay && valid_source) {
                release_corpus_heap(storage.stream.input);
                storage.stream.input = NULL;
                storage.stream.input_capacity = 0;
            }
            const bool compare_stream = strstr(path, "/timeline-32768.mpd") != NULL;
            if (!compare_stream) {
                release_corpus_heap(parse.scope);
                parse.scope = NULL;
                parse.scope_capacity = 0;
            }
            const dash_source_plan ready = {.snapshot = &snapshot, .workspace = &storage};
            *projected = document->track_count;
            ok = valid_source &&
                document->root >= 0 && document->root < document->token_count &&
                document->token_count <= capacity && document->track_count <= capacity &&
                check_dash_ready(path, &snapshot.snapshot, &ready, segments, urls);
            if (ok && compare_stream) {
                corpus_heap.phase = "dash-stream-comparison";
                // Buffered planning leaves the complete original input intact.
                const uint8_t *original = storage.buffered && !snapshot.source.read_at &&
                    storage.buffered_length == length && storage.stream.input_capacity >= length ?
                    storage.stream.input : NULL;
                uint8_t *copy = NULL;
                if (!original) {
                    copy = array_malloc((size_t)length, 1);
                    original = copy;
                    ok = read_fixture_at(&input, 0, copy, length) == length;
                }
                ok = ok && check_stream_timeline(path, original, length, &parse, *projected, *segments, *urls);
                release_corpus_heap(copy);
            }
        }
        release_corpus_heap(parse.tokens);
        release_corpus_heap(parse.names);
        release_corpus_heap(parse.scope);
        release_corpus_heap(parse.tracks);
        if (status != MPD_DASH_CAPACITY)
            break;
        if (storage.buffered && storage.buffered_length == length && storage.stream.xml_capacity < length &&
            api.find_control(storage.stream.input, length) < length) {
            release_corpus_heap(storage.stream.xml);
            storage.stream.xml = array_malloc((size_t)length, 1);
            storage.stream.xml_capacity = length;
            continue;
        }
        if (capacity > length || capacity > INT32_MAX / 2)
            break;
        capacity *= 2;
    } while (true);

    release_corpus_heap(storage.stream.input);
    release_corpus_heap(storage.stream.xml);
    release_corpus_heap(storage.stream.runs);
    return ok;
}

static const uint8_t hls_base[] = "https://example.test/a/b/playlist.m3u8?token=t%2Fx#position";
enum { hls_base_length = sizeof hls_base - 1 };
static const mpd_hls_variable_options hls_fixture_variables = {
    .effective_url = hls_base, .effective_url_length = hls_base_length
};

static bool uses_hls_variables(const uint8_t *source, int32_t length)
{
    const uint8_t *end = source + length;
    for (const uint8_t *at = source; (at = mpd_find_either_byte(at, end, '#', '{')) < end; ++at) {
        if (*at == '#') {
            if (mpd_match_ascii_prefix(at, (size_t)(end - at), "#EXT-X-DEFINE:", 14, false))
                return true;
        } else if (end - at >= 2 && at[1] == '$') {
            return true;
        }
    }
    return false;
}

static mpd_hls_url_workspace master_test_urls(const mpd_hls_master_storage *size)
{
    return (mpd_hls_url_workspace){
        array_malloc((size_t)size->urls, sizeof(mpd_hls_resolved_url)), size->urls,
        array_malloc((size_t)size->text_bytes, 1), size->text_bytes
    };
}

typedef struct {
    uint8_t *actual, *expected;
    int32_t capacity;
} hls_test_url_buffers;

static void reserve_hls_test_urls(hls_test_url_buffers *buffers, int32_t length)
{
    const int32_t capacity = length == 0 ? 1 : length;
    if (capacity <= buffers->capacity)
        return;
    release_corpus_heap(buffers->actual);
    release_corpus_heap(buffers->expected);
    *buffers = (hls_test_url_buffers){
        .actual = array_malloc((size_t)capacity, 1),
        .expected = array_malloc((size_t)capacity, 1),
        .capacity = capacity
    };
}

static void free_hls_test_urls(const hls_test_url_buffers *buffers)
{
    release_corpus_heap(buffers->actual);
    release_corpus_heap(buffers->expected);
}

static void content_hls_track(const uint8_t *bytes, int32_t length, const mpd_hls_master_track *track)
{
    const hls_master_fields *fields = &track->attributes;
    CONTENT_INTEGERS(track->kind, fields->bandwidth, fields->average_bandwidth, fields->width,
        fields->height, fields->flags, fields->rendition_type);
    content_double(fields->frame_rate);
    for (size_t i = 0; i < sizeof fields->fields / sizeof *fields->fields; ++i) {
        const mpd_hls_line field = fields->fields[i];
        content_span(bytes, length, field.start, field.length);
    }
}

static bool check_master_result(const uint8_t *bytes, int32_t length, mpd_hls_master_storage size,
    mpd_hls_url_workspace urls, mpd_hls_streamed_master master, int32_t *projected, uint64_t *url_bytes)
{
    bool ok = master.document.playlist.source == bytes &&
        master.document.playlist.source_length == length && master.document.playlist.event_count == size.events &&
        master.document.playlist.track_count == size.tracks && master.document.url_count == size.urls &&
        master.document.url_bytes == size.text_bytes;
    CONTENT_INTEGERS(size.tracks, size.urls);
    hls_test_url_buffers buffers = {0};
    corpus_heap.phase = "hls-url-comparison";
    int32_t next_track = 0;
    for (int32_t i = 0; ok && i < size.urls; ++i) {
        const mpd_hls_resolved_url row = urls.rows[i];
        const int32_t stored = row.url.length < 0 ? ~row.url.length : row.url.length;
        if (row.url.start < 0 || row.url.start > size.text_bytes || stored > size.text_bytes - row.url.start) {
            ok = false;
            break;
        }
        const mpd_hls_live_text url = {urls.bytes + row.url.start, row.url.length};
        const int32_t full = api.hls_prefix_write(master.url_prefix, url, NULL, 0);
        if (full <= 0) {
            ok = false;
            break;
        }
        reserve_hls_test_urls(&buffers, full);
        ok = api.hls_prefix_write(master.url_prefix, url, buffers.actual, buffers.capacity) == full &&
            absolute_location(buffers.actual, buffers.capacity, 0, full);
        if (!ok)
            break;
        if (row.kind == MPD_HLS_URL_TRACK) {
            mpd_hls_master_track track;
            mpd_hls_event attributes;
            for (; next_track < row.source_index && next_track < size.tracks; ++next_track) {
                if (api.hls_master_track(&master, next_track, &attributes, &track) != 0 || track.uri.length != 0)
                    ok = false;
                else
                    content_hls_track(bytes, length, &track);
            }
            ok = ok && row.source_index == next_track && next_track < size.tracks &&
                api.hls_master_track(&master, next_track, &attributes, &track) == 0 &&
                track.event_index >= 0 && track.event_index < size.events && track.uri.length > 0 &&
                track.uri.start >= 0 && track.uri.start <= length && track.uri.length <= length - track.uri.start;
            if (ok) {
                const int32_t resolved = api.resolve_url(hls_base, hls_base_length, bytes + track.uri.start,
                    track.uri.length, MPD_URL_HLS, buffers.expected, buffers.capacity);
                ok = resolved == full && memcmp(buffers.expected, buffers.actual, (size_t)full) == 0;
                if (ok)
                    content_hls_track(bytes, length, &track);
            }
            ++next_track;
        } else {
            ok = row.source_index >= 0 && row.source_index < size.events;
        }
        if (ok) {
            content_integer((uint64_t)row.kind);
            content_text(buffers.actual, full);
            record_url(buffers.actual, full);
        }
    }
    for (; ok && next_track < size.tracks; ++next_track) {
        mpd_hls_master_track track;
        ok = api.hls_master_track(&master, next_track, NULL, &track) == 0 && track.uri.length == 0;
        if (ok)
            content_hls_track(bytes, length, &track);
    }
    if (ok) {
        *projected = size.tracks;
        *url_bytes = (uint64_t)size.text_bytes;
    }
    free_hls_test_urls(&buffers);
    return ok;
}

static bool check_native_master(const uint8_t *bytes, int32_t length, int32_t *projected, uint64_t *url_bytes)
{
    corpus_heap.phase = "hls-master";
    mpd_hls_master_storage size;
    if (api.hls_measure_master(bytes, length, hls_base, hls_base_length, &size) != 0)
        return false;
    mpd_hls_streamed_master_ref *tracks = array_malloc((size_t)size.tracks, sizeof *tracks);
    const mpd_hls_url_workspace urls = master_test_urls(&size);
    mpd_hls_streamed_master master;
    const int32_t status = api.hls_streamed_master(bytes, length, hls_base, hls_base_length,
        tracks, size.tracks, &urls, &master);
    const bool ok = status == 0 && check_master_result(bytes, length, size, urls, master, projected, url_bytes);
    release_corpus_heap(tracks);
    release_corpus_heap(urls.rows);
    release_corpus_heap(urls.bytes);
    return ok;
}

static bool same_hls_text(mpd_hls_live_text left, mpd_hls_live_text right)
{
    return left.length >= 0 && left.length == right.length &&
        (left.length == 0 || memcmp(left.bytes, right.bytes, (size_t)left.length) == 0);
}

static bool check_hls_content_url(mpd_hls_live_text left_prefix, mpd_hls_live_text left,
    mpd_hls_live_text right_prefix, mpd_hls_live_text right, hls_test_url_buffers *buffers)
{
    const int32_t length = api.hls_prefix_write(left_prefix, left, NULL, 0);
    if (length < 0 || length != api.hls_prefix_write(right_prefix, right, NULL, 0))
        return false;
    reserve_hls_test_urls(buffers, length);
    const bool equal = api.hls_prefix_write(left_prefix, left, buffers->actual, buffers->capacity) == length &&
        api.hls_prefix_write(right_prefix, right, buffers->expected, buffers->capacity) == length &&
        (length == 0 || !memcmp(buffers->actual, buffers->expected, (size_t)length));
    if (equal) {
        content_text(buffers->actual, length);
        record_url(buffers->actual, length);
    }
    return equal;
}

static bool read_hls_rows(const mpd_hls_compact_snapshot *view, const mpd_hls_compact_snapshot *baseline,
    bool part, int32_t index, mpd_hls_live_segment *row, mpd_hls_live_segment *old, hls_test_url_buffers *buffers)
{
    if (buffers->capacity) {
        const int32_t length = api.hls_write_row(view, part, index, row, buffers->actual, buffers->capacity);
        const int32_t expected = api.hls_write_row(baseline, part, index, old, buffers->expected, buffers->capacity);
        if (length != MPD_HLS_CAPACITY && expected != MPD_HLS_CAPACITY)
            return length >= 0 && length == expected;
    }
    const int32_t length = api.hls_write_row(view, part, index, NULL, NULL, 0);
    if (length < buffers->capacity || length != api.hls_write_row(baseline, part, index, NULL, NULL, 0))
        return false;
    reserve_hls_test_urls(buffers, length);
    return api.hls_write_row(view, part, index, row, buffers->actual, buffers->capacity) == length &&
        api.hls_write_row(baseline, part, index, old, buffers->expected, buffers->capacity) == length;
}

static bool check_compact_snapshot(const mpd_hls_compact_snapshot *baseline, const mpd_hls_compact_snapshot *view,
    hls_test_url_buffers *buffers)
{
    const mpd_hls_live_snapshot *actual = &view->media, *expected = &baseline->media;
    if (expected->segment_count != actual->segment_count || expected->part_count != actual->part_count ||
        expected->media_sequence != actual->media_sequence || expected->discontinuity_sequence != actual->discontinuity_sequence ||
        expected->skipped_segments != actual->skipped_segments ||
        expected->duration != actual->duration || expected->target_duration != actual->target_duration ||
        expected->part_target != actual->part_target || expected->hold_back != actual->hold_back ||
        expected->part_hold_back != actual->part_hold_back || expected->can_skip_until != actual->can_skip_until ||
        expected->flags != actual->flags || expected->map_count != actual->map_count ||
        expected->key_count != actual->key_count || expected->declaration_count != actual->declaration_count ||
        !same_hls_text(expected->playlist_type, actual->playlist_type) ||
        !same_hls_text(expected->removed_date_ranges, actual->removed_date_ranges))
        return false;
    CONTENT_INTEGERS(actual->segment_count, actual->part_count, actual->media_sequence,
        actual->discontinuity_sequence, actual->skipped_segments, actual->target_duration, actual->flags,
        actual->map_count, actual->key_count, actual->declaration_count);
    content_double(actual->duration);
    content_double(actual->part_target);
    content_double(actual->hold_back);
    content_double(actual->part_hold_back);
    content_double(actual->can_skip_until);
    content_text(actual->playlist_type.bytes, actual->playlist_type.length);
    content_text(actual->removed_date_ranges.bytes, actual->removed_date_ranges.length);
    for (int32_t part = 0; part <= 1; ++part) {
        const int32_t count = part ? expected->part_count : expected->segment_count;
        for (int32_t i = 0; i < count; ++i) {
            mpd_hls_live_segment row, old;
            if (!read_hls_rows(view, baseline, part != 0, i, &row, &old, buffers) || !same_hls_text(row.url, old.url) ||
                row.sequence != old.sequence || row.duration != old.duration || row.flags != old.flags ||
                row.program_date_time != old.program_date_time || row.discontinuity != old.discontinuity ||
                row.range.start != old.range.start || row.range.end != old.range.end ||
                row.map != old.map || row.key != old.key || row.part_index != old.part_index)
                return false;
            CONTENT_INTEGERS(row.sequence, row.flags, row.program_date_time, row.discontinuity,
                row.range.start, row.range.end, row.map, row.key, row.part_index);
            content_double(row.duration);
            content_text(row.url.bytes, row.url.length);
            record_url(row.url.bytes, row.url.length);
        }
    }
    const mpd_hls_live_text prefix = view->segments.prefix, expected_prefix = baseline->segments.prefix;
    for (int32_t i = 0; i < actual->map_count; ++i) {
        const mpd_hls_live_map a = actual->maps[i], b = expected->maps[i];
        if (!check_hls_content_url(prefix, a.url, expected_prefix, b.url, buffers) ||
            a.key != b.key || a.flags != b.flags || a.range.start != b.range.start || a.range.end != b.range.end)
            return false;
        CONTENT_INTEGERS(a.key, a.flags, a.range.start, a.range.end);
    }
    for (int32_t i = 0; i < actual->key_count; ++i) {
        const mpd_hls_live_key *a = actual->keys + i, *b = expected->keys + i;
        if (a->has_iv != b->has_iv || (a->has_iv && memcmp(a->iv, b->iv, sizeof a->iv) != 0))
            return false;
        content_integer((uint64_t)a->has_iv);
        if (a->has_iv)
            content_text(a->iv, sizeof a->iv);
        for (int32_t field = 0; field < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++field) {
            const bool equal = field == MPD_HLS_LIVE_KEY_URI
                ? check_hls_content_url(prefix, a->fields[field], expected_prefix, b->fields[field], buffers)
                : same_hls_text(a->fields[field], b->fields[field]);
            if (!equal)
                return false;
            if (field != MPD_HLS_LIVE_KEY_URI)
                content_text(a->fields[field].bytes, a->fields[field].length);
        }
    }
    for (int32_t i = 0; i < actual->declaration_count; ++i) {
        const mpd_hls_live_declaration *a = actual->declarations + i, *b = expected->declarations + i;
        if (a->kind != b->kind || a->last_msn != b->last_msn || a->last_part != b->last_part ||
            !check_hls_content_url(prefix, a->url, expected_prefix, b->url, buffers) ||
            !same_hls_text(a->attributes, b->attributes) || !same_hls_text(a->id, b->id))
            return false;
        CONTENT_INTEGERS(a->kind, a->last_msn, a->last_part);
        content_text(a->attributes.bytes, a->attributes.length);
        content_text(a->id.bytes, a->id.length);
    }
    return true;
}

static mpd_hls_compact_workspace media_test_workspace(const mpd_hls_media_storage *storage)
{
    const mpd_hls_media_capacity count = storage->rows;
    return (mpd_hls_compact_workspace){
        .media = {
            .maps = array_malloc((size_t)count.maps, sizeof(mpd_hls_live_map)), .map_capacity = count.maps,
            .keys = array_malloc((size_t)count.keys, sizeof(mpd_hls_live_key)), .key_capacity = count.keys,
            .declarations = array_malloc((size_t)count.declarations, sizeof(mpd_hls_live_declaration)),
            .declaration_capacity = count.declarations,
            .bytes = array_malloc((size_t)storage->text_bytes, 1), .byte_capacity = storage->text_bytes
        },
        .segments = {
            .urls = array_malloc((size_t)storage->segment_urls, sizeof(mpd_hls_line)),
            .runs = array_malloc((size_t)storage->segment_runs, sizeof(mpd_hls_compact_run)),
            .capacity = count.segments, .url_capacity = storage->segment_urls, .run_capacity = storage->segment_runs
        },
        .parts = {
            .urls = array_malloc((size_t)storage->part_urls, sizeof(mpd_hls_line)),
            .runs = array_malloc((size_t)storage->part_runs, sizeof(mpd_hls_compact_run)),
            .capacity = count.parts, .url_capacity = storage->part_urls,
            .run_capacity = storage->part_runs
        },
        .history = array_malloc((size_t)storage->history_spans, sizeof(mpd_hls_compact_span)),
        .history_capacity = storage->history_spans,
        .storage = storage
    };
}

static void free_media_workspace(mpd_hls_compact_workspace workspace)
{
    release_corpus_heap(workspace.history);
    release_corpus_heap(workspace.media.maps);
    release_corpus_heap(workspace.media.keys);
    release_corpus_heap(workspace.media.declarations);
    release_corpus_heap(workspace.media.bytes);
    release_corpus_heap(workspace.segments.urls);
    release_corpus_heap(workspace.segments.runs);
    release_corpus_heap(workspace.parts.urls);
    release_corpus_heap(workspace.parts.runs);
}

typedef struct {
    mpd_hls_compact_workspace seed, update;
    mpd_hls_compact_snapshot previous;
    mpd_hls_packed_media_storage updated_storage;
    mpd_hls_variable variables[4];
    mpd_hls_variable_workspace expansion;
    uint8_t expanded_line[512];
} hls_delta_case;

static mpd_hls_compact_workspace delta_media_workspace(const mpd_hls_media_storage *storage,
    const mpd_hls_compact_workspace *expansion)
{
    mpd_hls_compact_workspace workspace = media_test_workspace(storage);
    workspace.expansion = expansion->expansion;
    workspace.line = expansion->line;
    workspace.line_capacity = expansion->line_capacity;
    return workspace;
}

static int32_t prepare_hls_delta_seed(const char *path, const mpd_hls_compact_workspace *expansion,
    hls_delta_case *work)
{
    corpus_heap.phase = "hls-delta-seed";
    bench_phase("hls-delta-seed");
    int32_t previous_length;
    if (api.hls_prepare_source) {
        enum { window = 4096, retained = 8192, pending = 32 };
        fixture_file previous = {.file = open_fixture(path, &previous_length)};
        uint8_t *scratch = resize_corpus_heap(NULL, window + retained + pending, corpus_source);
        if (!scratch)
            fail("HLS source buffer allocation failed.");
        mpd_hls_seekable_source source = {
            .read_at = read_fixture_at, .context = &previous, .length = previous_length,
            .window = scratch, .window_capacity = window,
            .retained = scratch + window, .retained_capacity = retained,
            .pending = scratch + window + retained, .pending_capacity = pending
        };
#if defined(MPD_CORPUS_BENCH)
        if (sample_history)
            source.read_at = sample_history_at;
#endif
        mpd_hls_prepared_packed_media_source prepared;
#if defined(MPD_CORPUS_SAMPLER)
        history_api = "mpd_hls_prepare_packed_media_source_utf8";
#endif
        int32_t measured = api.hls_prepare_source(&source, hls_base, hls_base_length, &prepared);
        mpd_hls_source_variable_workspace variables = {0};
        if (measured == MPD_HLS_MEDIA_UNSUPPORTED && api.hls_prepare_context_source) {
            corpus_heap.phase = "hls-delta-context-seed";
            bench_phase("hls-delta-context-seed");
            enum { raw_block = 64 * 1024, expanded_block = 128 * 1024, definition_bytes = 2048, query_bytes = 2048 };
            release_corpus_heap(scratch);
            scratch = resize_corpus_heap(NULL, raw_block + retained + pending + expanded_block + definition_bytes +
                query_bytes, corpus_source);
            if (!scratch)
                fail("HLS source context buffer allocation failed.");
            source.window = scratch;
            source.window_capacity = raw_block;
            source.retained = scratch + raw_block;
            source.pending = source.retained + retained;
            variables.variables = *expansion->expansion;
            variables.block = source.pending + pending;
            variables.block_capacity = expanded_block;
            variables.definitions = variables.block + expanded_block;
            variables.definition_capacity = definition_bytes;
            variables.variables.query_values = variables.definitions + definition_bytes;
            variables.variables.query_capacity = query_bytes;
#if defined(MPD_CORPUS_SAMPLER)
            history_api = "mpd_hls_prepare_packed_media_source_with_context_utf8";
#endif
            measured = api.hls_prepare_context_source(&source, hls_base, hls_base_length, expansion->variables,
                &variables, &prepared);
        }
        int32_t status = measured;
        if (measured == 0) {
            work->seed = media_test_workspace(&prepared.storage.media);
#if defined(MPD_CORPUS_SAMPLER)
            history_api = variables.block ? "mpd_hls_read_prepared_packed_media_source_with_context_utf8"
                                          : "mpd_hls_read_prepared_packed_media_source_utf8";
#endif
            status = variables.block
                ? api.hls_read_context_source(&prepared, expansion->variables, &variables, &work->seed, &work->previous)
                : api.hls_read_source(&prepared, &work->seed, &work->previous);
            work->seed.storage = NULL;
        }
        fclose(previous.file);
        release_corpus_heap(scratch);
        if (measured != MPD_HLS_MEDIA_UNSUPPORTED && measured != MPD_HLS_CAPACITY)
            return status;
    }

    bench_phase("hls-history-full");
    uint8_t *previous = read_file(path, &previous_length);
    mpd_profile_work("history.full", previous_length);
    bench_phase("hls-delta-buffered-seed");
    mpd_hls_packed_media_storage seed_storage;
    int32_t status = api.hls_measure_packed(previous, previous_length, hls_base, hls_base_length,
        NULL, expansion, &seed_storage);
    if (status == 0) {
        work->seed = delta_media_workspace(&seed_storage.media, expansion);
        status = api.hls_packed_media(previous, previous_length, hls_base, hls_base_length,
            NULL, &work->seed, &seed_storage, &work->previous);
        work->seed.storage = NULL;
    }
    release_corpus_heap(previous);
    return status;
}

static int32_t prepare_hls_delta(const char *previous_path, const uint8_t *input, int32_t length,
    hls_delta_case *work)
{
    work->expansion = (mpd_hls_variable_workspace){
        .variables = work->variables, .variable_capacity = sizeof work->variables / sizeof *work->variables
    };
    const mpd_hls_compact_workspace expansion = {
        .expansion = &work->expansion, .line = work->expanded_line, .line_capacity = sizeof work->expanded_line
    };
    int32_t status = prepare_hls_delta_seed(previous_path, &expansion, work);
    if (status != 0)
        return status;

    corpus_heap.phase = "hls-delta-update";
    bench_phase("hls-delta-update");
    status = api.hls_measure_packed(input, length, hls_base, hls_base_length,
        &work->previous, &expansion, &work->updated_storage);
    if (status == 0)
        work->update = delta_media_workspace(&work->updated_storage.media, &expansion);
    return status;
}

static int32_t read_hls_delta(const uint8_t *input, int32_t length, const hls_delta_case *work,
    mpd_hls_compact_snapshot *view)
{
    return api.hls_packed_media(input, length, hls_base, hls_base_length, &work->previous,
        &work->update, &work->updated_storage, view);
}

static void free_hls_delta(const hls_delta_case *work)
{
    free_media_workspace(work->update);
    free_media_workspace(work->seed);
}

static bool check_native_media(const char *path, const uint8_t *bytes, int32_t length,
    int32_t *projected, uint64_t *segments, uint64_t *url_bytes)
{
    corpus_heap.phase = "hls-compact";
    mpd_hls_media_storage storage;
    if (api.hls_measure_media(bytes, length, hls_base, hls_base_length, &storage) != 0)
        return false;
    const mpd_hls_media_capacity count = storage.rows;
    const mpd_hls_compact_workspace compact = media_test_workspace(&storage);
    mpd_hls_compact_snapshot view;
    const int32_t status = api.hls_compact_media(bytes, length, hls_base, hls_base_length, NULL, &compact, &view);
    bool ok = status == 0 && view.media.segment_count <= count.segments && view.media.part_count <= count.parts &&
        view.media.map_count <= count.maps && view.media.key_count <= count.keys &&
        view.media.declaration_count <= count.declarations;
    if (ok) {
        *projected = view.media.segment_count + view.media.map_count;
        *segments = (uint64_t)*projected;
        *url_bytes = (uint64_t)(view.media.bytes_used - storage.segment_durations.bytes - storage.part_durations.bytes);
        mpd_hls_packed_media_storage size;
        const int32_t measured = api.hls_measure_packed(bytes, length, hls_base, hls_base_length, NULL, NULL, &size);
        if (measured == 0) {
            corpus_heap.phase = "hls-packed-comparison";
            const mpd_hls_compact_workspace packed = media_test_workspace(&size.media);
            mpd_hls_compact_snapshot packed_view;
            const int32_t result = api.hls_packed_media(bytes, length, hls_base, hls_base_length,
                NULL, &packed, &size, &packed_view);
            corpus_heap.phase = "hls-url-comparison";
            hls_test_url_buffers buffers = {0};
            ok = result == 0 && check_compact_snapshot(&view, &packed_view, &buffers);
            free_hls_test_urls(&buffers);
            free_media_workspace(packed);
        } else {
            corpus_heap.phase = "hls-url-comparison";
            hls_test_url_buffers buffers = {0};
            ok = measured == MPD_HLS_MEDIA_UNSUPPORTED && check_compact_snapshot(&view, &view, &buffers);
            free_hls_test_urls(&buffers);
        }
    }
    if (!ok)
        fprintf(stderr, "%s compact or packed media verification failed (%d).\n", path, status);
    free_media_workspace(compact);
    return ok;
}

typedef struct {
    mpd_hls_packed_media_storage storage;
    mpd_hls_compact_workspace workspace;
    mpd_hls_variable_workspace expansion;
    // The corpus bounds expanded event lines independently of manifest length.
    uint8_t line[4096];
} hls_defined_media;

static int32_t prepare_hls_defined_media(const uint8_t *source, int32_t length, hls_defined_media *work)
{
    mpd_hls_variable scratch[4];
    mpd_hls_expansion_requirements required;
    const int32_t inline_count = sizeof scratch / sizeof *scratch;
    int32_t status = api.hls_measure_expansion(source, length, &hls_fixture_variables, scratch, inline_count, &required);
    if (status == MPD_HLS_CAPACITY && required.variables > inline_count) {
        const int32_t count = required.variables;
        work->expansion.variables = array_malloc((size_t)count, sizeof(mpd_hls_variable));
        status = api.hls_measure_expansion(source, length, &hls_fixture_variables, work->expansion.variables,
            count, &required);
    }
    if (status != 0)
        return status;
    if (!work->expansion.variables)
        work->expansion.variables = array_malloc((size_t)required.variables, sizeof(mpd_hls_variable));
    work->expansion.variable_capacity = required.variables;
    work->expansion.query_values = array_malloc((size_t)required.query_bytes, 1);
    work->expansion.query_capacity = required.query_bytes;
    const mpd_hls_compact_workspace expansion = {
        .variables = &hls_fixture_variables, .expansion = &work->expansion,
        .line = work->line, .line_capacity = sizeof work->line
    };
    status = api.hls_measure_packed(source, length, hls_base, hls_base_length, NULL, &expansion, &work->storage);
    if (status == 0) {
        work->workspace = media_test_workspace(&work->storage.media);
        work->workspace.variables = expansion.variables;
        work->workspace.expansion = expansion.expansion;
        work->workspace.line = expansion.line;
        work->workspace.line_capacity = expansion.line_capacity;
    }
    return status;
}

static int32_t read_hls_defined_media(const uint8_t *source, int32_t length, const hls_defined_media *work,
    mpd_hls_compact_snapshot *view)
{
    return api.hls_packed_media(source, length, hls_base, hls_base_length, NULL, &work->workspace, &work->storage, view);
}

static void free_hls_defined_media(const hls_defined_media *work)
{
    free_media_workspace(work->workspace);
    release_corpus_heap(work->expansion.variables);
    release_corpus_heap(work->expansion.query_values);
}

static bool check_defined_media(const char *path, const uint8_t *bytes, int32_t length,
    int32_t *projected, uint64_t *segments, uint64_t *url_bytes)
{
    corpus_heap.phase = "hls-packed-context";
    hls_defined_media work = {0};
    mpd_hls_compact_snapshot view;
    int32_t status = prepare_hls_defined_media(bytes, length, &work);
    if (status == 0)
        status = read_hls_defined_media(bytes, length, &work, &view);
    bool ok = status == 0;
    if (ok) {
        corpus_heap.phase = "hls-url-comparison";
        hls_test_url_buffers buffers = {0};
        const mpd_hls_media_storage *storage = &work.storage.media;
        *projected = view.media.segment_count + view.media.map_count;
        *segments = (uint64_t)*projected;
        *url_bytes = (uint64_t)(view.media.bytes_used - storage->segment_durations.bytes - storage->part_durations.bytes);
        ok = check_compact_snapshot(&view, &view, &buffers);
        free_hls_test_urls(&buffers);
    }
    if (!ok)
        fprintf(stderr, "%s expanded packed media verification failed (%d).\n", path, status);
    free_hls_defined_media(&work);
    return ok;
}

static bool check_native_hls(const char *path, const uint8_t *bytes, int32_t length, int32_t *projected,
    uint64_t *segments, uint64_t *url_bytes)
{
    const int32_t kind = api.hls_classify(bytes, length, MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER);
    if ((kind & MPD_HLS_CLASSIFY_HEADER) == 0)
        return false;
    if (kind & MPD_HLS_CLASSIFY_MASTER)
        return check_native_master(bytes, length, projected, url_bytes);
    if (uses_hls_variables(bytes, length))
        return check_defined_media(path, bytes, length, projected, segments, url_bytes);
    return check_native_media(path, bytes, length, projected, segments, url_bytes);
}

static bool report_native_case(const char *path, bool dash, int32_t length, int32_t projected,
    uint64_t segments, uint64_t url_bytes, bool ok)
{
    printf("document,%s,%s,%d,%d,%llu,%llu,%016llx,%d\n", path, dash ? "DASH" : "HLS", length, projected,
        (unsigned long long)segments, (unsigned long long)url_bytes, (unsigned long long)content_fingerprint, ok);
    report_fixture_memory(path, dash, length);
    if (!ok)
        fprintf(stderr, "%s standalone document parse failed.\n", path);
    return ok;
}

static bool run_native_case(const char *path, const uint8_t *bytes, int32_t length, bool dash)
{
    int32_t projected = 0;
    uint64_t segments = 0, url_bytes = 0;
    bool ok = dash ? check_native_dash(path, bytes, length, &projected, &segments, &url_bytes) :
        check_native_hls(path, bytes, length, &projected, &segments, &url_bytes);
    return report_native_case(path, dash, length, projected, segments, url_bytes, ok);
}

static bool run_native_hls_delta(const char *path, const uint8_t *bytes, int32_t length, const char *previous_path)
{
    hls_delta_case work = {0};
    mpd_hls_compact_snapshot view;
    int32_t status = prepare_hls_delta(previous_path, bytes, length, &work);
    if (status == 0)
        status = read_hls_delta(bytes, length, &work, &view);

    int32_t projected = 0;
    uint64_t url_bytes = 0;
    bool ok = status == 0 && view.history_segments > 0 && view.history_segments == view.media.skipped_segments;
    if (ok) {
        corpus_heap.phase = "hls-url-comparison";
        hls_test_url_buffers buffers = {0};
        const mpd_hls_media_storage *storage = &work.updated_storage.media;
        projected = view.media.segment_count + view.media.map_count;
        url_bytes = (uint64_t)(view.media.bytes_used - storage->segment_durations.bytes - storage->part_durations.bytes);
        ok = check_compact_snapshot(&view, &view, &buffers);
        free_hls_test_urls(&buffers);
    }
    if (!ok)
        fprintf(stderr, "%s delta media verification failed (%d).\n", path, status);
    free_hls_delta(&work);
    return report_native_case(path, false, length, projected, (uint64_t)projected, url_bytes, ok);
}

static bool run_native_dash_file(const char *path, const char *name)
{
    int32_t length, projected = 0;
    FILE *file = open_fixture(name, &length);
    uint64_t segments = 0, url_bytes = 0;
    const bool ok = check_native_dash_file(path, file, length, &projected, &segments, &url_bytes);
    fclose(file);
    return report_native_case(path, true, length, projected, segments, url_bytes, ok);
}

static bool hls_context(void)
{
    static const char master[] = "#EXTM3U\n#EXT-X-DEFINE:NAME=\"lang\",VALUE=\"fr\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=200000\n{$lang}/master.m3u8\n";
    static const char media[] = "#EXTM3U\n#EXT-X-DEFINE:IMPORT=\"lang\"\n#EXT-X-DEFINE:QUERYPARAM=\"sig\"\n"
        "#EXTINF:4,\n{$lang}/seg.m4s?sig={$sig}\n";
    static const char url[] = "https://example.test/media.m3u8?sig=a%2Fb&sig=wrong#tail";
    static const char recursive[] = "#EXTM3U\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"{$y}\"\n{$x}/p.m3u8\n";
    static const char duplicate[] = "#EXTM3U\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"a\"\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"a\"\n";
    static const char undefined[] = "#EXTM3U\n{$x}/p.m3u8\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"a\"\n";
    uint8_t master_output[256], media_output[256], decoded_query[64];
    mpd_hls_variable imported[4], variables[4];
    mpd_hls_line lines[16];
    variable_token tokens[16];
    variable_edit_utf8 edits[16];
    mpd_hls_variable_workspace work = {
        .lines = lines, .line_capacity = 16, .tokens = tokens, .token_capacity = 16,
        .edits = edits, .edit_capacity = 16, .variables = imported, .variable_capacity = 4,
        .query_values = decoded_query, .query_capacity = 64, .expanded = master_output, .expanded_capacity = 256
    };
    mpd_hls_expansion result;
    bool ok = api.hls_expand((const uint8_t *)master, (int32_t)sizeof(master) - 1, NULL, &work, &result) == 0 &&
        result.variable_count == 1 && compare_bytes(result.source, result.source_length,
            "#EXTM3U\n#EXT-X-DEFINE:NAME=\"lang\",VALUE=\"fr\"\n#EXT-X-STREAM-INF:BANDWIDTH=200000\nfr/master.m3u8\n");
    const mpd_hls_variable_options options = {
        .effective_url = (const uint8_t *)url, .effective_url_length = (int32_t)sizeof(url) - 1,
        .master_variables = imported, .master_variable_count = 1
    };
    work.expanded = media_output;
    work.variables = variables;
    ok = ok && api.hls_expand((const uint8_t *)media, (int32_t)sizeof(media) - 1, &options, &work, &result) == 0 &&
        result.variable_count == 2 && compare_bytes(result.source, result.source_length,
            "#EXTM3U\n#EXT-X-DEFINE:IMPORT=\"lang\"\n#EXT-X-DEFINE:QUERYPARAM=\"sig\"\n#EXTINF:4,\nfr/seg.m4s?sig=a/b\n");
    ok = ok && api.hls_expand((const uint8_t *)recursive, (int32_t)sizeof(recursive) - 1, NULL, &work, &result) == 0 &&
        compare_bytes(result.source, result.source_length, "#EXTM3U\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"{$y}\"\n{$y}/p.m3u8\n");
    ok = ok && api.hls_expand((const uint8_t *)duplicate, (int32_t)sizeof(duplicate) - 1, NULL, &work, &result) < 0 &&
        api.hls_expand((const uint8_t *)undefined, (int32_t)sizeof(undefined) - 1, NULL, &work, &result) < 0;
    mpd_hls_variable_options limited = options;
    limited.max_expanded_bytes = 16;
    ok = ok && api.hls_expand((const uint8_t *)media, (int32_t)sizeof(media) - 1, &limited, &work, &result) ==
        MPD_HLS_EXPANDED_LIMIT;
    printf("context,synthetic/hls-variables,1,%d\n", ok);
    return ok;
}

static bool dash_names(void)
{
    static const char duplicate[] = "<MPD xmlns:x=\"urn:\xc3\xa9\" xmlns:y=\"urn:&#xE9;\">"
        "<Period x:a=\"1\" y:a=\"2\"/></MPD>";
    static const char wide_duplicate[] = "<MPD xmlns:x=\"urn:test\" xmlns:y=\"urn:test\"><Period "
        "a00=\"0\" a01=\"0\" a02=\"0\" a03=\"0\" a04=\"0\" a05=\"0\" a06=\"0\" a07=\"0\" a08=\"0\" a09=\"0\" "
        "a10=\"0\" a11=\"0\" a12=\"0\" a13=\"0\" a14=\"0\" a15=\"0\" a16=\"0\" x:s=\"1\" y:s=\"2\"/></MPD>";
    static const unsigned char dirty_invalid[] = "<MPD><Period title=\"\xc2\x01\xa0\"/></MPD>";
    static const unsigned char dirty_valid[] = "<MPD>\x01<Period/></MPD>";
    static const char cleaned[] = "<MPD><Period/></MPD>";
    static const char with_doctype[] = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<!DOCTYPE MPD SYSTEM 'ignored.dtd' [<!ENTITY alias 'unused'>]><MPD><Period/></MPD>";
    static const char bad_declaration[] = "<?xml version=\"1.1\"?><MPD/>";
    static const char late_doctype[] = "<MPD><!DOCTYPE MPD></MPD>";
    static const char entity[] = "<!DOCTYPE MPD [<!ENTITY alias 'no'>]><MPD>&alias;</MPD>";
    mpd_xml_token tokens[64];
    mpd_xml_resolved names[64];
    mpd_xml_name nesting[8];
    mpd_xml_binding scope[32];
    uint8_t clean[128];
    mpd_dash_workspace work = {
        .tokens = tokens, .names = names, .token_capacity = 64,
        .nesting = nesting, .max_depth = 8, .scope = scope, .scope_capacity = 32,
        .clean = clean, .clean_capacity = 128
    };
    mpd_dash_document result;
    bool ok = api.dash_read((const uint8_t *)duplicate, (int32_t)sizeof(duplicate) - 1, 16, &work, &result) ==
        MPD_DASH_DUPLICATE_ATTRIBUTE &&
        api.dash_read((const uint8_t *)wide_duplicate, (int32_t)sizeof(wide_duplicate) - 1, 16, &work, &result) ==
        MPD_DASH_DUPLICATE_ATTRIBUTE &&
        api.dash_read(dirty_invalid, (int32_t)sizeof(dirty_invalid) - 1, 16, &work, &result) == MPD_DASH_INVALID &&
        api.dash_read((const uint8_t *)with_doctype, (int32_t)sizeof(with_doctype) - 1, 16, &work, &result) == 0 &&
        api.dash_read((const uint8_t *)bad_declaration, (int32_t)sizeof(bad_declaration) - 1, 16, &work, &result) == MPD_DASH_INVALID &&
        api.dash_read((const uint8_t *)late_doctype, (int32_t)sizeof(late_doctype) - 1, 16, &work, &result) == MPD_DASH_INVALID &&
        api.dash_read((const uint8_t *)entity, (int32_t)sizeof(entity) - 1, 16, &work, &result) == MPD_DASH_INVALID &&
        api.dash_read(dirty_valid, (int32_t)sizeof dirty_valid - 1, 16, &work, &result) == 0 &&
        result.source == clean && result.source_length == (int32_t)sizeof cleaned - 1 &&
        !memcmp(clean, cleaned, sizeof cleaned - 1);
    printf("names,synthetic/dash-namespace-and-controls,1,%d\n", ok);
    return ok;
}

#include "dash-completeness.h"
#include "corpus-speed.h"

static uint64_t process_peak_bytes(void)
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS usage = {.cb = sizeof(usage)};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &usage, sizeof(usage)))
        fail("Cannot measure peak working set.");
    const uint64_t peak = usage.PeakWorkingSetSize;
#elif defined(__APPLE__)
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) != 0 || usage.ru_maxrss < 0)
        fail("Cannot measure peak resident set.");
    const uint64_t peak = (uint64_t)usage.ru_maxrss;
#else
    // VmHWM covers this address space. Linux getrusage can carry the launcher's peak across exec.
    FILE *status = fopen("/proc/self/status", "r");
    if (!status)
        fail("Cannot read the process memory status.");
    unsigned long long resident_kib = 0;
    char line[256];
    while (fgets(line, sizeof(line), status)) {
        if (sscanf(line, "VmHWM: %llu kB", &resident_kib) == 1)
            break;
    }
    if (fclose(status) != 0 || !resident_kib || resident_kib > UINT64_MAX / UINT64_C(1024))
        fail("Cannot measure peak resident set.");
    const uint64_t peak = (uint64_t)resident_kib * UINT64_C(1024);
#endif
    return peak;
}

static void report_process_memory(const test_path_char *path)
{
    const uint64_t peak = process_peak_bytes();
    FILE *csv = test_path_open(path, TEST_PATH("wb"));
    if (!csv)
        fail("Cannot open the process memory report.");
    const int written = fprintf(csv, "peak_process_resident_bytes\n%llu\n", (unsigned long long)peak);
    if (fclose(csv) != 0 || written < 0)
        fail("Cannot write the process memory report.");
}

static bool next_fixture(FILE *manifest, char *path, int capacity, char **file, char **previous, bool *dash)
{
    while (fgets(path, capacity, manifest)) {
        const size_t size = strcspn(path, "\r\n");
        if (!path[size] && !feof(manifest))
            fail("Fixture list entry is too long.");
        path[size] = '\0';
        if (size == 0)
            continue;
        char *separator = strchr(path, '\t');
        if (!separator || separator == path || separator[1] == '\0')
            fail("Expected fixture name and path separated by a tab.");
        *separator++ = '\0';
        *file = separator;
        char *history = strchr(separator, '\t');
        if (history) {
            *history++ = '\0';
            if (!*separator || !*history || strchr(history, '\t'))
                fail("Expected one previous path after the fixture path.");
        }
        *previous = history;
        const size_t length = strlen(path);
        *dash = length > 4 && strcmp(path + length - 4, ".mpd") == 0;
        if (*dash && history)
            fail("A previous playlist path is only supported for HLS.");
        return true;
    }
    return false;
}

#if defined(MPD_CORPUS_BENCH)
#include "corpus-profile.h"
#if defined(MPD_CORPUS_BATCH)
#include "corpus-batch.h"
#endif
#endif

int test_main(int argc, test_path_char **argv)
{
#if defined(MPD_CORPUS_BENCH)
    if (argc == 3 && !strcmp(argv[2], "--bindings")) {
        load_api(argv[1]);
        return write_bindings();
    }
    if (argc >= 3 && !strcmp(argv[2], "--bench"))
        return benchmark_fixture(argc, argv);
    const char *trace = getenv("MPD_CORPUS_URL_TRACE");
    if (trace && !(url_trace = fopen(trace, "wb")))
        fail("Cannot open URL trace.");
#if defined(MPD_CORPUS_BATCH)
    if (argc == 8 && !strcmp(argv[3], "--batch"))
        return benchmark_manifest_batch(argv);
#endif
#endif
    if (argc == 4 && (!test_path_compare(argv[3], TEST_PATH("--dash-completeness")) ||
        !test_path_compare(argv[3], TEST_PATH("--dash-declared")))) {
        load_api(argv[1]);
        return completeness_corpus(argv[2], !test_path_compare(argv[3], TEST_PATH("--dash-completeness")));
    }
    const bool measure_process = argc == 7 && !test_path_compare(argv[5], TEST_PATH("--process-memory-csv"));
    const bool measure_memory = (argc == 5 || measure_process) && !test_path_compare(argv[3], TEST_PATH("--memory-csv"));
    const bool measure_speed_csv = argc == 5 && !test_path_compare(argv[3], TEST_PATH("--speed-csv"));
    if (argc != 3 && !measure_memory && !measure_speed_csv) {
        fprintf(stderr, "Syntax: utf8-corpus candidate-library corpus-list.txt "
            "[--dash-completeness|--dash-declared|--speed-csv path|--memory-csv path [--process-memory-csv path]]\n");
        return EXIT_FAILURE;
    }
    load_api(argv[1]);
    FILE *manifest = test_path_open(argv[2], TEST_PATH("rb"));
    if (!manifest)
        fail("Cannot open the fixture list.");
    corpus_heap.tracking = measure_memory || measure_speed_csv;
    if (measure_memory) {
        corpus_heap.csv = test_path_open(argv[4], TEST_PATH("wb"));
        if (!corpus_heap.csv)
            fail("Cannot open the fixture memory report.");
        fputs("fixture,format,input_bytes,peak_tracked_heap_bytes,peak_source_buffer_bytes,"
            "peak_other_tracked_heap_bytes,heap_growth_calls,peak_phase\n", corpus_heap.csv);
    }
    FILE *speed_csv = NULL;
    if (measure_speed_csv) {
        speed_csv = test_path_open(argv[4], TEST_PATH("wb"));
        if (!speed_csv)
            fail("Cannot open the fixture speed report.");
        fputs("fixture,format,input_bytes,workload,samples,iterations,median_ns,min_ns,max_ns,"
            "parse_source_bytes,parse_workspace_bytes\n", speed_csv);
    } else {
        puts("document,fixture,format,input_bytes,projected,segments,url_bytes,content_fingerprint,passed");
    }
    char path[2048];
    int cases = 0;
    bool equal = true;
    char *separator, *previous_path;
    bool dash;
    while (next_fixture(manifest, path, sizeof(path), &separator, &previous_path, &dash)) {
        begin_fixture_memory();
#if defined(MPD_CORPUS_BENCH)
        if (!dash)
            record_hls_fixture(path);
#endif
        content_fingerprint = content_seed;
        if (dash && api.dash_source_snapshot && !speed_csv) {
            equal = run_native_dash_file(path, separator) && equal;
        } else {
            int32_t bytes = 0;
            const uint8_t *value = read_file(separator, &bytes);
            if (speed_csv) {
                const corpus_speed_fixture fixture = {
                    .name = path, .input = value, .length = bytes, .dash = dash, .previous_path = previous_path
                };
                measure_fixture_speed(speed_csv, &fixture);
            } else if (previous_path) {
                equal = run_native_hls_delta(path, value, bytes, previous_path) && equal;
            } else {
                equal = run_native_case(path, value, bytes, dash) && equal;
            }
            release_corpus_heap((void *)value);
        }
        if (corpus_heap.live[corpus_source] || corpus_heap.live[corpus_work])
            fail("Fixture left tracked buffers allocated.");
        ++cases;
    }
    const bool read_failed = ferror(manifest) != 0;
    if (fclose(manifest) != 0 || read_failed)
        fail("Cannot read the fixture list.");
    if (!cases)
        fail("The fixture list is empty.");
    if (speed_csv) {
        const bool write_failed = ferror(speed_csv) != 0;
        if (fclose(speed_csv) != 0 || write_failed)
            fail("Cannot write the fixture speed report.");
        fprintf(stderr, "%d fixtures timed.\n", cases);
        return EXIT_SUCCESS;
    }
    if (corpus_heap.csv) {
        const bool write_failed = ferror(corpus_heap.csv) != 0;
        if (fclose(corpus_heap.csv) != 0 || write_failed)
            fail("Cannot write the fixture memory report.");
        corpus_heap.csv = NULL;
    }
#if defined(MPD_CORPUS_BENCH)
    if (url_trace && fclose(url_trace) != 0)
        fail("Cannot finish HLS URL trace.");
    url_trace = NULL;
#endif
    equal = invalid_utf8() && equal;
    equal = hls_context() && equal;
    equal = hls_test_expansion_measure(api.hls_measure_expansion, api.hls_expand) && equal;
    equal = hls_test_prefix_playback(api.hls_compact_media, api.hls_write_row,
        api.hls_streamed_master, api.hls_prefix_write) && equal;
    equal = dash_names() && equal;
    equal = dash_live_cases(api.candidate) && equal;
    equal = mpd_test_hls_live(api.hls_compact_media, api.hls_write_row, api.hls_prefix_write) && equal;
    equal = guard_bounds() && equal;
    if (measure_process)
        report_process_memory(argv[6]);
    fprintf(stderr, "%d fixtures checked.\n", cases);
    return equal ? EXIT_SUCCESS : EXIT_FAILURE;
}
