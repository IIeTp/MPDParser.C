#include "mpd-utf8.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Decode by code point and minimum value, independently of the parser's
// leading-byte restrictions and SIMD handling of ASCII and XML whitespace.
static bool reference(const uint8_t *p, const uint8_t *end, bool xml)
{
    while (p < end) {
        uint32_t c = *p++;
        if (c >= 128) {
            if (c < 192 || c >= 248)
                return false;
            const int remaining = c < 224 ? 1 : c < 240 ? 2 : 3;
            const uint32_t minimum = remaining == 1 ? 128 : remaining == 2 ? 2048 : 65536;
            c &= 63u >> remaining;
            for (int i = 0; i < remaining; ++i) {
                if (p == end || (*p & 192) != 128)
                    return false;
                c = c * 64 + (*p++ & 63);
            }
            if (c < minimum || (c >= 0xd800 && c < 0xe000) || c > 0x10ffff)
                return false;
        }
        if (xml && ((c < 32 && c != 9 && c != 10 && c != 13) || c == 0xfffe || c == 0xffff))
            return false;
    }
    return true;
}

static unsigned checks;

static void check(const uint8_t *start, size_t length)
{
    for (int xml = 0; xml <= 1; ++xml) {
        if (mpd_utf8_valid(start, start + length, xml != 0) != reference(start, start + length, xml != 0)) {
            fprintf(stderr, "UTF-8 mismatch in case %u, length %zu, XML %d\n", checks, length, xml);
            exit(EXIT_FAILURE);
        }
        ++checks;
    }
}

// Every lane of a repeated UTF-8 group must still reject malformed data.
// Include XML-specific exclusions and lengths just short of a full load.
static void check_groups(void)
{
    static const uint8_t samples[][4] = {
        {0xc2, 0x80}, {0xdf, 0xbf},
        {0xe0, 0xa0, 0x80}, {0xe1, 0x80, 0x80}, {0xec, 0xbf, 0xbf},
        {0xed, 0x9f, 0xbf}, {0xee, 0x80, 0x80}, {0xef, 0xbf, 0xbd},
        {0xf0, 0x90, 0x80, 0x80}, {0xf3, 0xbf, 0xbf, 0xbf}, {0xf4, 0x8f, 0xbf, 0xbf}
    };
    for (size_t sample = 0; sample < sizeof(samples) / sizeof(samples[0]); ++sample) {
        const uint8_t *units = samples[sample];
        const size_t width = units[0] < 0xe0 ? 2 : units[0] < 0xf0 ? 3 : 4;
        const size_t stride = 16 / width * width;
        for (size_t n = 1; n <= 80; ++n) {
            uint8_t *input = malloc(n);
            if (!input)
                exit(EXIT_FAILURE);
            for (size_t i = 0; i < n; ++i)
                input[i] = units[i % width];
            for (size_t shift = 0; shift < 16 && shift < n; ++shift) {
                for (size_t i = shift; i < n; ++i)
                    input[i] = units[(i - shift) % width];
                check(input + shift, n - shift);
            }
            free(input);
        }
        uint8_t text[64];
        for (size_t i = 0; i < sizeof(text); ++i)
            text[i] = units[i % width];
        for (size_t i = 0; i < 3 * stride; ++i) {
            const uint8_t saved = text[i];
            for (unsigned c = 0; c <= 255; ++c) {
                text[i] = (uint8_t)c;
                check(text, 3 * stride);
                check(text, i + 1);
            }
            text[i] = saved;
        }
    }
}

