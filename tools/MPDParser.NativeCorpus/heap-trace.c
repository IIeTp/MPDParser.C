// Separate driver for the lifetime of each tracked source and workspace allocation.
// The parser and the drivers used for timing, RSS and peak measurements stay unchanged.
#include <dlfcn.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include "corpus-memory.h"

static struct {
    void *function;
    uintptr_t caller;
} heap_stack[256];
static size_t heap_depth;

[[gnu::no_instrument_function]]
void __cyg_profile_func_enter(void *callee, void *from)
{
    if (heap_depth == sizeof heap_stack / sizeof *heap_stack)
        abort();
    heap_stack[heap_depth].function = callee;
    heap_stack[heap_depth++].caller = (uintptr_t)from - 1;
}

[[gnu::no_instrument_function]]
void __cyg_profile_func_exit(void *callee, void *from)
{
    (void)from;
    if (!heap_depth || heap_stack[--heap_depth].function != callee)
        abort();
}

[[gnu::no_instrument_function]]
static void record_heap(enum corpus_heap_kind kind, uintptr_t previous, uintptr_t current, size_t bytes)
{
    Dl_info driver;
    if (heap_depth < 2 || !dladdr((void *)record_heap, &driver))
        abort();
    // Addresses are transient keys for the reader. Saved tables use sequential block numbers.
    printf("heap\t%s\t%s\t%" PRIxPTR "\t%" PRIxPTR "\t%zu", corpus_heap.phase,
        kind == corpus_source ? "source" : "workspace", previous, current, bytes);
    for (size_t i = 1; i < heap_depth; ++i) {
        const uintptr_t pc = heap_stack[i].caller;
        Dl_info module;
        if (!dladdr((void *)pc, &module))
            abort();
        if (driver.dli_fbase == module.dli_fbase)
            printf("\t%" PRIxPTR, pc - (uintptr_t)driver.dli_fbase);
        else
            fputs("\texternal", stdout);
    }
    putchar('\n');
}

static void *trace_resize(void *address, size_t bytes, enum corpus_heap_kind kind)
{
    const uintptr_t previous = (uintptr_t)address;
    void *next = resize_corpus_heap(address, bytes, kind);
    if (next && corpus_heap.tracking && !corpus_heap.csv)
        record_heap(kind, previous, (uintptr_t)next, bytes);
    return next;
}

static void trace_release(void *address)
{
    if (address && corpus_heap.tracking && !corpus_heap.csv) {
        const corpus_heap_block *block = (const corpus_heap_block *)address - 1;
        record_heap(block->info.kind, (uintptr_t)address, 0, block->info.bytes);
    }
    release_corpus_heap(address);
}

#define resize_corpus_heap trace_resize
#define release_corpus_heap trace_release
#define MPD_CORPUS_HEAP
static void trace_media_api(void);
#undef _DEFAULT_SOURCE
#include "utf8-corpus.c"
#include "hls-url-packed.h"

// Inspect completed snapshots while their plans and allocated buffers are still live.
static void trace_slots(const void *p, size_t width, int32_t capacity, int32_t used)
{
    printf("\t%" PRIxPTR "\t%zu\t%d\t%d", (uintptr_t)p, width, capacity, used);
}

static void trace_media_rows(const mpd_hls_compact_rows_buffer *buffer, const mpd_hls_compact_rows *rows)
{
    if ((rows->urls && rows->urls != buffer->urls) || rows->runs != buffer->runs)
        fail("Unexpected compact row storage.");
    trace_slots(buffer->urls, sizeof *buffer->urls, buffer->url_capacity, rows->urls ? rows->count : 0);
    trace_slots(buffer->runs, sizeof *buffer->runs, buffer->run_capacity, rows->run_count);
}

static void trace_packed_urls(const mpd_hls_compact_rows *rows, const mpd_hls_packed_url_storage *plan,
    int32_t offset)
{
    if (hls_rows_packed(rows) != (plan && plan->bytes))
        fail("Packed URL ownership differs from its storage plan.");
    if (!plan || !plan->bytes)
        return;
    hls_packed_header h;
    uint8_t *layout, *body;
    if (rows->shared_url.length != offset || !hls_packed_open(rows, &h, &layout, &body) ||
        h.count != rows->count || plan->header_bytes != hls_packed_header_size(&h) ||
        plan->header_bytes > (int32_t)sizeof plan->header || plan->bytes - plan->header_bytes != h.body ||
        memcmp(rows->text + offset, plan->header, (size_t)plan->header_bytes))
        fail("Packed URL header differs from its storage plan.");
    const bool affix = h.mode == hls_packed_affixes;
    const bool periodic = h.token_flags & hls_packed_periodic_head;
    const int32_t token = affix ? h.affix_token_bytes : h.unit;
    const int32_t index = h.unit < 0 ? hls_packed_index_bytes(h.unit, h.count) : 0;
    const int32_t anchors = h.unit == hls_packed_end8 ? hls_packed_anchor_bytes(h.count) : 0;
    const int32_t period = periodic ? hls_packed_periodic_prefix_period(&h) : hls_packed_split_period(h.unit);
    const int32_t table = periodic ? hls_packed_periodic_prefix_bytes(&h) :
        period * (int32_t)sizeof(uint32_t) + ((h.token_flags & hls_packed_split_left_literals) ? h.periodic_prefix : 0);
    const size_t rules = affix ? 0 : h.head * sizeof(mpd_url_numeric_rule) + (h.head + 1) * sizeof(uint16_t);
    const int32_t literals = affix ? h.head + h.tail + h.affix_token_prefix : h.tail;
    const char *mode = affix ? "affix" : h.mode == hls_packed_numeric ? "numeric" :
        (h.token_flags & hls_packed_token_raw_tail) ? "reference" : "token";
    const char *scheme = h.unit >= 0 ? "fixed" : h.unit == hls_packed_end8 ? "end8" :
        h.unit == hls_packed_end16 ? "end16" : h.unit == hls_packed_end32 ? "end32" : "cycle";
    const char *alphabet = !token ? "none" : (h.token_flags & hls_packed_base64url) ? "base64url" : "hex";
    printf("\t%s\t%s\t%s\t%d\t%zu\t%d\t%zu\t%d\t%d\t%d\t%d\t%d",
        mode, scheme, alphabet, period, sizeof h, literals, rules, table, h.body, index - anchors, anchors, token);
}

