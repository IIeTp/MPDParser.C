#include "mpd-url-numeric.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check(const uint8_t *input, size_t size)
{
    uint8_t storage[32];
    if (size > sizeof storage)
        abort();
    uint8_t *start = storage + sizeof storage - size;
    memcpy(start, input, size);
    uint64_t expected = 0;
    size_t i = 0;
    bool overflow = false;
    while (i < size && start[i] >= '0' && start[i] <= '9') {
        uint64_t scaled;
        if (ckd_mul(&scaled, expected, 10u) || ckd_add(&expected, scaled, start[i] - '0'))
            overflow = true;
        ++i;
    }

    const uint8_t *cursor = start;
    uint64_t result = 123;
    uint8_t width = 42;
    bool valid = !overflow && i > 0 && i <= 20;
    bool ok = mpd_url_numeric_read(&cursor, start + size, &result, &width);
    if (ok != valid || (valid ? cursor != start + i || result != expected || width != i :
                               cursor != start || result != 123 || width != 42)) {
        fprintf(stderr, "Numeric URL mismatch at check %u, length %zu, digits %zu\n", checks, size, i);
        exit(EXIT_FAILURE);
    }
    ++checks;
}

int main(void)
{
    static const char *const examples[] = {
        "", "0", "00", "0-", "+1", "-2", "7.0", "0x8", "00000000000000000000",
        "000000000000000000001", "9999999999999999999", "10000000000000000000",
        "18446744073709551614", "18446744073709551615", "18446744073709551616",
        "18446744073709551620", "18446744073709551615.ts", "99999999999999999999"
    };
    for (size_t i = 0; i < sizeof examples / sizeof *examples; ++i)
        check((const uint8_t *)examples[i], strlen(examples[i]));
    uint8_t input[25];
    for (size_t n = 1; n <= sizeof input; ++n) {
        for (size_t i = 0; i < n; ++i) {
            for (int digit = 0; digit <= 9; ++digit) {
                memset(input, '0' + digit, n);
                for (int byte = 0; byte <= 255; ++byte) {
                    input[i] = (uint8_t)byte;
                    check(input, n);
                }
            }
        }
    }
    printf("%u numeric URL field checks passed\n", checks);
    return 0;
}
