#include "dash-c/dash-url-entropy.h"

#include <stdio.h>
#include <string.h>

enum { capacity = 8464 };
static uint8_t input[capacity], packed[capacity], reference[capacity], decoded[capacity], scratch[capacity];
static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static uint32_t random_state = UINT32_C(0x1dfa7e23);

#define CHECK(condition)                                                                        \
    do {                                                                                        \
        if (!(condition)) {                                                                     \
            fprintf(stderr, "DASH URL entropy check failed at %d: %s\n", __LINE__, #condition);    \
            return 1;                                                                           \
        }                                                                                       \
    } while (false)

static uint32_t next_random(void)
{
    uint32_t value = random_state;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    return random_state = value;
}

static int32_t reference_pack(const uint8_t *text, int32_t size, uint8_t *output)
{
    const int32_t count = size / 4 * 3;
    for (int32_t i = 0, used = 0; size - i >= 4; i += 4) {
        uint32_t word = 0;
        for (int32_t j = 0; j < 4; ++j) {
            const char *found = strchr(alphabet, text[i + j]);
            if (!found || *found == '\0')
                return -1;
            word = (word << 6) | (uint32_t)(found - alphabet);
        }
        output[used++] = (uint8_t)(word >> 16);
        output[used++] = (uint8_t)(word >> 8);
        output[used++] = (uint8_t)word;
    }
    return count;
}

static int check_alphabet(void)
{
    for (int32_t count = 0; count <= 271; ++count) {
        for (int32_t i = 0; i < count; ++i)
            input[i] = (uint8_t)alphabet[i < 64 ? i : next_random() & 63];
        const int32_t expected = reference_pack(input, count, reference);
        memset(packed, 0x5c, sizeof packed);
        CHECK(expected >= 0);
        CHECK(mpd_url_base64url_pack_prefix(input, count, packed + 1) == count);
        CHECK(packed[0] == 0x5c && packed[expected + 1] == 0x5c);
        CHECK(memcmp(packed + 1, reference, (size_t)expected) == 0);
        CHECK(mpd_url_base64url_read(input, count, NULL) == (count % 4 == 0));
        CHECK(mpd_url_base64url_read(input, count / 4 * 4, packed + 1));
        CHECK(memcmp(packed + 1, reference, (size_t)expected) == 0);
        memset(decoded, 0x5c, sizeof decoded);
        mpd_url_base64url_write(decoded + 1, packed + 1, expected);
        CHECK(decoded[0] == 0x5c && decoded[count / 4 * 4 + 1] == 0x5c &&
            memcmp(decoded + 1, input, (size_t)(count / 4 * 4)) == 0);

        if (count > 0) {
            const int32_t bad = (int32_t)(next_random() % (uint32_t)count);
            input[bad] = (uint8_t)(count & 1 ? '+' : 0xe9);
            const int32_t kept = reference_pack(input, bad, reference);
            memset(packed, 0x5c, sizeof packed);
            CHECK(kept >= 0 && mpd_url_base64url_pack_prefix(input, count, packed + 1) == bad);
            CHECK(memcmp(packed + 1, reference, (size_t)kept) == 0 && packed[kept + 1] == 0x5c);
            if (count % 4 == 0)
                CHECK(!mpd_url_base64url_read(input, count, NULL));
        }
    }
    return 0;
}

static int check_packet(int32_t run_length)
{
    static const char prefix[] = "https://example.test/a/path/";
    static const char suffix[] = ".m4s?p=4&token=/sign+text?view=1";
    const int32_t head = sizeof prefix - 1, tail = sizeof suffix - 1;
    const int32_t length = head + run_length + tail;
    memcpy(input, prefix, (size_t)head);
    for (int32_t i = 0; i < run_length; ++i)
        input[head + i] = (uint8_t)alphabet[next_random() & 63];
    memcpy(input + head + run_length, suffix, (size_t)tail);

    const int32_t wanted = length - run_length / 4 + (int32_t)sizeof(dash_url_entropy_header);
    memset(packed, 0xa5, sizeof packed);
    CHECK(dash_url_store_entropy(input, length, scratch, sizeof scratch, NULL, 0) == MPD_DASH_CAPACITY);
    CHECK(dash_url_store_entropy(input, length, scratch, sizeof scratch, packed + 1, wanted - 1) == MPD_DASH_CAPACITY);
    for (int32_t i = 0; i < wanted + 2; ++i)
        CHECK(packed[i] == 0xa5);

    CHECK(dash_url_store_entropy(input, length, scratch, sizeof scratch, packed + 1, wanted) == wanted);
    CHECK(packed[0] == 0xa5 && packed[wanted + 1] == 0xa5);
    dash_url_entropy_view view;
    CHECK(dash_url_read_entropy(packed + 1, wanted, &view));
    CHECK(view.length == length && view.prefix_bytes == head && view.packed_bytes == run_length / 4 * 3);
    CHECK(view.suffix_bytes == tail + run_length % 4);
    memset(decoded, 0x5c, sizeof decoded);
    dash_url_write_entropy(&view, decoded + 1);
    CHECK(decoded[0] == 0x5c && decoded[length + 1] == 0x5c &&
        memcmp(decoded + 1, input, (size_t)length) == 0);
    return 0;
}

static int check_rejection(void)
{
    const int32_t run = dash_url_entropy_min_chars - 1;
    memset(input, 'q', (size_t)(run * 2 + 1));
    input[run] = '%';
    memset(packed, 0x5c, sizeof packed);
    CHECK(dash_url_store_entropy(input, run * 2 + 1, scratch, sizeof scratch, packed, sizeof packed) == 0);
    CHECK(dash_url_store_entropy(input, run * 2 + 1, scratch, 0, packed, sizeof packed) == 0);
    CHECK(packed[0] == 0x5c);

    dash_url_entropy_view view;
    const dash_url_entropy_header bad[] = {
        {.prefix_bytes = -1, .packed_bytes = 3},
        {.prefix_bytes = 1, .packed_bytes = 0},
        {.prefix_bytes = 1, .packed_bytes = INT32_MAX},
        {.prefix_bytes = 1, .packed_bytes = 4},
        {.prefix_bytes = 16, .packed_bytes = 3},
        {.prefix_bytes = INT32_MAX, .packed_bytes = 3}
    };
    CHECK(!dash_url_read_entropy(NULL, 16, &view));
    CHECK(!dash_url_read_entropy(packed + 1, (int32_t)sizeof(dash_url_entropy_header) - 1, &view));
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) {
        memcpy(packed + 1, &bad[i], sizeof bad[i]);
        CHECK(!dash_url_read_entropy(packed + 1, 16, &view));
    }
    return 0;
}

int main(void)
{
    CHECK(check_alphabet() == 0);
    CHECK(check_rejection() == 0);
    for (int32_t tail = 0; tail < 4; ++tail) {
        CHECK(check_packet(dash_url_entropy_min_chars + tail) == 0);
        CHECK(check_packet(8192 + tail) == 0);
    }
    puts("DASH URL alphabet packing, bounds and round trips passed");
    return 0;
}
