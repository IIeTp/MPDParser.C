#include "mpd-url.h"
#include "mpd-url-internal.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    int32_t mode;
    const char *base;
    const char *reference;
    const char *expected;
} url_case;

static const url_case cases[] = {
    {MPD_URL_HLS, "https://cdn.example/a/master.m3u8?signature=one/two",
        "segment.ts", "https://cdn.example/a/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/master.m3u8#one/two",
        "segment.ts", "https://cdn.example/a/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/master.m3u8?signature=one/two#three/four",
        "segment.ts?key=a/b#part/c", "https://cdn.example/a/segment.ts?key=a/b#part/c"},
    {MPD_URL_HLS, "https://cdn.example?signature=one/two",
        "segment.ts", "https://cdn.example/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example#one/two",
        "segment.ts", "https://cdn.example/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example#one/two",
        "/segment.ts?key=a/b#part/c", "https://cdn.example/segment.ts?key=a/b#part/c"},
    {MPD_URL_HLS, "https://cdn.example/a/master.m3u8?signature=one/two",
        "/segment.ts", "https://cdn.example/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example?signature=one/two",
        "//other.example/segment.ts?key=a/b", "https://other.example/segment.ts?key=a/b"},
    {MPD_URL_HLS, "http://cdn.example/a/?signature=one%2Ftwo",
        "segment.ts", "http://cdn.example/a/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example",
        "segment.ts", "https://cdn.example/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/signed%20channel/level/playlist.m3u8?signature=base%2Fsig",
        "../media%20set/segment001.m4s?token=bench%2Fmark#part/one",
        "https://cdn.example/a/signed channel/media set/segment001.m4s?token=bench%2Fmark#part/one"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "../?signature=one%2Ftwo#part/one", "https://cdn.example/a/?signature=one%2Ftwo#part/one"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "../../media/segment.ts", "https://cdn.example/media/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "../media%2Fset/segment.ts", "https://cdn.example/a/media%2Fset/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "../media/%2e%2E/segment.ts", "https://cdn.example/a/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "../a:b/segment.ts", "https://cdn.example/a/a:b/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "../media/./segment.ts", "https://cdn.example/a/media/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "segment.ts#part/../one?signature=/./x", "https://cdn.example/a/b/segment.ts#part/../one?signature=/./x"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8?old=1",
        "?signature=/../x#part/./one", "https://cdn.example/a/b/playlist.m3u8?signature=/../x#part/./one"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8?old=1#old",
        "#part/../one?signature=/./x", "https://cdn.example/a/b/playlist.m3u8?old=1#part/../one?signature=/./x"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "media/.?signature=/../one", "https://cdn.example/a/b/media/?signature=/../one"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "media/..#part/./one", "https://cdn.example/a/b/#part/./one"},
    {MPD_URL_HLS, "https://cdn.example/a/b/playlist.m3u8",
        "//other.example/media/../segment.ts?signature=one%2Ftwo",
        "https://other.example/segment.ts?signature=one%2Ftwo"},
    {MPD_URL_HLS, "https://user@cdn.example:8443/a/b/playlist.m3u8",
        "../media/segment.ts", "https://user@cdn.example:8443/a/media/segment.ts"},
    {MPD_URL_HLS, "https://cdn.example/a/%2e%2e/b/playlist.m3u8",
        "../media/segment.ts", "https://cdn.example/media/segment.ts"},
    {MPD_URL_HLS, "not-an-absolute-base", "../media/segment.ts", "../media/segment.ts"},
    {MPD_URL_HLS, "", "//other.example/segment.ts", "//other.example/segment.ts"},
    {MPD_URL_HLS, "local/playlist.m3u8", "  /media%20set/../segment.ts?key=a/b  ",
        "  /media%20set/../segment.ts?key=a/b  "},
    {MPD_URL_HLS, "https://origin.example/playlist.m3u8",
        "https://CDN.example:443/a/../seg%20one.m4s?token=%7e%2F%20",
        "https://CDN.example:443/a/../seg%20one.m4s?token=%7e%2F%20"},
    {MPD_URL_DASH, "https://origin.example/manifest.mpd",
        "http://user@CDN.example:80/a%20b/%2e%2e/seg.m4s?token=%7e%2F%20",
        "http://user@cdn.example/seg.m4s?token=%7e%2F%20"},
    {MPD_URL_DASH, "", "//other.example/video", "https://other.example/video"},
    {MPD_URL_DASH, "https://example.test/a?token=abc#frag",
        "  ", "https://example.test/a?token=abc#frag"},
    {MPD_URL_DASH, "not-an-absolute-base/", "/p", "not-an-absolute-base/p"},
    {MPD_URL_DASH, "relative///", "  /media%20set/../seg.m4s?key=a/b#c/d  ",
        "relative/media%20set/../seg.m4s?key=a/b#c/d"},
    {MPD_URL_DASH, "", " httpss://CDN.example:443/a/../seg.m4s ", "https://cdn.example/seg.m4s"},
    {MPD_URL_DASH, "", "htts://[::1]:80", "http://[::1]/"},
    {MPD_URL_DASH, "https://cdn.example/a/index.mpd",
        "../../../caf%C3%A9%20%C3%BC%2f", "https://cdn.example/caf" "\xc3\xa9" " " "\xc3\xbc" "%2f"},
    {MPD_URL_DASH, "https://cdn.example/a//b/index.mpd",
        "../segment", "https://cdn.example/a//segment"},
    {MPD_URL_DASH, "https://cdn.example/a/index.mpd",
        ".", "https://cdn.example/a/"},
    {MPD_URL_DASH, "https://cdn.example/a/index.mpd",
        "data:text/plain,value", "data:text/plain,value"},
    {MPD_URL_DASH, "", "", ""},
};

