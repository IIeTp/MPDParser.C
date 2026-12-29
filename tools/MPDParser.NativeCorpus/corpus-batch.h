// Linux corpus runner. Only the library call runs in parallel. Each manifest
// keeps its own storage until the caller has checked all results in input order.
typedef struct {
    char name[2048];
    union {
        struct {
            mpd_xml_name nesting[max_depth];
            mpd_dash_workspace work;
            mpd_dash_snapshot snapshot;
        } dash;
        struct {
            mpd_hls_master_storage size;
            mpd_hls_url_workspace urls;
            mpd_hls_streamed_master snapshot;
        } master;
        struct {
            union {
                hls_delta_case delta;
                hls_defined_media full;
            };
            mpd_hls_compact_snapshot snapshot;
        } media;
    };
} batch_fixture;

static int32_t prepare_batch_request(mpd_manifest_request *r, batch_fixture *f, bool dash, const char *history)
{
    const uint8_t *input = r->source;
    const int32_t length = r->length;
    if (dash) {
        r->kind = MPD_MANIFEST_DASH;
        r->dash.max_items = INT32_MAX;
        r->dash.workspace = &f->dash.work;
        r->dash.result = &f->dash.snapshot;
        return prepare_dash_buffered_workspace(input, length, f->dash.nesting, &f->dash.work);
    }
    r->effective_url = hls_base;
    r->url_length = hls_base_length;
    const int32_t kind = api.hls_classify(input, length, MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER);
    if (!(kind & MPD_HLS_CLASSIFY_HEADER))
        return MPD_HLS_INVALID;
    if (kind & MPD_HLS_CLASSIFY_MASTER) {
        if (history)
            return MPD_HLS_INVALID;
        mpd_hls_master_storage *size = &f->master.size;
        const int32_t status = api.hls_measure_master(input, length, hls_base, hls_base_length, size);
        if (status)
            return status;
        f->master.urls = master_test_urls(size);
        r->kind = MPD_MANIFEST_HLS_MASTER;
        r->master.tracks = array_malloc((size_t)size->tracks, sizeof(*r->master.tracks));
        r->master.track_capacity = size->tracks;
        r->master.urls = &f->master.urls;
        r->master.result = &f->master.snapshot;
        return 0;
    }
    r->kind = MPD_MANIFEST_HLS_PACKED;
    r->media.result = &f->media.snapshot;
    if (history) {
        hls_delta_case *work = &f->media.delta;
        r->media.previous = &work->previous;
        r->media.workspace = &work->update;
        r->media.storage = &work->updated_storage;
        return prepare_hls_delta(history, input, length, work);
    }
    hls_defined_media *work = &f->media.full;
    r->media.workspace = &work->workspace;
    r->media.storage = &work->storage;
    if (uses_hls_variables(input, length))
        return prepare_hls_defined_media(input, length, work);
    int32_t status = MPD_HLS_MEDIA_UNSUPPORTED;
    if (bench_packed)
        status = api.hls_measure_packed(input, length, hls_base, hls_base_length, NULL, NULL, &work->storage);
    if (status == MPD_HLS_MEDIA_UNSUPPORTED) {
        r->kind = MPD_MANIFEST_HLS_MEDIA;
        r->media.storage = NULL;
        status = api.hls_measure_media(input, length, hls_base, hls_base_length, &work->storage.media);
    }
    if (!status)
        work->workspace = media_test_workspace(&work->storage.media);
    return status;
}

static int32_t read_direct(const mpd_manifest_request *r, batch_fixture *f)
{
    if (r->kind == MPD_MANIFEST_DASH)
        return api.dash_snapshot(r->source, r->length, INT32_MAX, &f->dash.work, NULL, &f->dash.snapshot);
    if (r->kind == MPD_MANIFEST_HLS_MASTER)
        return api.hls_streamed_master(r->source, r->length, hls_base, hls_base_length, r->master.tracks,
            f->master.size.tracks, &f->master.urls, &f->master.snapshot);
    if (r->media.previous)
        return read_hls_delta(r->source, r->length, &f->media.delta, &f->media.snapshot);
    if (r->kind == MPD_MANIFEST_HLS_PACKED)
        return read_hls_defined_media(r->source, r->length, &f->media.full, &f->media.snapshot);
    return api.hls_compact_media(r->source, r->length, hls_base, hls_base_length,
        NULL, &f->media.full.workspace, &f->media.snapshot);
}

static bool check_batch_result(const mpd_manifest_request *r, const batch_fixture *f)
{
    int32_t projected = 0;
    uint64_t segments = 0, url_bytes = 0;
    content_fingerprint = content_seed;
    const bool dash = r->kind == MPD_MANIFEST_DASH;
    if (!dash)
        record_hls_fixture(f->name);
    bool ok;
    if (dash) {
        const mpd_dash_snapshot *view = &f->dash.snapshot;
        projected = view->document.track_count;
        ok = view->input == r->source && view->input_length == r->length &&
            view->document.token_count <= f->dash.work.token_capacity && projected <= f->dash.work.track_capacity &&
            check_dash_ready(f->name, view, NULL, &segments, &url_bytes);
        free_dash_buffered_workspace(&f->dash.work);
    } else if (r->kind == MPD_MANIFEST_HLS_MASTER) {
        ok = check_master_result(r->source, r->length, f->master.size, f->master.urls,
            f->master.snapshot, &projected, &url_bytes);
        release_corpus_heap(r->master.tracks);
        release_corpus_heap(f->master.urls.rows);
        release_corpus_heap(f->master.urls.bytes);
    } else {
        const mpd_hls_compact_snapshot *view = &f->media.snapshot;
        const mpd_hls_media_storage *storage = r->media.workspace->storage;
        projected = view->media.segment_count + view->media.map_count;
        segments = (uint64_t)projected;
        url_bytes = (uint64_t)(view->media.bytes_used - storage->segment_durations.bytes - storage->part_durations.bytes);
        hls_test_url_buffers buffers = {0};
        ok = (!r->media.previous || (view->history_segments > 0 && view->history_segments == view->media.skipped_segments))
            && check_compact_snapshot(view, view, &buffers);
        free_hls_test_urls(&buffers);
        if (r->media.previous)
            free_hls_delta(&f->media.delta);
        else
            free_hls_defined_media(&f->media.full);
    }
    release_corpus_heap((void *)r->source);
    return report_native_case(f->name, dash, r->length, projected, segments, url_bytes, ok);
}

