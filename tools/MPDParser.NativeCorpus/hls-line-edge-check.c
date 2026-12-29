#include "hls-c/mpd_hls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check(const uint8_t *input, size_t length, size_t shift)
{
    // The full whitespace reader supplies the reference, including malformed UTF-8.
    const uint8_t *left = input, *right = input + length;
    mpd_trim_utf8(&left, &right);
    uint8_t *source = malloc(shift + length);
    if (!source)
        exit(EXIT_FAILURE);
    memset(source, 0xa5, shift);
    memcpy(source + shift, input, length);
    mpd_hls_line line = {-1, -1};
    bool kept = mpd_hls_trim_line_utf8(source, source + shift, source + shift + length, &line);
    ++checks;
    bool wrong_span = kept && (line.start != (int32_t)shift + (left - input) || line.length != right - left);
    if (kept != (left != right) || wrong_span || memcmp(source + shift, input, length) ||
        source[shift - 1] != 0xa5) {
        fprintf(stderr, "HLS line edge mismatch in case %u, length %zu, shift %zu\n", checks, length, shift);
        exit(EXIT_FAILURE);
    }
    free(source);
}

int main(void)
{
    const size_t widths[] = {2, 3, 7, 32};
    uint8_t text[32] = {0};
    check(text, 0, 1);
    for (unsigned first = 0; first < 256; ++first) {
        text[0] = (uint8_t)first;
        check(text, 1, 1 + first % 16);
        for (unsigned last = 0; last < 256; ++last) {
            for (size_t w = 0; w < sizeof widths / sizeof *widths; ++w) {
                const size_t n = widths[w];
                memset(text + 1, 'x', n - 2);
                text[n - 1] = (uint8_t)last;
                check(text, n, 1 + ((first ^ last) % 16));
            }
        }
    }
    const char *const blanks[] = {"", "\r", "\n", " ", "\t ", "\r\n", "\xc2\xa0",
        "\xe2\x80\x80", "\xe2\x80\x89", "\xe2\x80\xa8", "\xe3\x80\x80", " \t\r\n"};
    for (size_t i = 0; i < sizeof blanks / sizeof *blanks; ++i)
        for (size_t j = 0; j < sizeof blanks / sizeof *blanks; ++j)
            for (size_t shift = 1; shift <= 16; ++shift)
                for (int body = 0; body < 2; ++body) {
                    int n = snprintf((char *)text, sizeof text, "%s%s%s", blanks[i], body ? "a" : "", blanks[j]);
                    if (n < 0 || (size_t)n >= sizeof text)
                        exit(EXIT_FAILURE);
                    check(text, (size_t)n, shift);
                }
    printf("%u HLS line edge checks passed\n", checks);
    return 0;
}
