#include "hls-c/mpd_hls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

// Use a scalar line search and unconditional whitespace trimming as a reference.
static void check(const uint8_t *input, size_t length)
{
    const uint8_t *end = input + length;
    const uint8_t *cursor = input;
    const uint8_t *expected = input;
    mpd_hls_line line;
    ++checks;
    while (expected != end) {
        const uint8_t *start = expected;
        while (expected != end && *expected != '\n')
            ++expected;
        const uint8_t *last = expected;
        if (expected != end)
            ++expected;
        mpd_trim_utf8(&start, &last);
        if (last == start)
            continue;
        if (!mpd_hls_next_line_utf8(input, end, &cursor, &line) || cursor != expected ||
            line.start != start - input || line.length != last - start)
            goto mismatch;
    }
    if (!mpd_hls_next_line_utf8(input, end, &cursor, &line) && cursor == end)
        return;
mismatch:
    fprintf(stderr, "HLS line mismatch in case %u, length %zu\n", checks, length);
    exit(EXIT_FAILURE);
}

int main(void)
{
    static const char *const edges[] = {
        "", "\n", "\r", "\r\n", "\n\r\n", "\r\r\n", "   \n", "\t #text\t\r\n",
        "\xc2\xa0", "\xe2\x80\x83", "\xe3\x80\x80\r\n", "\xe2\x82\xac", "\xc2", "\x80"
    };
    for (size_t size = 1; size <= 144; ++size) {
        uint8_t *input = malloc(size);
        if (!input)
            return EXIT_FAILURE;
        for (size_t shift = 0; shift < 16 && shift <= size; ++shift) {
            uint8_t *start = input + shift;
            size_t length = size - shift;
            memset(input, 'x', size);
            check(start, length);
            for (size_t i = 0; i < length; ++i) {
                start[i] = '\n';
                check(start, length);
                start[i] = 'x';
            }
            for (size_t i = 0; i < sizeof(edges) / sizeof(*edges); ++i) {
                size_t n = strlen(edges[i]);
                if (n > length)
                    continue;
                memset(input, 'x', size);
                memcpy(start, edges[i], n);
                memcpy(input + size - n, edges[i], n);
                check(start, length);
            }
        }
        free(input);
    }
    printf("%u HLS line checks passed\n", checks);
    return EXIT_SUCCESS;
}