int main(void)
{
    check_groups();
    const uint8_t run[] = {0xc2, 0x80, 0xe2, 0x82, 0xac, 0xf0, 0x90, 0x80, 0x80};
    uint8_t input[96];
    for (int shift = 0; shift < 16; ++shift) {
        memset(input, 'x', sizeof(input));
        uint8_t *at = input + 15 + shift;
        memcpy(at, run, sizeof(run));
        at += sizeof(run);
        for (int first = 0; first < 256; ++first) {
            for (int next = 0; next < 256; ++next) {
                at[0] = (uint8_t)first;
                at[1] = (uint8_t)next;
                at[2] = 0x80;
                at[3] = 0x80;
                for (int n = 1; n <= 4; ++n)
                    check(input, (size_t)(at - input) + n);
                check(input, sizeof(input));
            }
        }
        // XML forbids U+FFFE and U+FFFF even though both are valid UTF-8.
        // Exercise all neighbouring values after another multibyte run.
        at[0] = 0xef;
        for (int second = 0x80; second <= 0xbf; ++second) {
            at[1] = (uint8_t)second;
            for (int third = 0; third < 256; ++third) {
                at[2] = (uint8_t)third;
                at[3] = 'x';
                check(input, (size_t)(at - input) + 3);
                check(input, sizeof(input));
            }
        }
    }
    // Test controls, whitespace and high bytes at each lane of two full
    // 64-byte groups, with a different starting alignment for each run.
    uint8_t ascii[16 + 2 * 64 + 15];
    memset(ascii, 'x', sizeof(ascii));
    for (size_t shift = 0; shift < 16; ++shift) {
        uint8_t *start = ascii + shift;
        for (size_t offset = 0; offset < 16 + 2 * 64; ++offset) {
            for (int unit = 0; unit <= 255; ++unit) {
                start[offset] = (uint8_t)unit;
                check(start, 16 + 2 * 64);
            }
            start[offset] = 'x';
        }
    }
    // XML permits three forms of whitespace in the prolog. Check all
    // other byte values in the same vector and in the following vectors.
    uint8_t prolog[129];
    memset(prolog, 'x', sizeof(prolog));
    prolog[5] = '\t';
    prolog[28] = '\r';
    prolog[29] = '\n';
    prolog[53] = '\n';
    for (size_t i = 0; i < sizeof(prolog); ++i) {
        const uint8_t saved = prolog[i];
        for (unsigned c = 0; c <= 255; ++c) {
            prolog[i] = (uint8_t)c;
            check(prolog, 63);
            check(prolog, 64);
            check(prolog, 65);
            check(prolog, sizeof(prolog));
        }
        prolog[i] = saved;
    }
    // Alternate long text runs and frequently interrupted lines. Sweep both
    // sides of KiB boundaries with valid and truncated trailing scalars.
    uint8_t document[4096];
    static const uint8_t special[] = {0, 9, 10, 13, 31, 32, 127, 128, 0xc2, 0xf4, 0xff};
    for (size_t stride = 17; stride <= 2048; stride *= 3) {
        memset(document, 'a', sizeof(document));
        for (size_t i = 0; i < sizeof(document); i += stride)
            document[i] = '\n';
        for (size_t k = 1024; k <= 3072; k += 1024) {
            for (size_t i = k - 80; i <= k + 80; ++i) {
                uint8_t saved = document[i];
                for (size_t j = 0; j < sizeof(special); ++j) {
                    document[i] = special[j];
                    check(document, i + 1);
                    check(document, sizeof(document));
                }
                document[i] = saved;
            }
        }
    }
    // Place every possible end of a multibyte run directly on the allocation
    // boundary. Sanitizer builds detect any speculative read past the tail.
    for (size_t n = 1; n <= 128; ++n) {
        uint8_t *exact = malloc(n);
        if (!exact)
            return EXIT_FAILURE;
        for (size_t offset = 0; offset < n; ++offset) {
            memset(exact, ' ', offset);
            for (size_t i = offset; i < n; ++i)
                exact[i] = run[(i - offset) % sizeof(run)];
            check(exact, n);
        }
        free(exact);
    }
    printf("%u UTF-8 and XML validation checks passed\n", checks);
    return EXIT_SUCCESS;
}
