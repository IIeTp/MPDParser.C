#ifndef MPD_CORPUS_PROFILE_H
#define MPD_CORPUS_PROFILE_H

// Linux-only driver for the native comparison tools. The public corpus CLI
// and its CSV formats remain identical without MPD_CORPUS_BENCH.
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>

static_assert(ATOMIC_POINTER_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2);
static struct {
    _Atomic(uintptr_t) pc;
    _Atomic(const char *) phase;
    _Atomic(const char *) operation;
    _Atomic(uintptr_t) origin;
#if defined(MPD_CORPUS_SAMPLER)
    _Atomic(uintptr_t) return_pc;
    _Atomic(const char *) history_api;
    _Atomic(uintptr_t) history_return;
#endif
} samples[4096];
static volatile sig_atomic_t collected, in_batch;
static bool prepared, sample_cpu, interleave;
static uint64_t target_ns;
#ifndef MPD_BENCH_BATCH_NS
#define MPD_BENCH_BATCH_NS corpus_speed_batch_ns
#endif
#ifndef MPD_RETRY_BATCHES
#define MPD_RETRY_BATCHES corpus_speed_samples
#endif
static_assert(MPD_RETRY_BATCHES >= corpus_speed_samples && MPD_RETRY_BATCHES % 2 == 1);
static int batch_count;
static const char *workload_name;
#if defined(MPD_CORPUS_WORK)
#include "corpus-work.h"
#endif

#if defined(MPD_CORPUS_SAMPLER)
#if defined(__x86_64__)
#if defined(MPD_FRAME_RULES)
#include MPD_FRAME_RULES
#include "corpus-frames.h"
#endif

// The profiler supplies only leaf ranges whose unwind table puts the return
// address at [RSP] throughout. Check the actual loader binding in this process.
static const char *const transfer_names[] = {"memcpy", "memmove", "memset"};
enum { transfer_count = sizeof(transfer_names) / sizeof(*transfer_names), transfer_ranges = 2 * transfer_count };
static _Atomic(uintptr_t) transfer_start[transfer_ranges], transfer_end[transfer_ranges];

static void prepare_transfers(void)
{
    for (size_t i = 0; i < transfer_count; ++i) {
        char key[64];
        snprintf(key, sizeof key, "MPD_SAMPLE_%s", transfer_names[i]);
        const char *range = getenv(key);
        if (!range)
            continue;
        unsigned long start, end, shared_start, shared_end;
        void *entry = dlsym(RTLD_DEFAULT, transfer_names[i]);
        Dl_info module;
        const int fields = sscanf(range, "%lx-%lx:%lx-%lx", &start, &end, &shared_start, &shared_end);
        if ((fields != 2 && fields != 4) || start >= end ||
            !entry || !dladdr(entry, &module) || (uintptr_t)entry - (uintptr_t)module.dli_fbase != start)
            fail("Sampled transfer range does not match the loader.");
        const uintptr_t base = (uintptr_t)module.dli_fbase;
        if (end > UINTPTR_MAX - base)
            fail("Sampled transfer range overflows.");
        atomic_store(&transfer_start[i], (uintptr_t)entry);
        atomic_store(&transfer_end[i], base + end);
        if (fields == 4) {
            if (shared_start >= shared_end || (shared_start < end && shared_end > start) ||
                shared_end > UINTPTR_MAX - base)
                fail("Invalid shared transfer range.");
            atomic_store(&transfer_start[transfer_count + i], base + shared_start);
            atomic_store(&transfer_end[transfer_count + i], base + shared_end);
        }
    }
}
#endif

// Only the separate sampling executable wraps calls from the corpus driver.
// The PC inside libc remains the sampled leaf. Keep the public operation and
// the originating driver instruction even for a stripped internal function.
static _Atomic(const char *) active_operation;
static _Atomic(uintptr_t) active_origin;

