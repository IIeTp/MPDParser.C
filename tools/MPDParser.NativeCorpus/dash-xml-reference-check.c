#include "dash-c/dash-xml-nesting.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check(bool attribute, size_t prefix, const char *suffix)
{
    uint8_t input[256];
    const char *opening = attribute ? "<MPD data='" : "<MPD>";
    const char *closing = attribute ? "'/>" : "</MPD>";
    const size_t start = strlen(opening);
    const size_t size = prefix + strlen(suffix);
    const size_t length = start + size + strlen(closing);
    if (length > sizeof input)
        abort();
    memcpy(input, opening, start);
    memset(input + start, 'a', prefix);
    memcpy(input + start + prefix, suffix, strlen(suffix));
    memcpy(input + start + size, closing, strlen(closing));

    mpd_xml_token tokens[8];
    mpd_xml_resolved names[8];
    mpd_xml_binding scope[8];
    mpd_xml_name stack[8];
    const int32_t count = mpd_scan_dash_xml_document_utf8(input, (int32_t)length, tokens, 8);
    const bool valid = mpd_validate_dash_xml_value_utf8(input + start, (int32_t)size, attribute) >= 0;
    ++checks;
    if (count < 1)
        goto failed;
    for (int known = 0; known < 2; ++known) {
        const int32_t status = dash_resolve_document_xml_names(input, (int32_t)length, tokens, count, names,
            scope, 8, stack, 8, NULL, NULL, known);
        if ((status >= 0) != valid)
            goto failed;
    }
    // Externally supplied spans may describe a different literal prefix.
    // A reference later in the value still requires checking the whole value.
    if (prefix && valid && strchr(suffix, '&')) {
        input[start] = '<';
        if (mpd_resolve_dash_xml_names_utf8(input, (int32_t)length, tokens, count, names, scope, 8) >= 0)
            goto failed;
    }
    return;
failed:
    fprintf(stderr, "XML reference mismatch at prefix %zu, attribute %d, suffix %s\n", prefix, attribute, suffix);
    exit(EXIT_FAILURE);
}

int main(void)
{
    static const char *const values[] = {
        "", "z", "&", "&amp;", "&amp", "&quot;&lt;", "&#9;", "&#x10ffff;", "&#x110000;",
        "&#xD800;", "&#xFFFE;", "&#0;", "&amp;more&missing;", "&&amp;", "&#99999999999;",
        "&#x;", "&amp;\r\n&amp;", "\xc3\xa9&#x20;\xe2\x82\xac", "&#x1F680;&amp;end"
    };
    for (size_t n = 0; n <= 160; ++n)
        for (size_t i = 0; i < sizeof values / sizeof values[0]; ++i) {
            check(true, n, values[i]);
            check(false, n, values[i]);
        }
    printf("%u DASH XML reference checks passed\n", checks);
    return EXIT_SUCCESS;
}
