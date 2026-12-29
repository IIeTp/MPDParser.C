#include "dash-c/dash-xml-nesting.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

// XML 1.0, productions 4 and 4a. Build one empty element with the tested
// character at the start of its name or immediately after a valid letter.
static bool accepted(uint32_t c, bool first)
{
    static const uint32_t ranges[][2] = {
        {':', ':'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}, {0xc0, 0xd6}, {0xd8, 0xf6},
        {0xf8, 0x2ff}, {0x370, 0x37d}, {0x37f, 0x1fff}, {0x200c, 0x200d},
        {0x2070, 0x218f}, {0x2c00, 0x2fef}, {0x3001, 0xd7ff}, {0xf900, 0xfdcf},
        {0xfdf0, 0xfffd}, {0x10000, 0xeffff}
    };
    for (size_t i = 0; i < sizeof ranges / sizeof *ranges; ++i)
        if (c >= ranges[i][0] && c <= ranges[i][1])
            return true;
    return !first && (c == '-' || c == '.' || (c >= '0' && c <= '9') || c == 0xb7 ||
        (c >= 0x300 && c <= 0x36f) || (c >= 0x203f && c <= 0x2040));
}

static void check(uint32_t c, const uint8_t *bytes, int width, bool first)
{
    uint8_t text[9] = {'<', 'a'};
    int start = first ? 1 : 2;
    memcpy(text + start, bytes, (size_t)width);
    text[start + width] = '/';
    text[start + width + 1] = '>';
    mpd_xml_token token;
    const int32_t count = mpd_scan_dash_xml_document_utf8(text, start + width + 2, &token, 1);
    bool parsed = count == 1 && token.kind == MPD_XML_OPEN && token.name_offset == 1 &&
        token.name_length == start + width - 1;
    if (parsed != accepted(c, first)) {
        fprintf(stderr, "XML name mismatch for U+%04x, first %d\n", (unsigned)c, first);
        exit(EXIT_FAILURE);
    }
    ++checks;
}

int main(void)
{
    for (uint32_t c = 0; c <= 0x10ffff; ++c) {
        // Include surrogate encodings to exercise the invalid UTF-8 path.
        const int width = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        static const uint8_t head[] = {0, 0, 0xc0, 0xe0, 0xf0};
        uint8_t bytes[4];
        uint32_t bits = c;
        for (int n = width - 1; n > 0; --n) {
            bytes[n] = (uint8_t)(0x80 | (bits & 63));
            bits >>= 6;
        }
        bytes[0] = (uint8_t)(head[width] | bits);
        check(c, bytes, width, true);
        check(c, bytes, width, false);
    }
    printf("%u XML name checks passed\n", checks);
    return 0;
}