#define SAMPLE_ENTER(name) do { \
    const uintptr_t pc = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)) - 1; \
    atomic_store_explicit(&active_origin, pc, memory_order_relaxed); \
    atomic_store_explicit(&active_operation, #name, memory_order_release); \
} while (0)
#define SAMPLE_LEAVE() atomic_store_explicit(&active_operation, NULL, memory_order_release)
#define SAMPLE_CALL(type, name, args, values) \
    extern type __real_ ## name args; \
    [[gnu::noinline]] type __wrap_ ## name args \
    { \
        SAMPLE_ENTER(name); \
        type result = __real_ ## name values; \
        SAMPLE_LEAVE(); \
        return result; \
    }

SAMPLE_CALL(void *, malloc, (size_t size), (size))
SAMPLE_CALL(void *, calloc, (size_t n, size_t width), (n, width))
SAMPLE_CALL(void *, realloc, (void *ptr, size_t size), (ptr, size))
SAMPLE_CALL(FILE *, fopen, (const char *name, const char *mode), (name, mode))
SAMPLE_CALL(int, fclose, (FILE *file), (file))
SAMPLE_CALL(size_t, fread, (void *ptr, size_t width, size_t n, FILE *file), (ptr, width, n, file))
SAMPLE_CALL(int, fseek, (FILE *file, long offset, int mode), (file, offset, mode))

extern void __real_free(void *ptr);
[[gnu::noinline]] void __wrap_free(void *ptr)
{
    SAMPLE_ENTER(free);
    __real_free(ptr);
    SAMPLE_LEAVE();
}
#undef SAMPLE_ENTER
#undef SAMPLE_LEAVE
#undef SAMPLE_CALL
#endif

// The dynamic linker may select a CPU-specific implementation without a
// public symbol. Keep aliases together and resolve their bounds separately.
static int write_bindings(void)
{
    const char *const names[] = {
        "memcpy", "memmove", "memset", "memcmp", "memchr", "strlen", "strchr", "strcmp", "strncmp",
        "malloc", "realloc", "calloc", "free", "fopen", "fclose", "fread", "fseek", "ftell", "read"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        void *address = dlsym(RTLD_DEFAULT, names[i]);
        Dl_info info;
        if (address && dladdr(address, &info))
            printf("%s\t%lx\t%s\n", info.dli_fname,
                (unsigned long)((uintptr_t)address - (uintptr_t)info.dli_fbase), names[i]);
    }
    return fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void collect_pc(int signal_number, siginfo_t *info, void *context)
{
    (void)signal_number;
    (void)info;
    const ucontext_t *frame = context;
#if defined(__x86_64__)
    const uintptr_t pc = (uintptr_t)frame->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
    const uintptr_t pc = frame->uc_mcontext.pc;
#else
#error "Unsupported Linux profiling architecture"
#endif
    const sig_atomic_t index = collected;
    if (index < (sig_atomic_t)(sizeof(samples) / sizeof(*samples))) {
        atomic_store_explicit(&samples[index].pc, pc, memory_order_relaxed);
        const char *phase = atomic_load_explicit(&sample_phase, memory_order_relaxed);
#if defined(MPD_CORPUS_SAMPLER)
        if (!inside_batch)
            phase = "outside-batch";
        else
            ++in_batch;
#if defined(__x86_64__)
#if defined(MPD_FRAME_RULES)
        const uintptr_t parent = parser_return(pc, (uintptr_t)frame->uc_mcontext.gregs[REG_RSP]);
        atomic_store_explicit(&samples[index].return_pc, parent, memory_order_relaxed);
#endif
        for (size_t i = 0; i < transfer_ranges; ++i) {
            if (pc >= atomic_load_explicit(&transfer_start[i], memory_order_relaxed) &&
                pc < atomic_load_explicit(&transfer_end[i], memory_order_relaxed)) {
                uintptr_t ret;
                __builtin_memcpy(&ret, (const void *)frame->uc_mcontext.gregs[REG_RSP], sizeof ret);
                atomic_store_explicit(&samples[index].return_pc, ret, memory_order_relaxed);
                break;
            }
        }
#endif
        const char *operation = atomic_load_explicit(&active_operation, memory_order_acquire);
        atomic_store_explicit(&samples[index].history_api,
            atomic_load_explicit(&history_api, memory_order_relaxed), memory_order_relaxed);
        atomic_store_explicit(&samples[index].history_return,
            atomic_load_explicit(&history_return, memory_order_relaxed), memory_order_relaxed);
        if (operation) {
            atomic_store_explicit(&samples[index].origin,
                atomic_load_explicit(&active_origin, memory_order_relaxed), memory_order_relaxed);
            atomic_store_explicit(&samples[index].operation, operation, memory_order_relaxed);
        }
#endif
        atomic_store_explicit(&samples[index].phase, phase, memory_order_relaxed);
        collected = index + 1;
    }
}

static void sampling(bool enabled)
{
    struct itimerval timer = {0};
    if (enabled) {
#if defined(MPD_CORPUS_SAMPLER) && defined(__x86_64__)
        prepare_transfers();
#endif
        struct sigaction action = {.sa_sigaction = collect_pc, .sa_flags = SA_SIGINFO | SA_RESTART};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGPROF, &action, NULL) != 0)
            fail("Cannot install the CPU sampler.");
        timer.it_interval.tv_usec = timer.it_value.tv_usec = 997;
    }
    if (setitimer(ITIMER_PROF, &timer, NULL) != 0)
        fail("Cannot change the CPU timer.");
}

