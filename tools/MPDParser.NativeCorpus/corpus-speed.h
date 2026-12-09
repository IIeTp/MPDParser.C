#ifndef MPD_CORPUS_SPEED_H
#define MPD_CORPUS_SPEED_H

typedef struct {
    const char *name;
    const uint8_t *input;
    int32_t length;
    bool dash;
    const char *previous_path;
} corpus_speed_fixture;

typedef int32_t (*corpus_speed_parse)(const corpus_speed_fixture *fixture, const void *workspace);

enum {
    corpus_speed_warmups = 3,
    corpus_speed_samples = 7,
    corpus_speed_batch_ns = 10000000,
    corpus_speed_max_iterations = 1048576
};

static uint64_t speed_timestamp(void)
{
#if defined(_WIN32)
    LARGE_INTEGER ticks;
    if (!QueryPerformanceCounter(&ticks))
        fail("Cannot read the performance counter.");
    return (uint64_t)ticks.QuadPart;
#else
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0)
        fail("Cannot read the monotonic clock.");
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
#endif
}

static double speed_ns_per_tick(void)
{
#if defined(_WIN32)
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
        fail("Cannot read the performance counter frequency.");
    return 1000000000.0 / (double)frequency.QuadPart;
#else
    return 1;
#endif
}

static void require_speed_status(const corpus_speed_fixture *fixture, const char *operation, int32_t status)
{
    if (status != 0) {
        fprintf(stderr, "%s: %s failed (%d).\n", fixture->name, operation, status);
        exit(EXIT_FAILURE);
    }
}

static uint64_t time_speed_batch(const corpus_speed_fixture *fixture, const char *operation,
    corpus_speed_parse parse, const void *workspace, int32_t iterations)
{
    const uint64_t start = speed_timestamp();
    for (int32_t i = 0; i < iterations; ++i)
        require_speed_status(fixture, operation, parse(fixture, workspace));
    const uint64_t end = speed_timestamp();
    if (end < start)
        fail("The monotonic clock moved backwards.");
    return end - start;
}

static int compare_speed_samples(const void *left, const void *right)
{
    const double a = *(const double *)left, b = *(const double *)right;
    return (a > b) - (a < b);
}

static void write_speed_fixture_name(FILE *csv, const char *name)
{
    fputc('"', csv);
    for (; *name; ++name) {
        if (*name == '"')
            fputc('"', csv);
        fputc(*name, csv);
    }
    fputc('"', csv);
}

static void measure_speed(FILE *csv, const corpus_speed_fixture *fixture, const char *workload,
    corpus_speed_parse parse, const void *workspace)
{
    for (int32_t i = 0; i < corpus_speed_warmups; ++i)
        require_speed_status(fixture, workload, parse(fixture, workspace));

    const size_t parse_source_bytes = corpus_heap.live[corpus_source];
    const size_t parse_workspace_bytes = corpus_heap.live[corpus_work];
    // Batch short parses so each reported sample spans many timer ticks.
    const double ns_per_tick = speed_ns_per_tick();
    int32_t iterations = 1;
    while ((double)time_speed_batch(fixture, workload, parse, workspace, iterations) * ns_per_tick <
        corpus_speed_batch_ns && iterations < corpus_speed_max_iterations)
        iterations *= 2;

    double samples[corpus_speed_samples];
    for (int32_t sample = 0; sample < corpus_speed_samples; ++sample) {
        const uint64_t ticks = time_speed_batch(fixture, workload, parse, workspace, iterations);
        if (ticks == 0)
            fail("A speed sample did not advance the monotonic clock.");
        samples[sample] = (double)ticks * ns_per_tick / iterations;
    }
    qsort(samples, corpus_speed_samples, sizeof(samples[0]), compare_speed_samples);
    write_speed_fixture_name(csv, fixture->name);
    fprintf(csv, ",%s,%d,%s,%d,%d,%.3f,%.3f,%.3f,%zu,%zu\n", fixture->dash ? "DASH" : "HLS",
        fixture->length, workload, corpus_speed_samples, iterations, samples[corpus_speed_samples / 2],
        samples[0], samples[corpus_speed_samples - 1], parse_source_bytes, parse_workspace_bytes);
}

static int32_t speed_dash_snapshot(const corpus_speed_fixture *fixture, const void *workspace)
{
    mpd_dash_snapshot snapshot;
    return api.dash_snapshot(fixture->input, fixture->length, INT32_MAX, workspace, NULL, &snapshot);
}

