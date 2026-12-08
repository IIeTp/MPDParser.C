#include "mpd-url.h"

#include <stdio.h>
#include <string.h>

enum { capacity = 12288 };

typedef struct {
    const char *base, *prefix, *suffix, *wanted_prefix, *wanted_suffix;
    int32_t mode;
    bool keep;
} path_case;

static uint8_t input[capacity], expected[capacity], output[capacity];

static int32_t write_path(uint8_t *destination, const char *prefix, int32_t letters, const char *suffix)
{
    const size_t prefix_size = strlen(prefix), suffix_size = strlen(suffix);
    if (prefix_size + (size_t)letters + suffix_size > capacity)
        return -1;
    memcpy(destination, prefix, prefix_size);
    for (int32_t i = 0; i < letters; ++i)
        destination[prefix_size + (size_t)i] = (uint8_t)("aC-1_4"[i % 6]);
    memcpy(destination + prefix_size + (size_t)letters, suffix, suffix_size);
    return (int32_t)(prefix_size + (size_t)letters + suffix_size);
}

static bool matching_path(const path_case *test, int32_t letters)
{
    const int32_t size = write_path(input, test->prefix, letters, test->suffix);
    const int32_t wanted = write_path(expected, test->wanted_prefix, test->keep ? letters : 0,
        test->wanted_suffix);
    if (size < 0 || wanted <= 0)
        return false;
    const uint8_t *base = (const uint8_t *)test->base;
    const int32_t base_length = (int32_t)strlen(test->base);
    if (mpd_resolve_url_utf8(base, base_length, input, size, test->mode, NULL, 0) != wanted)
        return false;
    memset(output, 0x5c, sizeof output);
    if (mpd_resolve_url_utf8(base, base_length, input, size, test->mode, output, wanted - 1) != MPD_URL_CAPACITY ||
        output[0] != 0x5c)
        return false;
    return mpd_resolve_url_utf8(base, base_length, input, size, test->mode, output, wanted) == wanted &&
        memcmp(output, expected, (size_t)wanted) == 0 && output[wanted] == 0x5c;
}

int main(void)
{
    const char *base = "https://CDN.example:443/a/b/manifest.mpd?old=1";
    const path_case cases[] = {
        {base, " HTTPS://Example.TEST:443/", ".m4s?p=%2f#x ", "https://example.test/", ".m4s?p=%2f#x",
            MPD_URL_DASH, true},
        {base, " HTTPS://Example.TEST:443/", ".m4s?p=%2f#x ", "HTTPS://Example.TEST:443/", ".m4s?p=%2f#x",
            MPD_URL_HLS, true},
        {base, "../", ".m4s?auth=%2f#x", "https://cdn.example/a/", ".m4s?auth=%2f#x", MPD_URL_DASH, true},
        {base, "../", ".m4s?auth=%2f#x", "https://cdn.example/a/", ".m4s?auth=%2f#x", MPD_URL_HLS, true},
        {base, "/keep/./drop/%2E%2e/", "/%7E/%2E/ret%20-%C3%A9%2F?x=%23#frag",
            "https://cdn.example/keep/", "/~/ret -\xc3\xa9%2F?x=%23#frag", MPD_URL_DASH, true},
        {base, "https://Example.TEST:443/a/%2e%2E/", "/.%2e/keep%20here/%2F/%2E%2e/end?x=%3F",
            "https://example.test/keep here/end", "?x=%3F", MPD_URL_DASH, false},
        {base, "//New.TEST:443/a/", "//%2E./ret%2F/%zz?x=/../#t", "https://new.test/a/",
            "/ret%2F/%zz?x=/../#t", MPD_URL_HLS, true},
    };
    const int32_t lengths[] = {1, 13, 14, 15, 16, 17, 30, 31, 32, 33, 63, 64, 65, 8192};
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        for (size_t j = 0; j < sizeof lengths / sizeof *lengths; ++j) {
            if (!matching_path(cases + i, lengths[j])) {
                fprintf(stderr, "DASH/HLS URL case %zu length %d failed\n", i, (int)lengths[j]);
                return 1;
            }
        }
    }
    puts("Long DASH/HLS URL paths, escapes and dot segments passed");
    return 0;
}