static void write_samples(void)
{
    if (in_batch < 32 || (size_t)collected == sizeof(samples) / sizeof(*samples))
        fail("Insufficient sampling coverage or sample buffer full.");
    Dl_info driver;
    if (!dladdr((void *)write_samples, &driver))
        fail("Missing driver module.");
#if defined(MPD_CORPUS_SAMPLER)
    Dl_info parser;
    if (!dladdr((void *)api.dash_snapshot, &parser))
        fail("Missing parser module.");
#endif
    for (sig_atomic_t i = 0; i < collected; ++i) {
        const uintptr_t pc = atomic_load(&samples[i].pc);
        const char *operation = atomic_load(&samples[i].operation);
        const uintptr_t origin = atomic_load(&samples[i].origin);
        Dl_info caller;
        if (operation && (!dladdr((void *)origin, &caller) || caller.dli_fbase != driver.dli_fbase))
            fail("Sampled library call did not originate in the driver.");
        Dl_info module;
        const bool known = dladdr((void *)pc, &module) != 0;
#if defined(MPD_CORPUS_SAMPLER)
        const uintptr_t ret = atomic_load(&samples[i].return_pc);
        const char *owner = "";
        unsigned long offset = 0;
        if (ret && dladdr((void *)(ret - 1), &caller)) {
            if (caller.dli_fbase == parser.dli_fbase)
                owner = "parser";
            else if (caller.dli_fbase == driver.dli_fbase)
                owner = "driver";
            if (*owner)
                offset = (unsigned long)(ret - (uintptr_t)caller.dli_fbase);
        }
        const char *phase = atomic_load(&samples[i].phase);
        const char *request = "";
        unsigned long callback_offset = 0;
        if (!strcmp(phase, "hls-history-read") || !strcmp(phase, "hls-history-seek-read")) {
            const uintptr_t callback = atomic_load(&samples[i].history_return);
            request = atomic_load(&samples[i].history_api);
            if (!request || !callback || !dladdr((void *)(callback - 1), &caller) ||
                caller.dli_fbase != parser.dli_fbase)
                fail("Missing parser history request.");
            callback_offset = (unsigned long)(callback - (uintptr_t)parser.dli_fbase);
        }
        printf("pc\t%s\t%s\t%lx\t%s\t%lx\t%s\t%lx\t%s\t%lx\n", phase,
            known ? module.dli_fname : "unknown", (unsigned long)(pc - (known ? (uintptr_t)module.dli_fbase : 0)),
            operation ? operation : "", operation ? (unsigned long)(origin - (uintptr_t)driver.dli_fbase) : 0ul,
            owner, offset, request, callback_offset);
#else
        printf("pc\t%s\t%s\t%lx\t%s\t%lx\n", atomic_load(&samples[i].phase),
            known ? module.dli_fname : "unknown", (unsigned long)(pc - (known ? (uintptr_t)module.dli_fbase : 0)),
            operation ? operation : "", operation ? (unsigned long)(origin - (uintptr_t)driver.dli_fbase) : 0ul);
#endif
    }
}

