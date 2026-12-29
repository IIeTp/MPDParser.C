#include "hls-c/mpd_hls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static const char *const markers[] = {
    "#EXT-X-TARGETDURATION", "#EXT-X-STREAM-INF", "#EXT-X-I-FRAME-STREAM-INF", "#EXT-X-MEDIA:"
};

static int32_t reference(const uint8_t *input, size_t length)
{
    int32_t found = 0;
    for (size_t i = 0; i < length; ++i) {
        if (input[i] != '#')
            continue;
        for (size_t tag = 0; tag < sizeof markers / sizeof markers[0]; ++tag) {
            size_t j = 0;
            while (markers[tag][j] && j < length - i) {
                unsigned ch = input[i + j];
                if (ch >= 'a' && ch <= 'z')
                    ch -= 'a' - 'A';
                if (ch != (unsigned char)markers[tag][j])
                    break;
                ++j;
            }
            if (!markers[tag][j]) {
                if (tag == 0)
                    return HLS_PLAYLIST_HAS_TARGET;
                found = MPD_HLS_CLASSIFY_MASTER;
            }
        }
    }
    return found;
}

static void check(const uint8_t *input, size_t length)
{
    ++checks;
    const int32_t expected = reference(input, length);
    const int32_t actual = mpd_hls_playlist_markers(input, (int32_t)length);
    if (expected == actual && mpd_classify_hls_playlist_utf8(input, (int32_t)length, 2) ==
        (expected & MPD_HLS_CLASSIFY_MASTER))
        return;
    fprintf(stderr, "HLS marker failure %u, length %zu, expected %d, got %d\n",
            checks, length, expected, actual);
    exit(EXIT_FAILURE);
}

int main(void)
{
    for (size_t tag = 0; tag < sizeof markers / sizeof markers[0]; ++tag) {
        const size_t width = strlen(markers[tag]);
        for (size_t prefix = 0; prefix <= 64; ++prefix) {
            // Include embedded markers and concentrate on the end of the allocation.
            for (size_t n = 0; n <= width; ++n) {
                size_t size = prefix + n;
                uint8_t *text = malloc(size ? size : 1);
                if (!text)
                    exit(EXIT_FAILURE);
                memset(text, '#', prefix);
                memcpy(text + prefix, markers[tag], n);
                check(text, size);
                free(text);
            }
        }
        for (size_t p = 0; p < 2; ++p) {
            const char *before = p ? "uri#ExT-x-MeDiA:audio" : "###";
            const size_t prefix = strlen(before);
            uint8_t *text = malloc(prefix + width);
            if (!text)
                exit(EXIT_FAILURE);
            memcpy(text, before, prefix);
            for (size_t i = 0; i < width; ++i) {
                memcpy(text + prefix, markers[tag], width);
                for (unsigned ch = 0; ch <= 255; ++ch) {
                    text[prefix + i] = (uint8_t)ch;
                    check(text, prefix + width);
                }
            }
            free(text);
        }
    }
    printf("%u HLS marker checks passed\n", checks);
    return EXIT_SUCCESS;
}
