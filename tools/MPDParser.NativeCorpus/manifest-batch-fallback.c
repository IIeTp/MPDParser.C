// Linux link test. Fail pthread_create after a chosen number of real workers.
#include "mpd-manifest-batch.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>

static int permitted, started;
extern typeof(pthread_create) __real_pthread_create;

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*run)(void *), void *arg)
{
    if (started == permitted)
        return EAGAIN;
    ++started;
    return __real_pthread_create(thread, attr, run, arg);
}

int main(void)
{
    enum { count = 2 * MPD_MANIFEST_MAX_WORKERS + 1 };
    static const uint8_t input[] = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=2000\nvariant.m3u8\n";
    mpd_manifest_request jobs[count];
    mpd_hls_streamed_master output[count];
    mpd_hls_streamed_master_ref tracks[count];
    const int limits[] = {0, 1, 2, MPD_MANIFEST_MAX_WORKERS};
    for (size_t test = 0; test < sizeof(limits) / sizeof(*limits); ++test) {
        permitted = limits[test];
        started = 0;
        for (int i = 0; i < count; ++i) {
            jobs[i] = (mpd_manifest_request){.kind = MPD_MANIFEST_HLS_MASTER,
                .source = input, .length = sizeof(input) - 1, .status = INT32_MIN,
                .master = {.tracks = tracks + i, .track_capacity = 1, .result = output + i}};
        }
        const int expected = permitted < MPD_MANIFEST_MAX_WORKERS ? permitted + 1 : MPD_MANIFEST_MAX_WORKERS;
        assert(mpd_read_manifest_batch_utf8(jobs, count, INT32_MAX) == expected);
        assert(started == expected - 1);
        for (int i = 0; i < count; ++i)
            assert(jobs[i].status == 0 && output[i].tracks == tracks + i);
    }
}