static void measure_dash_speed(FILE *csv, const corpus_speed_fixture *fixture)
{
    mpd_xml_name nesting[max_depth];
    mpd_dash_workspace work;
    const int32_t status = prepare_dash_buffered_workspace(fixture->input, fixture->length, nesting, &work);
    require_speed_status(fixture, "dash_snapshot sizing", status);
    measure_speed(csv, fixture, "dash_snapshot", speed_dash_snapshot, &work);
    free_dash_buffered_workspace(&work);
}

typedef struct {
    mpd_hls_streamed_master_ref *tracks;
    int32_t track_capacity;
    mpd_hls_url_workspace urls;
} speed_master_workspace;

static int32_t speed_hls_master(const corpus_speed_fixture *fixture, const void *workspace)
{
    const speed_master_workspace *work = workspace;
    mpd_hls_streamed_master master;
    return api.hls_streamed_master(fixture->input, fixture->length, hls_base, hls_base_length,
        work->tracks, work->track_capacity, &work->urls, &master);
}

static void measure_master_speed(FILE *csv, const corpus_speed_fixture *fixture)
{
    mpd_hls_master_storage size;
    const int32_t status = api.hls_measure_master(fixture->input, fixture->length, hls_base, hls_base_length, &size);
    require_speed_status(fixture, "hls_measure_master", status);
    const speed_master_workspace work = {
        .tracks = array_malloc((size_t)size.tracks, sizeof(mpd_hls_streamed_master_ref)),
        .track_capacity = size.tracks, .urls = master_test_urls(&size)
    };
    measure_speed(csv, fixture, "hls_streamed_master", speed_hls_master, &work);
    release_corpus_heap(work.tracks);
    release_corpus_heap(work.urls.rows);
    release_corpus_heap(work.urls.bytes);
}

static int32_t speed_hls_media(const corpus_speed_fixture *fixture, const void *workspace)
{
    mpd_hls_compact_snapshot snapshot;
    return api.hls_compact_media(fixture->input, fixture->length, hls_base, hls_base_length, NULL, workspace, &snapshot);
}

static void measure_media_speed(FILE *csv, const corpus_speed_fixture *fixture)
{
    mpd_hls_media_storage size;
    const int32_t status = api.hls_measure_media(fixture->input, fixture->length, hls_base, hls_base_length, &size);
    require_speed_status(fixture, "hls_measure_media", status);
    const mpd_hls_compact_workspace workspace = media_test_workspace(&size);
    measure_speed(csv, fixture, "hls_compact_media", speed_hls_media, &workspace);
    free_media_workspace(workspace);
}

static int32_t speed_hls_defined_media(const corpus_speed_fixture *fixture, const void *workspace)
{
    mpd_hls_compact_snapshot snapshot;
    return read_hls_defined_media(fixture->input, fixture->length, workspace, &snapshot);
}

static void measure_defined_media_speed(FILE *csv, const corpus_speed_fixture *fixture)
{
    hls_defined_media work = {0};
    const int32_t status = prepare_hls_defined_media(fixture->input, fixture->length, &work);
    require_speed_status(fixture, "hls_packed_media_context sizing", status);
    measure_speed(csv, fixture, "hls_packed_media_context", speed_hls_defined_media, &work);
    free_hls_defined_media(&work);
}

static int32_t speed_hls_delta(const corpus_speed_fixture *fixture, const void *workspace)
{
    mpd_hls_compact_snapshot snapshot;
    return read_hls_delta(fixture->input, fixture->length, workspace, &snapshot);
}

static void measure_delta_speed(FILE *csv, const corpus_speed_fixture *fixture)
{
    hls_delta_case work = {0};
    const int32_t status = prepare_hls_delta(fixture->previous_path, fixture->input, fixture->length, &work);
    require_speed_status(fixture, "hls_packed_delta sizing", status);
    measure_speed(csv, fixture, "hls_packed_delta", speed_hls_delta, &work);
    free_hls_delta(&work);
}

static void measure_fixture_speed(FILE *csv, const corpus_speed_fixture *fixture)
{
    if (fixture->dash) {
        measure_dash_speed(csv, fixture);
    } else if (fixture->previous_path) {
        measure_delta_speed(csv, fixture);
    } else {
        const int32_t kind = api.hls_classify(fixture->input, fixture->length,
            MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER);
        if ((kind & MPD_HLS_CLASSIFY_HEADER) == 0)
            require_speed_status(fixture, "hls_classify", MPD_HLS_INVALID);
        if (kind & MPD_HLS_CLASSIFY_MASTER)
            measure_master_speed(csv, fixture);
        else if (uses_hls_variables(fixture->input, fixture->length))
            measure_defined_media_speed(csv, fixture);
        else
            measure_media_speed(csv, fixture);
    }
}

#endif
