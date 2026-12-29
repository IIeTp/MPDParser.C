#include "mpd-url-internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

// Find the end of the component first, then test only bytes preceding it.
// The first rejected byte is used to resume scheme or escape handling.
static void check(const uint8_t *input, size_t length)
{
    const size_t start = length > 2 && !memcmp(input, "./", 2) ? 2 : 0;
    size_t stop = start;
    while (stop != length && input[stop] != '?' && input[stop] != '#')
        ++stop;
    const uint8_t *bad = NULL;
    for (size_t i = start; i < stop; ++i) {
        if (input[i] == ':' || input[i] == '%' || input[i] == '/') {
            bad = input + i;
            break;
        }
    }
    const size_t n = stop - start;
    const bool borrow = !bad && n && !(n == 1 && input[start] == '.') &&
        !(n == 2 && !memcmp(input + start, "..", 2));
    const mpd_url_span text = {input, length};
    const uint8_t *rejected = NULL;
    const mpd_url_span span = mpd_url_flat_relative_tail_scan(text, &rejected);
    const mpd_url_span plain = mpd_url_flat_relative_tail(text);
#if defined(__SSE2__)
    // The block scanner is also used directly by the DASH file reader.
    const size_t full = (length - start) / 16 * 16;
    const uint8_t *marker = bad ? bad : input + stop;
    const uint8_t *tail = input + start + full;
    if (mpd_url_first_path_marker_block(input + start, input + length) != (marker < tail ? marker : tail)) {
        fprintf(stderr, "URL block mismatch in case %u at length %zu\n", checks, length);
        exit(EXIT_FAILURE);
    }
#endif
    if (rejected != bad || span.bytes != (borrow ? input + start : NULL) ||
        span.length != (borrow ? length - start : 0) || plain.bytes != span.bytes || plain.length != span.length) {
        fprintf(stderr, "URL component mismatch in case %u at length %zu\n", checks, length);
        exit(EXIT_FAILURE);
    }
    ++checks;
}

int main(void)
{
    static const char *const edges[] = {"", ".", "..", "./", "./.", "./..", "././x", "../x", ".?a", "..#b",
        "?/", "#%", "https://a/b", "abc?x/y:z%a", "abc#?x/y:z%a", "./x%2fy", "./file.ts?url=https://a"};
    for (size_t i = 0; i < sizeof(edges) / sizeof(*edges); ++i)
        check((const uint8_t *)edges[i], strlen(edges[i]));

    // Both an unaligned start and the end of a SIMD load can coincide
    // with an allocation boundary. Include every possible byte and tail.
    for (size_t n = 1; n <= 96; ++n) {
        uint8_t *bytes = malloc(n);
        if (!bytes)
            return EXIT_FAILURE;
        for (size_t start = 0; start < n && start < 16; ++start) {
            memset(bytes, 'x', n);
            if (start & 1 && n - start > 2)
                memcpy(bytes + start, "./", 2);
            check(bytes + start, n - start);
            for (size_t i = start; i < n; ++i) {
                const uint8_t saved = bytes[i];
                for (unsigned j = 0; j < (start == 0 ? 256u : 7u); ++j) {
                    bytes[i] = start == 0 ? (uint8_t)j : (uint8_t)"?#/:%.\xff"[j];
                    check(bytes + start, n - start);
                }
                bytes[i] = saved;
            }
        }
        free(bytes);
    }
    printf("%u URL component checks passed\n", checks);
    return EXIT_SUCCESS;
}
