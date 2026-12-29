#ifndef MPD_CORPUS_WORK_H
#define MPD_CORPUS_WORK_H

// A separate process counts one parse. Keys use addresses from that process
// only. Convert to module offsets after the parse, outside the hot path.
typedef struct {
    const char *phase, *operation;
    uintptr_t caller, function;
    size_t path;
    uint64_t count, bytes;
} work_site;

static work_site sites[16384];
static bool counting;
static struct {
    uintptr_t callee, caller;
    size_t path;
} work_stack[512];
static size_t work_depth;
static bool in_search;
static size_t search_bytes;

static inline size_t add_work(const char *operation, uintptr_t caller, uintptr_t function, size_t bytes)
{
    const char *phase = atomic_load_explicit(&sample_phase, memory_order_relaxed);
    const size_t path = work_depth ? work_stack[work_depth - 1].path : 0;
    const size_t size = sizeof(sites) / sizeof(*sites);
    size_t index = ((uintptr_t)phase ^ (uintptr_t)operation ^ (caller >> 2) ^ (function >> 4) ^ path) % size;
    for (size_t probes = 0; probes < size; ++probes, index = (index + 1) % size) {
        work_site *slot = &sites[index];
        if (!slot->count)
            *slot = (work_site){phase, operation, caller, function, path, 0, 0};
        if (slot->phase == phase && slot->operation == operation &&
            slot->caller == caller && slot->function == function && slot->path == path) {
            ++slot->count;
            slot->bytes += bytes;
            return index + 1;
        }
    }
    fail("Too many native work sites.");
    return 0;
}

// Searches do not nest. Group existing probes here to keep the compiler's
// inlining decisions and the measured call paths in the library unchanged.
static void delimiter_work(const char *event, uintptr_t pc, size_t bytes)
{
    if (!strcmp(event, "search")) {
        if (in_search)
            fail("Nested delimiter search.");
        in_search = true;
        search_bytes = 0;
        return;
    }
    if (!in_search)
        fail("Missing delimiter search.");
    if (!strcmp(event, "vector")) {
        search_bytes += bytes;
    } else if (!strcmp(event, "first") || !strcmp(event, "second") ||
               !strcmp(event, "miss") || !strcmp(event, "final_miss")) {
        if (search_bytes)
            add_work(search_bytes == 16 ? "delimiter.depth1" : search_bytes == 32 ? "delimiter.depth2" :
                     search_bytes == 48 ? "delimiter.depth3" : search_bytes == 64 ? "delimiter.depth4" :
                     "delimiter.longer", pc, 0, search_bytes);
        in_search = false;
    }
}

[[gnu::noinline]] void mpd_corpus_work(const char *operation, size_t bytes)
{
    if (!counting)
        return;
    const uintptr_t pc = (uintptr_t)__builtin_return_address(0) - 1;
    add_work(operation, pc, 0, bytes);
    if (!strncmp(operation, "delimiter.", 10))
        delimiter_work(operation + 10, pc, bytes);
}

void mpd_corpus_transfer(const char *operation, size_t bytes, const void *from)
{
    if (counting) {
        // Updating the counter table itself may emit a bulk store.
        counting = false;
        const uintptr_t pc = (uintptr_t)from - 1;
        add_work(operation, pc, 0, bytes);
        add_work(bytes == 0 ? "size.empty" : bytes < 16 ? "size.small" :
                 bytes < 64 ? "size.medium" : bytes < 256 ? "size.large" : "size.bulk", pc, 0, bytes);
        counting = true;
    }
}

void __cyg_profile_func_enter(void *callee, void *from)
{
    if (!counting)
        return;
    if (work_depth == sizeof(work_stack) / sizeof(*work_stack))
        fail("Native work stack full.");
    // Path identifiers are local to one process. A call slot points to the
    // enclosing call slot, so a hot counter need only retain one identifier.
    const size_t path = add_work("call", (uintptr_t)from - 1, (uintptr_t)callee, 0);
    work_stack[work_depth++] = (typeof(work_stack[0])){(uintptr_t)callee, (uintptr_t)from - 1, path};
}

void __cyg_profile_func_exit(void *callee, void *from)
{
    if (!counting)
        return;
    if (!work_depth || work_stack[work_depth - 1].callee != (uintptr_t)callee ||
        work_stack[work_depth - 1].caller != (uintptr_t)from - 1)
        fail("Unbalanced native work stack.");
    --work_depth;
}

static void write_work(void)
{
    if (in_search)
        fail("Unclosed delimiter search.");
    if (work_depth)
        fail("Unclosed native call.");
    for (size_t i = 0; i < sizeof(sites) / sizeof(*sites); ++i) {
        const work_site *s = &sites[i];
        if (!s->count)
            continue;
        Dl_info caller, target;
        if (!s->phase) {
            fprintf(stderr, "Missing phase for %s at %p\n", s->operation, (void *)s->caller);
            fail("Unassigned work counter.");
        }
        if (!dladdr((void *)s->caller, &caller) ||
            (s->function && !dladdr((void *)s->function, &target)))
            fail("Unmapped work counter.");
        printf("work\t%s\t%s\t%s\t%lx\t%s\t%lx\t%zu\t%zu\t%llu\t%llu\n",
            s->phase, s->operation, caller.dli_fname, (unsigned long)(s->caller - (uintptr_t)caller.dli_fbase),
            s->function ? target.dli_fname : "",
            s->function ? (unsigned long)(s->function - (uintptr_t)target.dli_fbase) : 0,
            i + 1, s->path,
            (unsigned long long)s->count, (unsigned long long)s->bytes);
    }
}
#endif