static int32_t resolve(const url_case *test, uint8_t *output, int32_t capacity)
{
    return mpd_resolve_url_utf8((const uint8_t *)test->base, (int32_t)strlen(test->base),
        (const uint8_t *)test->reference, (int32_t)strlen(test->reference), test->mode, output, capacity);
}

static bool check_shared_escape(void)
{
    static const uint8_t base_bytes[] = "https://cdn.example/a/master.m3u8";
    static const uint8_t reference[] = "./media/set%20one/%C3%A9%2F.m4s?auth=%20#part";
    static const uint8_t expected[] = "media/set one/\xc3\xa9%2F.m4s?auth=%20#part";
    enum { length = sizeof reference - 1, needed = sizeof expected - 1 };
    uint8_t output[sizeof reference];
    mpd_url_base base;
    mpd_url_prepare_base(&base, base_bytes, sizeof base_bytes - 1);
    const mpd_url_span shared = mpd_url_shared_directory(&base);
    bool uses_shared = false;
    if (mpd_url_resolve_from_base_shared(&base, shared, reference, length, NULL, 0, &uses_shared) != needed || !uses_shared)
        return false;
    memset(output, 0x5c, sizeof output);
    if (mpd_url_resolve_from_base_shared(&base, shared, reference, length, output, needed - 1, &uses_shared) !=
        MPD_URL_CAPACITY || output[0] != 0x5c)
        return false;
    const int32_t capacities[] = {needed, length};
    for (size_t i = 0; i < sizeof capacities / sizeof *capacities; ++i) {
        memset(output, 0x5c, sizeof output);
        if (mpd_url_resolve_from_base_shared(&base, shared, reference, length, output, capacities[i], &uses_shared) != needed ||
            !uses_shared || memcmp(output, expected, needed) != 0 || output[needed] != 0x5c)
            return false;
    }
    return true;
}

int main(void)
{
    if (!check_shared_escape()) {
        fputs("Shared escaped HLS URL capacity or content failed.\n", stderr);
        return 1;
    }
    uint8_t output[512];
    const uint8_t sentinel = 0xfe;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        const url_case *test = cases + i;
        const int32_t expected = (int32_t)strlen(test->expected);
        memset(output, sentinel, sizeof output);
        if (resolve(test, NULL, 0) != expected || resolve(test, output, expected) != expected ||
            memcmp(output, test->expected, (size_t)expected) != 0 || output[expected] != sentinel) {
            fprintf(stderr, "URL case %zu failed: %s vs %s\n", i, test->reference, test->expected);
            return 1;
        }
        if (expected == 0)
            continue;
        memset(output, sentinel, sizeof output);
        if (resolve(test, output, expected - 1) != MPD_URL_CAPACITY)
            return 2;
        for (size_t j = 0; j < sizeof output; ++j) {
            if (output[j] != sentinel)
                return 3;
        }
    }

    if (mpd_resolve_url_utf8(NULL, 1, NULL, 0, MPD_URL_HLS, NULL, 0) != MPD_URL_INVALID ||
        mpd_resolve_url_utf8(NULL, 0, NULL, 0, MPD_URL_HLS, NULL, 1) != MPD_URL_INVALID ||
        mpd_resolve_url_utf8(NULL, 0, NULL, 0, 7, NULL, 0) != MPD_URL_INVALID ||
        mpd_resolve_url_utf8(NULL, 0, NULL, -1, MPD_URL_HLS, NULL, 0) != MPD_URL_INVALID)
        return 4;
    printf("%zu URL cases passed\n", sizeof cases / sizeof *cases);
    return 0;
}
