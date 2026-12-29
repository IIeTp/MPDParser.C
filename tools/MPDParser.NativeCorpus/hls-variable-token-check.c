#include "hls-c/mpd_hls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    variable_token tokens[4];
    int32_t count, stop;
} collected_tokens;

static int32_t collect(void *state, variable_token value)
{
    collected_tokens *out = state;
    if (out->count >= 4)
        return MPD_HLS_CAPACITY;
    out->tokens[out->count++] = value;
    return out->count == out->stop ? 17 : 0;
}

static unsigned checks;

static void check(const uint8_t *input, int32_t length, int32_t start, int32_t hint,
    const variable_token *expected, int32_t count)
{
    const mpd_hls_line slice = {start, length - start};
    for (int32_t stop = 0; stop <= count; ++stop) {
        collected_tokens found = {.stop = stop};
        const int32_t status = mpd_hls_visit_variable_line_utf8(input, slice, hint, collect, &found);
        const int32_t wanted = stop ? stop : count;
        if (status != (stop ? 17 : 0) || found.count != wanted ||
            (wanted && memcmp(found.tokens, expected, (size_t)wanted * sizeof(*expected)))) {
            fprintf(stderr, "HLS variable case %u failed at hint %d, stop %d\n", checks, hint, stop);
            exit(EXIT_FAILURE);
        }
        ++checks;
    }
}

int main(void)
{
    static const char *const tails[] = {"{", "{$", "{$x", "{$x}", "{$x}{$y}", "{{x}{$a}", "{$a}xx{$b}{"};
    for (int32_t offset = 0; offset < 16; ++offset) {
        for (int32_t prefix = 0; prefix <= 64; ++prefix) {
            for (size_t i = 0; i < sizeof(tails) / sizeof(*tails); ++i) {
                const int32_t at = offset + prefix;
                const int32_t size = at + (int32_t)strlen(tails[i]);
                uint8_t *input = malloc((size_t)size);
                if (!input)
                    return EXIT_FAILURE;
                memset(input, 'a', (size_t)at);
                memcpy(input + at, tails[i], (size_t)(size - at));
                variable_token expected[] = {{VARIABLE_REFERENCE, at, 4}, {VARIABLE_REFERENCE, at + 4, 4}};
                int32_t count = i == 0 ? 0 : (i == 4 || i == 6) ? 2 : 1;
                if (i == 1 || i == 2)
                    expected[0] = (variable_token){VARIABLE_UNTERMINATED_REFERENCE, 0, 0};
                if (i == 5)
                    expected[0].start += 4;
                if (i == 6)
                    expected[1].start += 2;
                check(input, size, offset, -1, expected, count);
                check(input, size, offset, i == 5 ? at + 4 : at, expected, count);
                free(input);
            }
        }
    }
    const char tag[] = "#EXT-X-KEY:METHOD={$skip},URI=\"{$key}{$id}\",IV=0x{$iv}";
    const variable_token expected[] = {
        {VARIABLE_REFERENCE, (int32_t)(strstr(tag, "{$key}") - tag), 6},
        {VARIABLE_REFERENCE, (int32_t)(strstr(tag, "{$id}") - tag), 5},
        {VARIABLE_REFERENCE, (int32_t)(strstr(tag, "{$iv}") - tag), 5}
    };
    check((const uint8_t *)tag, sizeof(tag) - 1, 0, -1, expected, 3);
    check((const uint8_t *)tag, sizeof(tag) - 1, 0, (int32_t)(strstr(tag, "{$skip}") - tag), expected, 3);
    static const char *const whitespace[] = {"", " ", "\r", "\t", "\xc2\xa0", "\xe2\x80\x83", "\xe3\x80\x80"};
    static const char *const fragments[] = {
        "", "file-{$x}", "{$x}", "#comment {$x}", "#EXT-X-DEFINE", "#EXT-X-DEFINE:NAME=\"x\",VALUE=\"v\"",
        "#EXT-X-KEY:URI=\"{$x}\"", "#EXT-X-KEY:URI={$x}"
    };
    for (size_t left = 0; left < sizeof(whitespace) / sizeof(*whitespace); ++left) {
        for (size_t right = 0; right < sizeof(whitespace) / sizeof(*whitespace); ++right) {
            for (size_t i = 0; i < sizeof(fragments) / sizeof(*fragments); ++i) {
                char input[96];
                const int n = snprintf(input, sizeof(input), "xx%s%s%s", whitespace[left], fragments[i], whitespace[right]);
                if (n < 0 || (size_t)n >= sizeof(input))
                    return EXIT_FAILURE;
                const char *reference = strstr(input, "{$x}");
                const int32_t hint = reference ? (int32_t)(reference - input) : -1;
                variable_token value = {0};
                if (i == 1 || i == 2 || i == 6)
                    value = (variable_token){VARIABLE_REFERENCE, hint, 4};
                if (i == 4)
                    value = (variable_token){VARIABLE_INVALID_DECLARATION, 0, 0};
                if (i == 5)
                    value = (variable_token){VARIABLE_DEFINITION, (int32_t)strlen(whitespace[left]) + 16,
                        (int32_t)strlen(fragments[i]) - 14};
                check((const uint8_t *)input, n, 2, -1, &value, value.kind != 0);
                if (hint >= 0)
                    check((const uint8_t *)input, n, 2, hint, &value, value.kind != 0);
            }
        }
    }
    printf("%u HLS variable token checks passed\n", checks);
    return EXIT_SUCCESS;
}