static uint64_t batch_process_time(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value) != 0)
        fail("Cannot read the process CPU clock.");
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
}

static int32_t batch_argument(const char *text, int32_t low, int32_t high)
{
    char *end;
    const long value = strtol(text, &end, 10);
    if (!*text || *end || value < low || value > high)
        fail("Invalid batch argument.");
    return (int32_t)value;
}

static void await_batch_step(const char *signal, int command)
{
    if (puts(signal) < 0 || fflush(stdout) || getchar() != command)
        fail("Lost the batch timing coordinator.");
}

static int benchmark_manifest_batch(char **argv)
{
    // library fixtures --batch storage workers count samples. Zero workers selects direct reads.
    load_api(argv[1]);
    typeof(&mpd_read_manifest_batch_utf8) batch =
        (typeof(batch))get_export(api.candidate, "mpd_read_manifest_batch_utf8");
    bench_packed = !strcmp(argv[4], "packed");
    if (!bench_packed && strcmp(argv[4], "ordinary"))
        fail("Unknown batch storage mode.");
    const int32_t workers = batch_argument(argv[5], 0, MPD_MANIFEST_MAX_WORKERS);
    const int32_t count = batch_argument(argv[6], 1, INT32_MAX);
    const int32_t repetitions = batch_argument(argv[7], 0, corpus_speed_samples);
    FILE *list = fopen(argv[2], "rb");
    batch_fixture *fixtures = calloc((size_t)count, sizeof(*fixtures));
    mpd_manifest_request *jobs = calloc((size_t)count, sizeof(*jobs));
    if (!list || !fixtures || !jobs)
        fail("Cannot prepare the batch.");
    corpus_heap.tracking = true;
    char path[2048], *file, *history;
    bool dash;
    for (int32_t i = 0; i < count; ++i) {
        if (!next_fixture(list, path, sizeof(path), &file, &history, &dash))
            fail("Missing batch input.");
        memcpy(fixtures[i].name, path, strlen(path) + 1);
        const size_t source = corpus_heap.live[corpus_source], work = corpus_heap.live[corpus_work];
        jobs[i].source = read_file(file, &jobs[i].length);
        const int32_t status = prepare_batch_request(&jobs[i], &fixtures[i], dash, history);
        if (status) {
            fprintf(stderr, "%s batch sizing failed (%d).\n", path, status);
            return EXIT_FAILURE;
        }
        fprintf(stderr, "fixture\t%s\t%d\t%zu\t%zu\n", path, jobs[i].kind,
            corpus_heap.live[corpus_source] - source, corpus_heap.live[corpus_work] - work);
    }
    if (next_fixture(list, path, sizeof(path), &file, &history, &dash) || ferror(list) || fclose(list))
        fail("Unexpected batch list length or I/O error.");

    // Include worker creation and joining. Keep sizing, projection checks and
    // file I/O outside the interval. Report the first call separately.
    for (int sample = 0; sample <= repetitions; ++sample) {
        if (repetitions)
            await_batch_step(sample ? "done" : "ready", 'x');
        for (int32_t i = 0; i < count; ++i)
            jobs[i].status = INT32_MIN;
        const uint64_t cpu = batch_process_time(), start = speed_timestamp();
        int32_t used = 1;
        if (workers)
            used = batch(jobs, count, workers);
        else
            for (int32_t i = 0; i < count; ++i)
                jobs[i].status = read_direct(&jobs[i], &fixtures[i]);
        const uint64_t elapsed = speed_timestamp() - start, consumed = batch_process_time() - cpu;
        if (used != (!workers ? 1 : workers < count ? workers : count))
            fail("Unexpected number of parser workers.");
        for (int32_t i = 0; i < count; ++i) {
            if (jobs[i].status) {
                fprintf(stderr, "%s batch read failed (%d).\n", fixtures[i].name, jobs[i].status);
                return EXIT_FAILURE;
            }
        }
        fprintf(stderr, "sample\t%d\t%d\t%llu\t%llu\n", sample, used,
            (unsigned long long)elapsed, (unsigned long long)consumed);
    }
    // Let all three processes finish the last clock pair before verifying.
    if (repetitions)
        await_batch_step("done", 'v');
    fprintf(stderr, "memory\t%zu\t%zu\t%zu\t%llu\n", corpus_heap.live[corpus_source],
        corpus_heap.live[corpus_work], (size_t)count * (sizeof(*jobs) + sizeof(*fixtures)),
        (unsigned long long)process_peak_bytes());
    puts("document,fixture,format,input_bytes,projected,segments,url_bytes,content_fingerprint,passed");
    bool ok = true;
    for (int32_t i = 0; i < count; ++i)
        ok = check_batch_result(&jobs[i], &fixtures[i]) && ok;
    free(fixtures);
    free(jobs);
    if (corpus_heap.live[corpus_source] || corpus_heap.live[corpus_work])
        fail("Batch left tracked buffers allocated.");
    if ((url_trace && fclose(url_trace)) || fflush(stdout) || fflush(stderr))
        fail("Cannot finish batch output.");
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