static uint64_t thread_time(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0)
        fail("Cannot read the thread clock.");
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
}

[[maybe_unused]] static int32_t bench_snapshot(const corpus_speed_fixture *fixture, const void *unused)
{
    (void)unused;
    measure_fixture_speed(NULL, fixture);
    return 0;
}

[[maybe_unused]] static void bench_run(const corpus_speed_fixture *fixture, corpus_speed_parse parse, const void *workspace)
{
    // Calibrate outside the sampled interval and keep every raw pair.
    int32_t iterations = 1;
    for (;;) {
        const uint64_t start = thread_time();
        time_speed_batch(fixture, "warmup", parse, workspace, iterations);
        const uint64_t elapsed = thread_time() - start;
        if (elapsed >= target_ns / 4 || iterations >= corpus_speed_max_iterations / 4) {
            uint64_t estimate = (target_ns * (uint64_t)iterations + elapsed - 1) / (elapsed ? elapsed : 1);
            iterations = estimate > corpus_speed_max_iterations ? corpus_speed_max_iterations : (int32_t)estimate;
            break;
        }
        iterations *= 2;
    }
    if (sample_cpu)
        sampling(true);
    uint64_t wall[MPD_RETRY_BATCHES], cpu[MPD_RETRY_BATCHES];
    if (interleave && (puts("ready") < 0 || fflush(stdout)))
        fail("Cannot signal a calibrated batch.");
    for (int i = 0; i < batch_count; ++i) {
        // The parent runs A, B and the second A on the same core. Neither
        // blocking on the pipe nor reporting the pair enters the clocks.
        if (interleave && getchar() != 'x')
            fail("Missing interleaved batch request.");
        const uint64_t start = thread_time();
        wall[i] = time_speed_batch(fixture, "benchmark", parse, workspace, iterations);
        cpu[i] = thread_time() - start;
        if (interleave && (printf("batch\t%s\t%d\t%llu\t%llu\n", workload_name, iterations,
                (unsigned long long)wall[i], (unsigned long long)cpu[i]) < 0 || fflush(stdout)))
            fail("Cannot write an interleaved batch.");
    }
    if (interleave)
        return;
    if (sample_cpu) {
        // Linux may coalesce profiling ticks. Require actual observations,
        // independent of the estimated length of the calibration batch.
        const uint64_t start = thread_time();
        while (in_batch < 32 && thread_time() - start < UINT64_C(1000000000))
            time_speed_batch(fixture, "sampling", parse, workspace, iterations);
        sampling(false);
    }
    for (int i = 0; i < batch_count; ++i)
        printf("batch\t%s\t%d\t%llu\t%llu\n", workload_name, iterations,
            (unsigned long long)wall[i], (unsigned long long)cpu[i]);
    if (sample_cpu)
        write_samples();
}

