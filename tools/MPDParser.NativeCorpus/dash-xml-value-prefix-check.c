#include <stdio.h>
#include <string.h>

#include "mpdparser.h"

enum { text = 0, attribute = 1, cdata = 2, invalid = -1, capacity = -2 };

typedef struct {
    const char *input, *decoded;
    int32_t mode;
} value_case;

static int check_case(const value_case *entry, int32_t offset)
{
    uint8_t input[128], expected[128], output[129];
    memset(input, 'x', (size_t)offset);
    const size_t input_tail = strlen(entry->input);
    memcpy(input + offset, entry->input, input_tail);
    const int32_t input_size = offset + (int32_t)input_tail;

    if (!entry->decoded) {
        return mpd_validate_dash_xml_value_utf8(input, input_size, entry->mode) == invalid &&
            mpd_decode_dash_xml_value_utf8(input, input_size, output, sizeof output, entry->mode) == invalid &&
            mpd_decode_dash_xml_value_utf8(input, input_size, output, offset, entry->mode) == invalid &&
            (offset == 0 ||
             mpd_decode_dash_xml_value_utf8(input, input_size, output, offset - 1, entry->mode) == capacity);
    }

    memset(expected, 'x', (size_t)offset);
    const size_t decoded_tail = strlen(entry->decoded);
    memcpy(expected + offset, entry->decoded, decoded_tail);
    const int32_t decoded_size = offset + (int32_t)decoded_tail;
    if (mpd_validate_dash_xml_value_utf8(input, input_size, entry->mode) != decoded_size)
        return 0;

    memset(output, 0x5c, sizeof output);
    if (mpd_decode_dash_xml_value_utf8(input, input_size, output, decoded_size, entry->mode) != decoded_size ||
        memcmp(output, expected, (size_t)decoded_size) != 0 || output[decoded_size] != 0x5c)
        return 0;

    memcpy(output, input, (size_t)input_size);
    if (mpd_decode_dash_xml_value_utf8(output, input_size, output, input_size, entry->mode) != decoded_size ||
        memcmp(output, expected, (size_t)decoded_size) != 0)
        return 0;

    memset(output, 0x5c, sizeof output);
    return decoded_size == 0 ||
        (mpd_decode_dash_xml_value_utf8(input, input_size, output, decoded_size - 1, entry->mode) == capacity &&
         output[decoded_size - 1] == 0x5c);
}

static int check_tail_bytes(void)
{
    uint8_t bytes[64], output[64];
    unsigned checks = 0;
    for (int32_t mode = text; mode <= cdata; ++mode) {
        for (int32_t prefix = 0; prefix < 32; ++prefix) {
            for (int32_t tail = 0; tail < 16; ++tail) {
                const int32_t size = prefix + 1 + tail;
                uint8_t *input = bytes + sizeof bytes - size;
                memset(input, 'x', (size_t)size);
                for (int byte = 0; byte <= 255; ++byte) {
                    input[prefix] = (uint8_t)byte;
                    const int32_t result = mpd_validate_dash_xml_value_utf8(input, size, mode);
                    if (mpd_decode_dash_xml_value_utf8(input, size, output, size, mode) != result) {
                        fprintf(stderr, "XML value mismatch at byte %d, prefix %d, tail %d, mode %d\n",
                            byte, (int)prefix, (int)tail, (int)mode);
                        return 1;
                    }
                    ++checks;
                }
            }
        }
    }
    printf("%u XML value tail checks passed\n", checks);
    return 0;
}

int main(void)
{
    const value_case cases[] = {
        {"", "", text},
        {"&amp;token=%2F0#track", "&token=%2F0#track", attribute},
        {"&amp;&#38;&#x026;", "&&&", attribute},
        {"x&lt;&gt;&apos;&quot;123&#65;&#x41;y", "x<>'\"123AAy", text},
        {"&quot;&#000039;&amp;&apos;", "\"'&'", attribute},
        {"&#65536;&#x10ffff;", "\xf0\x90\x80\x80\xf4\x8f\xbf\xbf", text},
        {"&#xD;&#10;&#9;", "\r\n\t", attribute},
        {"&amp;&#38;&#x26;", "&amp;&#38;&#x26;", cdata},
        {"&#10;\r\n\t \xc3\xa9", "\n   \xc3\xa9", attribute},
        {"&amp;<x", "&amp;<x", cdata},
        {"]]>tail", "]]>tail", attribute},
        {"&#93;]>tail", "]]>tail", text},
        {"\r\n&amp;end", "\n&end", text},
        {"&lt;x", "<x", text},
        {"\xc0\xaf", NULL, text},
        {"\xef\xbf\xbe", NULL, attribute},
        {"\x01" "end", NULL, cdata},
        {"&amp", NULL, attribute},
        {"<x", NULL, attribute},
        {"]]>tail", NULL, text},
        {"]]>tail", NULL, cdata},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        for (int32_t offset = 0; offset < 80; ++offset) {
            if (!check_case(cases + i, offset)) {
                fprintf(stderr, "XML value case %zu failed at offset %d\n", i, (int)offset);
                return 1;
            }
        }
    }
    return check_tail_bytes();
}