static int32_t trace_snapshot(int32_t status, const char *reader, const mpd_hls_compact_workspace *work,
    const mpd_hls_packed_media_storage *packed, const mpd_hls_compact_snapshot *view)
{
    if (status != 0)
        return status;
    const mpd_hls_media_storage *plan = packed ? &packed->media : work->storage;
    const mpd_hls_live_workspace *media = &work->media;
    const mpd_hls_live_snapshot *result = &view->media;
    if (!plan || plan->text_bytes != media->byte_capacity || plan->rows.maps != media->map_capacity ||
        plan->rows.keys != media->key_capacity || plan->rows.declarations != media->declaration_capacity ||
        plan->segment_urls != work->segments.url_capacity || plan->part_urls != work->parts.url_capacity ||
        plan->segment_runs != work->segments.run_capacity || plan->part_runs != work->parts.run_capacity ||
        plan->history_spans != work->history_capacity || plan->rows.segments != work->segments.capacity ||
        plan->rows.parts != work->parts.capacity || view->segments.count > work->segments.capacity ||
        view->parts.count > work->parts.capacity)
        fail("HLS workspace differs from its storage plan.");
    if (result->maps != media->maps || result->keys != media->keys || result->declarations != media->declarations ||
        ((view->history_count || view->part_history_count) && view->history != work->history) ||
        view->segments.text_length != result->bytes_used || view->parts.text_length != result->bytes_used ||
        view->segments.text != media->bytes || view->parts.text != media->bytes)
        fail("Unexpected HLS result buffers.");
    printf("media\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d", reader, corpus_heap.phase,
        view->segments.count, view->parts.count, packed ? packed->segments.bytes : 0,
        packed ? packed->segments.header_bytes : 0, packed ? packed->parts.bytes : 0,
        packed ? packed->parts.header_bytes : 0, plan->segment_durations.bytes, plan->part_durations.bytes,
        view->segments.duration_offset_plus_one, view->parts.duration_offset_plus_one);
    trace_slots(media->maps, sizeof *media->maps, media->map_capacity, result->map_count);
    trace_slots(media->keys, sizeof *media->keys, media->key_capacity, result->key_count);
    trace_slots(media->declarations, sizeof *media->declarations, media->declaration_capacity, result->declaration_count);
    trace_slots(media->bytes, 1, media->byte_capacity, result->bytes_used);
    trace_media_rows(&work->segments, &view->segments);
    trace_media_rows(&work->parts, &view->parts);
    trace_slots(work->history, sizeof *work->history, work->history_capacity, view->history_count + view->part_history_count);
    trace_packed_urls(&view->segments, packed ? &packed->segments : NULL, 0);
    trace_packed_urls(&view->parts, packed ? &packed->parts : NULL, packed ? packed->segments.bytes : 0);
    putchar('\n');
    return status;
}

static typeof(api.hls_compact_media) read_ordinary;
static typeof(api.hls_packed_media) read_packed;
static typeof(api.hls_read_source) read_source;
static typeof(api.hls_read_context_source) read_context;

static int32_t trace_ordinary(const uint8_t *source, int32_t length, const uint8_t *url, int32_t url_length,
    const mpd_hls_compact_snapshot *previous, const mpd_hls_compact_workspace *work, mpd_hls_compact_snapshot *view)
{
    int32_t status = read_ordinary(source, length, url, url_length, previous, work, view);
    return trace_snapshot(status, "compact", work, NULL, view);
}

static int32_t trace_packed(const uint8_t *source, int32_t length, const uint8_t *url, int32_t url_length,
    const mpd_hls_compact_snapshot *previous, const mpd_hls_compact_workspace *work,
    const mpd_hls_packed_media_storage *plan, mpd_hls_compact_snapshot *view)
{
    int32_t status = read_packed(source, length, url, url_length, previous, work, plan, view);
    return trace_snapshot(status, "packed", work, plan, view);
}

static int32_t trace_source(const mpd_hls_prepared_packed_media_source *source,
    const mpd_hls_compact_workspace *work, mpd_hls_compact_snapshot *view)
{
    int32_t status = read_source(source, work, view);
    return trace_snapshot(status, "prepared", work, &source->storage, view);
}

static int32_t trace_context(const mpd_hls_prepared_packed_media_source *source,
    const mpd_hls_variable_options *options, const mpd_hls_source_variable_workspace *expansion,
    const mpd_hls_compact_workspace *work, mpd_hls_compact_snapshot *view)
{
    int32_t status = read_context(source, options, expansion, work, view);
    return trace_snapshot(status, "prepared_context", work, &source->storage, view);
}

static void trace_media_api(void)
{
    read_ordinary = api.hls_compact_media;
    read_packed = api.hls_packed_media;
    read_source = api.hls_read_source;
    read_context = api.hls_read_context_source;
    api.hls_compact_media = trace_ordinary;
    api.hls_packed_media = trace_packed;
    if (read_source)
        api.hls_read_source = trace_source;
    if (read_context)
        api.hls_read_context_source = trace_context;
}
