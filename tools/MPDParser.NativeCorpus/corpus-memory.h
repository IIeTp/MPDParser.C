#ifndef MPD_CORPUS_MEMORY_H
#define MPD_CORPUS_MEMORY_H

enum corpus_heap_kind { corpus_source, corpus_work, corpus_heap_kinds };

typedef union {
    max_align_t alignment;
    struct {
        size_t bytes;
        enum corpus_heap_kind kind;
    } info;
} corpus_heap_block;

static struct {
    FILE *csv;
    bool tracking;
    size_t live[corpus_heap_kinds];
    size_t peak[corpus_heap_kinds];
    size_t peak_total, growth_calls;
    const char *phase, *peak_phase;
} corpus_heap;

static void *resize_corpus_heap(void *address, size_t bytes, enum corpus_heap_kind kind)
{
    if (!corpus_heap.tracking)
        return realloc(address, bytes);
    if (bytes > SIZE_MAX - sizeof(corpus_heap_block))
        return NULL;

    corpus_heap_block *old = address ? (corpus_heap_block *)address - 1 : NULL;
    const size_t previous = old ? old->info.bytes : 0;
    corpus_heap_block *block = realloc(old, sizeof(*block) + bytes);
    if (!block)
        return NULL;

    block->info.bytes = bytes;
    block->info.kind = kind;
    corpus_heap.live[kind] = corpus_heap.live[kind] - previous + bytes;
    if (corpus_heap.live[kind] > corpus_heap.peak[kind])
        corpus_heap.peak[kind] = corpus_heap.live[kind];
    const size_t active = corpus_heap.live[corpus_source] + corpus_heap.live[corpus_work];
    if (active > corpus_heap.peak_total) {
        corpus_heap.peak_total = active;
        corpus_heap.peak_phase = corpus_heap.phase;
    }
    ++corpus_heap.growth_calls;
    return block + 1;
}

static void release_corpus_heap(void *address)
{
    if (!address)
        return;
    if (!corpus_heap.tracking) {
        free(address);
        return;
    }
    corpus_heap_block *block = (corpus_heap_block *)address - 1;
    corpus_heap.live[block->info.kind] -= block->info.bytes;
    free(block);
}

static void begin_fixture_memory(void)
{
    corpus_heap.peak[corpus_source] = 0;
    corpus_heap.peak[corpus_work] = 0;
    corpus_heap.peak_total = 0;
    corpus_heap.growth_calls = 0;
    corpus_heap.phase = "read-input";
    corpus_heap.peak_phase = corpus_heap.phase;
}

static void report_fixture_memory(const char *path, bool dash, int32_t length)
{
    FILE *csv = corpus_heap.csv;
    if (!csv)
        return;

    fputc('"', csv);
    for (const char *character = path; *character; ++character) {
        if (*character == '"')
            fputc('"', csv);
        fputc((unsigned char)*character, csv);
    }
    fprintf(csv, "\",%s,%d,%zu,%zu,%zu,%zu,%s\n", dash ? "DASH" : "HLS", length,
        corpus_heap.peak_total, corpus_heap.peak[corpus_source], corpus_heap.peak[corpus_work],
        corpus_heap.growth_calls, corpus_heap.peak_phase);
}

#endif
