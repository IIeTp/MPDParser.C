#include "dash-c/dash-xml-nesting.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check(const uint8_t *input, int32_t size, int32_t expected)
{
    mpd_xml_token tokens[2] = {0};
    const int32_t count = mpd_scan_dash_xml_document_utf8(input, size, tokens, expected == -2 ? 1 : 2);
    ++checks;
    if (count == expected && (expected < 0 ||
        (tokens[0].kind == MPD_XML_OPEN && tokens[0].length == size &&
         tokens[1].kind == MPD_XML_ATTRIBUTE && tokens[1].offset == 6 && tokens[1].length == size - 9 &&
         tokens[1].name_offset == 3 && tokens[1].name_length == 1)))
        return;
    fprintf(stderr, "XML attribute mismatch in case %u, size %d, expected %d, got %d/%d\n",
        checks, size, expected, count, tokens[1].length);
    exit(EXIT_FAILURE);
}

static void check_length(int32_t n, size_t shift, uint8_t quote)
{
    // Both the terminated and truncated input end at the allocation boundary.
    for (int closed = 0; closed <= 1; ++closed) {
        const int32_t size = 6 + n + 3 * closed;
        uint8_t *allocation = malloc(shift + (size_t)size);
        if (!allocation)
            exit(EXIT_FAILURE);
        uint8_t *input = allocation + shift;
        memcpy(input, "<a b=", 5);
        input[5] = quote;
        uint8_t *body = input + 6;
        memset(body, quote == '"' ? '\'' : '"', (size_t)n);
        if (!closed) {
            check(input, size, -1);
        } else {
            body[n] = quote;
            body[n + 1] = '/';
            body[n + 2] = '>';
            check(input, size, 2);
            check(input, size, -2);
            for (int32_t i = 0; i < n; ++i) {
                uint8_t original = body[i];
                body[i] = '<';
                check(input, size, -1);
                body[i] = quote;
                check(input, size, -1);
                body[i] = original;
            }
        }
        free(allocation);
    }
}

int main(void)
{
    for (size_t shift = 0; shift < 16; ++shift)
        for (int32_t n = 0; n <= 130; ++n) {
            check_length(n, shift, '"');
            check_length(n, shift, '\'');
        }
    check_length(4097, 7, '"');
    check_length(4097, 9, '\'');
    printf("%u XML attribute boundary checks passed\n", checks);
    return 0;
}
