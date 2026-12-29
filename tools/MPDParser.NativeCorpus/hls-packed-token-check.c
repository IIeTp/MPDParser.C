#include "hls-c/hls-url-packed.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Verify the stored bytes independently of the reader, including empty
// spans on either side of the token and a shared directory supplied by the caller.
static void check(int left, int right, bool shared, bool base64)
{
    uint8_t layout[] = "a/#x?t=";
    uint8_t url[160], body[144], expected[144];
    const int bytes = base64 ? 12 : 8;
    const int unit = left + bytes + right;
    hls_packed_view view = {
        .layout = layout, .body = body + 1, .shared_head = shared ? 2 : 0,
        .header = {.mode = hls_packed_affixes, .count = 1, .head = 2, .tail = 2,
                   .unit = unit, .body = unit, .token_suffix = (uint16_t)(right + 2),
                   .token_flags = base64 ? hls_packed_base64url : 0,
                   .affix_token_bytes = (uint16_t)bytes, .affix_token_prefix = 3}
    };
    memcpy(url, "a/", 2);
    memset(url + 2, 'p', (size_t)left);
    memcpy(url + 2 + left, "?t=", 3);
    uint8_t *token = url + 5 + left;
    memset(token, base64 ? 'A' : '0', 16);
    memset(token + 16, 's', (size_t)right);
    memcpy(token + 16 + right, "#x", 2);
    const int length = 23 + left + right;
    const int size = shared ? ~(length - 2) : length;
    memset(expected, 0x7d, sizeof expected);
    memset(body, 0x7d, sizeof body);
    memset(expected + 1, 'p', (size_t)left);
    memset(expected + 1 + left, 0, (size_t)bytes);
    memset(expected + 1 + left + bytes, 's', (size_t)right);
    if (hls_packed_store(&view, 0, url + view.shared_head, size) ||
        memcmp(expected, body, sizeof body))
        goto failed;
    token[15] = '!';
    if (hls_packed_store(&view, 0, url + view.shared_head, size) == MPD_HLS_INVALID)
        return;
failed:
    fprintf(stderr, "HLS packed token mismatch at %d, %d, shared %d, base64 %d\n", left, right, shared, base64);
    exit(EXIT_FAILURE);
}

int main(void)
{
    unsigned checks = 0;
    for (int flags = 0; flags < 4; ++flags)
        for (int left = 0; left <= 64; ++left)
            for (int right = 0; right <= 64; ++right) {
                check(left, right, flags & 1, flags & 2);
                ++checks;
            }
    printf("%u packed HLS token checks passed\n", checks);
    return EXIT_SUCCESS;
}
