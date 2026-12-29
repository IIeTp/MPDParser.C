#include "dash-c/dash-xml-nesting.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check(const uint8_t *input, int32_t size, size_t shift, int32_t capacity,
    int32_t expected, int32_t name_length, int32_t value)
{
    uint8_t *allocation = malloc(shift + (size_t)size);
    if (!allocation)
        exit(EXIT_FAILURE);
    uint8_t *text = allocation + shift;
    memcpy(text, input, (size_t)size);
    mpd_xml_token tokens[3] = {0};
    int32_t count = mpd_scan_dash_xml_document_utf8(text, size, tokens, capacity);
    ++checks;
    const mpd_xml_token empty = {0};
    // '>' ends the tag immediately and leaves the rest of the input as a text token.
    bool closed = input[3] == '>';
    const mpd_xml_token open = {MPD_XML_OPEN, 0, closed ? 4 : size, 1, 1, closed ? 0 : MPD_XML_EMPTY};
    const mpd_xml_token second = closed ? (mpd_xml_token){MPD_XML_TEXT, 4, size - 4, -1, 0, 0}
                                        : (mpd_xml_token){MPD_XML_ATTRIBUTE, value, 1, 3, name_length, 0};
    if (count != expected || memcmp(text, input, (size_t)size) ||
        memcmp(&tokens[capacity], &empty, sizeof empty) ||
        (expected == 2 && (memcmp(&tokens[0], &open, sizeof open) ||
                          memcmp(&tokens[1], &second, sizeof second)))) {
        fprintf(stderr, "XML syntax mismatch in case %u, %d bytes, name %02x, expected %d, got %d\n",
            checks, size, input[3], expected, count);
        exit(EXIT_FAILURE);
    }
    free(allocation);
}

static void syntax(const char *name, const char *before, const char *after, int quote, size_t shift)
{
    uint8_t input[128];
    int32_t n = snprintf((char *)input, sizeof input, "<x %s%s=%s%cy%c/>", name, before, after, quote, quote);
    if (n < 10 || n >= (int32_t)sizeof input)
        exit(EXIT_FAILURE);
    int32_t len = (int32_t)strlen(name);
    check(input, n, shift, 2, 2, len, n - 4);
    check(input, n, shift, 1, -2, 0, 0);
    for (int32_t split = 3; split < n; ++split)
        check(input, split, shift, 2, -1, 0, 0);
    input[3 + len + strlen(before)] = '!';
    check(input, n, shift, 2, -1, 0, 0);
}

int main(void)
{
    static const char *const blanks[] = {"", " ", "\t", "\r", "\n", " \t\r\n "};
    static const char *const names[] = {"A", "_", "t", "d", "r", "x1", "x:y", "_a-b.c",
        "\xc3\xa9", "\xe4\xb8\xad", "\xf0\x90\x80\x80"};
    for (size_t shift = 0; shift < 16; ++shift) {
        for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
            for (size_t a = 0; a < sizeof blanks / sizeof *blanks; ++a)
                for (size_t b = 0; b < sizeof blanks / sizeof *blanks; ++b) {
                    syntax(names[i], blanks[a], blanks[b], '\'', shift);
                    syntax(names[i], blanks[a], blanks[b], '"', shift);
                }
        for (int first = 0; first < 256; ++first) {
            uint8_t text[] = "<x d='y'/>";
            text[3] = (uint8_t)first;
            const bool valid = (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') ||
                first == ':' || first == '_' || first == '>';
            check(text, 10, shift, 2, valid ? 2 : -1, 1, 6);
            text[5] = text[7] = '"';
            check(text, 10, shift, 2, valid ? 2 : -1, 1, 6);
            text[3] = 'd';
            text[5] = text[7] = (uint8_t)first;
            check(text, 10, shift, 2, first == '\'' || first == '"' ? 2 : -1, 1, 6);
        }
    }
    printf("%u XML assignment syntax checks passed\n", checks);
    return 0;
}
