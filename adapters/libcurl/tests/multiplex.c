#include "mpd-curl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); exit(1); } } while (0)

// Trust the temporary loopback certificate only in this test executable.
// Keep both peer and host verification enabled.
static const char *test_ca;
extern CURL *__real_curl_easy_init(void);

CURL *__wrap_curl_easy_init(void)
{
    CURL *easy = __real_curl_easy_init();
    CHECK(easy);
    CHECK(curl_easy_setopt(easy, CURLOPT_NOPROXY, "*") == CURLE_OK);
    CHECK(curl_easy_setopt(easy, CURLOPT_CAINFO, test_ca) == CURLE_OK);
    return easy;
}

typedef struct {
    const char *origin;
    int32_t children;
} observer_state;

static bool equal(mpd_hls_live_text value, const char *text)
{
    return (size_t)value.length == strlen(text) && memcmp(value.bytes, text, (size_t)value.length) == 0;
}

static int32_t observe(void *context, int32_t track, mpd_hls_live_text url,
    int32_t status, const mpd_hls_compact_snapshot *media)
{
    observer_state *state = context;
    CHECK(track == state->children++);
    char expected[128];
    snprintf(expected, sizeof expected, "%s/child-%d.m3u8", state->origin, track);
    CHECK(equal(url, expected));
    if (track == 2) {
        CHECK(status == MPD_HLS_REMOTE_LOAD_FAILED && media == NULL);
        return 0;
    }
    CHECK(status == 0 && media && media->media.segment_count == 1);
    mpd_hls_live_segment row;
    uint8_t bytes[128];
    const int32_t length = mpd_hls_write_compact_media_row_utf8(media, false, 0, &row, bytes, sizeof bytes);
    snprintf(expected, sizeof expected, "%s/segment-%d.ts", state->origin, track);
    CHECK(length > 0 && equal((mpd_hls_live_text){bytes, length}, expected));
    return 0;
}

static void load_master(const char *url, const char *origin, bool multiplex)
{
    mpd_hls_streamed_master_ref tracks[6];
    mpd_hls_resolved_url urls[6];
    mpd_hls_line segment;
    mpd_hls_compact_run run;
    uint8_t text[512], child[128], media[256];
    const mpd_hls_remote_workspace workspace = {
        .tracks = tracks, .track_capacity = 6, .urls = {urls, 6, text, sizeof text},
        .child_url = child, .child_url_capacity = sizeof child,
        .media = {.media = {.bytes = media, .byte_capacity = sizeof media},
                  .segments = {.urls = &segment, .runs = &run, .capacity = 1, .url_capacity = 1, .run_capacity = 1}}
    };
    observer_state state = {.origin = origin};
    const mpd_hls_remote_observer observer = {.context = &state, .media = observe};
    mpd_curl_async_context *transport = multiplex ?
        mpd_curl_async_create_multiplexed(4096) : mpd_curl_async_create(4096);
    CHECK(transport);
    const mpd_hls_async_loader loader = mpd_curl_make_async_loader(transport);
    mpd_hls_remote_operation operation = {0};
    int32_t status = mpd_hls_remote_start_utf8((const uint8_t *)url, (int32_t)strlen(url),
        &loader, &workspace, &observer, &operation);
    CHECK(status == MPD_HLS_REMOTE_PENDING);
    while ((status = mpd_hls_remote_advance(&operation)) == MPD_HLS_REMOTE_PENDING)
        CHECK(mpd_curl_async_wait(transport, 500) == CURLM_OK);
    CHECK(status == 0 && state.children == 6);
    mpd_curl_async_destroy(transport);
}

static void start_root(mpd_hls_async_loader loader, const char *origin, const char *path)
{
    char url[128];
    const int length = snprintf(url, sizeof url, "%s%s", origin, path);
    CHECK(length > 0 && (size_t)length < sizeof url);
    CHECK(loader.start(loader.context, 0, (mpd_hls_live_text){(const uint8_t *)url, length}) == 0);
}

static void finish_root(mpd_hls_async_loader loader, const char *origin, const char *path)
{
    mpd_hls_loaded_playlist result;
    int32_t status;
    while ((status = loader.poll(loader.context, 0, &result)) == MPD_HLS_REMOTE_PENDING)
        CHECK(mpd_curl_async_wait(loader.context, 500) == CURLM_OK);
    if (path) {
        char expected[128];
        snprintf(expected, sizeof expected, "%s%s", origin, path);
        CHECK(status == 0 && equal(result.effective_url, expected) && equal(result.body, path));
    } else {
        CHECK(status == MPD_HLS_REMOTE_LOAD_FAILED);
    }
    loader.close(loader.context, 0);
}

static void check_shared(const char *origin)
{
    CHECK(!mpd_curl_async_share(NULL));
    CHECK(!mpd_curl_async_create_multiplexed(0));
    mpd_curl_async_context *first = mpd_curl_async_create_multiplexed(64);
    mpd_curl_async_context *second = mpd_curl_async_share(first);
    CHECK(first && second);
    const mpd_hls_async_loader a = mpd_curl_make_async_loader(first);
    const mpd_hls_async_loader b = mpd_curl_make_async_loader(second);

    // Polling the first loader drives both requests, even with identical slot numbers.
    start_root(a, origin, "/a");
    start_root(b, origin, "/b");
    finish_root(a, origin, "/a");
    finish_root(b, origin, "/b");

    start_root(a, origin, "/cancel");
    start_root(b, origin, "/keep");
    finish_root(b, origin, "/keep");
    a.close(a.context, 0);
    mpd_curl_async_destroy(first);

    // Cancel first a queued request and then its negotiating peer.
    first = mpd_curl_async_share(second);
    CHECK(first);
    const mpd_hls_async_loader c = mpd_curl_make_async_loader(first);
    start_root(c, origin, "/unused");
    start_root(b, origin, "/unused");
    b.close(b.context, 0);
    start_root(b, origin, "/oversize");
    c.close(c.context, 0);
    mpd_curl_async_destroy(first);
    finish_root(b, origin, NULL);
    start_root(b, origin, "/again");
    finish_root(b, origin, "/again");
    mpd_curl_async_destroy(second);
}

int main(int argc, char **argv)
{
    CHECK(argc == 3 || argc == 5);
    test_ca = argv[1];
    CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    CHECK(curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2);
    if (argc == 3)
        check_shared(argv[2]);
    else
        load_master(argv[2], argv[3], strcmp(argv[4], "multiplex") == 0);
    curl_global_cleanup();
    return 0;
}