static void bench_read(const corpus_speed_fixture *fixture, const char *workload,
    corpus_speed_parse parse, const void *workspace)
{
    workload_name = workload;
#if defined(MPD_CORPUS_WORK)
    // Both counter passes execute the same parse once. The prepared pass
    // excludes setup, history preparation and workspace release.
    if (prepared)
        counting = true;
#else
    if (prepared) {
        bench_run(fixture, parse, workspace);
        return;
    }
#endif
    require_speed_status(fixture, workload, parse(fixture, workspace));
#if defined(MPD_CORPUS_WORK)
    if (prepared)
        counting = false;
#endif
    if (corpus_heap.tracking)
        printf("retained\t%s\t%zu\t%zu\n", workload, corpus_heap.live[corpus_source], corpus_heap.live[corpus_work]);
}

static int benchmark_fixture(int argc, char **argv)
{
    // library --bench action boundary storage fixture input [history]
    if (argc != 8 && argc != 9)
        fail("Expected action, boundary, storage, fixture, input and optional history.");
    const bool memory = !strcmp(argv[3], "memory");
    sample_cpu = !strcmp(argv[3], "sample");
#if !defined(MPD_CORPUS_SAMPLER)
    if (sample_cpu)
        fail("Sampling requires the separate sampling executable.");
#endif
    const bool longer = !strcmp(argv[3], "long") || !strcmp(argv[3], "interleave-long");
    batch_count = longer ? MPD_RETRY_BATCHES : corpus_speed_samples;
    interleave = !strcmp(argv[3], "interleave") || !strcmp(argv[3], "interleave-long");
#if defined(MPD_CORPUS_WORK)
    const bool work = !strcmp(argv[3], "work");
    if (!work)
        fail("The counting build cannot measure speed.");
#else
    if (!memory && !sample_cpu && !longer && !interleave && strcmp(argv[3], "time"))
        fail("Invalid benchmark action.");
#endif
    prepared = !strcmp(argv[4], "prepared");
    sample_history = sample_cpu && !prepared;
    bench_packed = !strcmp(argv[5], "packed");
    if ((!prepared && strcmp(argv[4], "snapshot")) || (!bench_packed && strcmp(argv[5], "ordinary"))
        || (memory && prepared))
        fail("Invalid benchmark boundary or storage.");
    target_ns = sample_cpu ? 5000000 : (longer ? 3 : 1) * MPD_BENCH_BATCH_NS;
    load_api(argv[1]);
#if defined(MPD_CORPUS_HEAP)
    if (memory)
        trace_media_api();
#endif
#if defined(MPD_FRAME_RULES) && defined(__x86_64__)
    Dl_info parser;
    if (!dladdr((void *)api.dash_snapshot, &parser))
        fail("Missing parser module for stack sampling.");
    atomic_store(&frame_base, (uintptr_t)parser.dli_fbase);
    atomic_store(&frame_limit, (uintptr_t)__builtin_frame_address(0));
#endif
    corpus_heap.tracking = memory;
    begin_fixture_memory();
    const size_t length = strlen(argv[6]);
    int32_t bytes;
    uint8_t *input = read_file(argv[7], &bytes);
    const corpus_speed_fixture fixture = {
        .name = argv[6], .input = input, .length = bytes,
        .dash = length > 4 && !strcmp(argv[6] + length - 4, ".mpd"), .previous_path = argv[8]
    };
#if defined(MPD_CORPUS_WORK)
    counting = !prepared;
    measure_fixture_speed(NULL, &fixture);
    counting = false;
    write_work();
#else
    if (memory || prepared)
        measure_fixture_speed(NULL, &fixture);
    else
        bench_run(&fixture, bench_snapshot, NULL);
#endif
    release_corpus_heap(input);
    if (corpus_heap.live[corpus_source] || corpus_heap.live[corpus_work])
        fail("Benchmark left tracked buffers allocated.");
    if (memory) {
        printf("peak\t%zu\t%zu\t%zu\t%zu\t%s\n", corpus_heap.peak_total, corpus_heap.peak[corpus_source],
            corpus_heap.peak[corpus_work], corpus_heap.growth_calls, corpus_heap.peak_phase);
        printf("rss\t%llu\n", (unsigned long long)process_peak_bytes());
    }
    return fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
#endif
