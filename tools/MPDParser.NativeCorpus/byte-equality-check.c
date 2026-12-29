#include "mpd-bytes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned trials;

static void check(const uint8_t *left, const uint8_t *right, size_t length)
{
    ++trials;
    const bool expected = memcmp(left, right, length) == 0;
    if (mpd_bytes_equal(left, right, length) != expected) {
        fprintf(stderr, "Byte equality mismatch, test %u at length %zu\n", trials, length);
        exit(EXIT_FAILURE);
    }
}

int main(void)
{
    for (size_t shift = 1; shift <= 16; ++shift) {
        for (size_t n = 0; n <= 129; ++n) {
            uint8_t *x = malloc(n + shift), *y = malloc(n + 17 - shift);
            if (!x || !y)
                return EXIT_FAILURE;
            uint8_t *left = x + shift, *right = y + 17 - shift;
            left[-1] = 'a';
            right[-1] = 'b';
            for (size_t i = 0; i < n; ++i)
                left[i] = right[i] = (uint8_t)(i * 13 + n);
            check(left, left, n);
            check(left, right, n);
            for (size_t i = 0; i < n; ++i) {
                right[i] ^= 0x80;
                check(left, right, n);
                right[n-1] ^= 0x01;
                check(right, left, n);
                right[n-1] ^= 0x01;
                right[i] ^= 0x80;
            }
            if (left[-1] != 'a' || right[-1] != 'b' || memcmp(left, right, n))
                return EXIT_FAILURE;
            free(x);
            free(y);
        }
    }
    printf("%u byte equality checks passed\n", trials);
}
