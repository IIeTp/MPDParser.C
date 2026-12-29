#include "mpd-dash-utf8.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

// Feed the standalone resolver exact spans, including malformed names
// which a preceding XML tokenizer might already have rejected.
static void check(const char *text, int32_t n, size_t shift, int32_t prefix)
{
    uint8_t *block = malloc(shift + (size_t)n + 1);
    if (!block)
        exit(EXIT_FAILURE);
    uint8_t *source = block + shift;
    source[0] = 'a';
    memcpy(source + 1, text, (size_t)n);
    for (int32_t attr = 0; attr < 2; ++attr) {
        mpd_xml_token tokens[2] = {{MPD_XML_OPEN, 0, 0, 0, 1, MPD_XML_EMPTY}};
        tokens[attr] = attr ? (mpd_xml_token){MPD_XML_ATTRIBUTE, 0, 0, 1, n, 0}
                            : (mpd_xml_token){MPD_XML_OPEN, 0, 0, 1, n, MPD_XML_EMPTY};
        mpd_xml_resolved names[2] = {0};
        mpd_xml_binding scope[2] = {0};
        const int32_t status = mpd_resolve_dash_xml_names_utf8(source, n + 1, tokens, attr + 1, names, scope, 2);
        ++checks;
        if (prefix < 0 ? status < 0 : status >= 0 && names[attr].local_offset == 1 + prefix &&
            names[attr].local_length == n - prefix && names[attr].namespace_id == (prefix ? 2 : 0))
            continue;
        fprintf(stderr, "QName failure at %u, length %d, attr %d, prefix %d, result %d\n",
                checks, n, attr, prefix, status);
        exit(EXIT_FAILURE);
    }
    free(block);
}

int main(void)
{
    static const char *const invalid[] = {
        "", ":", ":a", "xml:", "xml::", "xml:.x", "xml:-x", "xml:0", "xml:9",
        "xml:\xc2\xb7", "xml:\xcc\x80", "xml:\xcd\xaf", "xml:\xe2\x80\xbf",
        "xml:\xe2\x81\x80", "xml:\xc2", "xml:\xf0\x80\x80\x80", "other:x"
    };
    for (size_t shift = 0; shift < 16; ++shift) {
        for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i)
            check(invalid[i], (int32_t)strlen(invalid[i]), shift, -1);
        check("xml:\xc3\xa9", 6, shift, 4);
        check("xml:\xe2\x82\xac", 7, shift, 4);
        check("xml:\xf0\x90\x80\x80", 8, shift, 4);
        for (int32_t n = 1; n <= 256; ++n) {
            char name[260];
            memcpy(name, "xml:", 4);
            memset(name + 4, 'x', (size_t)n);
            check(name + 4, n, shift, 0);
            check(name, n + 4, shift, 4);
            name[n + 3] = ':';
            check(name, n + 4, shift, -1);
        }
    }
    printf("%u DASH XML QName checks passed\n", checks);
    return EXIT_SUCCESS;
}
