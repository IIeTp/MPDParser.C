#include "dash-c/dash-xml-nesting.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check(const uint8_t *input, int32_t size, int32_t kind, int32_t consumed)
{
    mpd_xml_token token = {0};
    const int32_t count = mpd_scan_dash_xml_document_utf8(input, size, &token, 1);
    ++checks;
    if (consumed < 0 ? count == -1 : count == 1 && token.offset == 0 &&
        token.length == consumed && token.kind == kind)
        return;
    fprintf(stderr, "XML text mismatch in case %u, length %d, kind %d, expected %d, got %d/%d\n",
            checks, size, kind, consumed, count, token.length);
    exit(EXIT_FAILURE);
}

// End the allocation exactly at the input boundary for sanitizer builds.
static void check_length(int32_t n, size_t shift)
{
    static const char begin[] = "<![CDATA[";
    const int32_t prefix = sizeof begin - 1;
    const int32_t size = prefix + n + 3;
    uint8_t *block = malloc(shift + (size_t)size);
    if (!block)
        exit(EXIT_FAILURE);
    uint8_t *input = block + shift;
    uint8_t *text = input + prefix;
    memcpy(input, begin, (size_t)prefix);
    for (unsigned pattern = 0; pattern < 5; ++pattern) {
        const char *repeating = (const char *[]){"a", "]", "]>", "]]x", "<&>"}[pattern];
        for (int32_t i = 0; i < n; ++i)
            text[i] = (uint8_t)repeating[i % strlen(repeating)];
        memcpy(text + n, "]]>", 3);
        check(input, size, MPD_XML_CDATA, size);
        for (int32_t tail = 1; tail <= 3; ++tail)
            check(input, size - tail, MPD_XML_CDATA, -1);
        if (pattern < 4) {
            check(text, n + 3, MPD_XML_TEXT, -1);
            if (n)
                check(text, n, MPD_XML_TEXT, n);
        }
    }
    // A false pair before the closing sequence must not terminate CDATA.
    memset(text, 'x', (size_t)n);
    for (int32_t i = 0; i + 2 < n; ++i) {
        memcpy(text + i, "]]x", 3);
        check(input, size, MPD_XML_CDATA, size);
        text[i + 2] = '>';
        check(input, size, MPD_XML_CDATA, -1);
        memset(text + i, 'x', 3);
    }
    free(block);
}

int main(void)
{
    for (size_t shift = 0; shift < 16; ++shift)
        for (int32_t n = 0; n <= 130; ++n)
            check_length(n, shift);
    check_length(4097, 7);
    printf("%u XML text and CDATA checks passed\n", checks);
    return 0;
}
