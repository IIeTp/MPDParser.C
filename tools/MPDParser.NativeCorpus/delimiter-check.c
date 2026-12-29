#include "mpd-utf8.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check(const uint8_t *start, size_t length, uint8_t first, uint8_t second)
{
    const uint8_t *end = start + length;
    const uint8_t *expected = start;
    while (expected != end && *expected != first && *expected != second)
        ++expected;
    const uint8_t *found = mpd_find_either_byte(start, end, first, second);
    if (found != expected) {
        fprintf(stderr, "Incorrect delimiter in case %u, length %zu, expected offset %td\n",
            checks, length, expected - start);
        exit(EXIT_FAILURE);
    }
    ++checks;
}

int main(void)
{
    // Keep the end at the allocation boundary for sanitizer builds.
    for (size_t size = 1; size <= 192; ++size) {
        uint8_t *data = malloc(size);
        if (!data)
            return EXIT_FAILURE;
        for (size_t shift = 0; shift <= size && shift < 16; ++shift) {
            uint8_t *start = data + shift;
            size_t length = size - shift;
            memset(data, 'x', size);
            check(start, length, '\n', '\n');
            check(start, length, 0, 0xff);
            for (size_t index = 0; index < length; ++index) {
                start[index] = '\n';
                check(start, length, '\n', '\n');
                start[index] = 0xff;
                if (index + 1 < length)
                    start[index + 1] = 0;
                check(start, length, 0xff, 0);
                check(start, length, 0, 0xff);
                start[index] = 'x';
                check(start, length, 0xff, 0);
                if (index + 1 < length)
                    start[index + 1] = 'x';
            }
        }
        free(data);
    }
    printf("%u delimiter checks passed\n", checks);
    return EXIT_SUCCESS;
}
