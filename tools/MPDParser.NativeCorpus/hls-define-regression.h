#ifndef MPD_HLS_DEFINE_REGRESSION_H
#define MPD_HLS_DEFINE_REGRESSION_H

#include <stdio.h>
#include <string.h>

#include "mpd-hls-document.h"

static bool hls_test_expansion_measure(
    int32_t (*measure)(const uint8_t *, int32_t, const mpd_hls_variable_options *,
        mpd_hls_variable *, int32_t, mpd_hls_expansion_requirements *),
    typeof(&mpd_hls_expand_with_context_utf8) expand)
{
    if (!measure) {
        fputs("Missing HLS expansion measurement export.\n", stderr);
        return false;
    }

    #define DEFINITIONS "#EXTM3U\r\n#EXT-X-DEFINE:NAME=\"dir\",VALUE=\"abcdef\"\r\n" \
        "#EXT-X-DEFINE:IMPORT=\"lang\"\r\n#EXT-X-DEFINE:QUERYPARAM=\"sig\"\r\n" \
        "#EXT-X-DEFINE:REQ-NEW=YES,NAME=\"ghost\"\r\n# comment {$undefined}\r\n"
    static const uint8_t definitions[] = DEFINITIONS;
    static const uint8_t source[] = DEFINITIONS "#EXT-X-KEY:IV=0x{$dir}\r\n"
        "#EXTINF:4,\r\n{$dir}/{$lang}/{$sig}/{$dir}.ts\r\n";
    static const uint8_t expected[] = DEFINITIONS "#EXT-X-KEY:IV=0xabcdef\r\n"
        "#EXTINF:4,\r\nabcdef/fr/caf\xc3\xa9/""/abcdef.ts\r\n";
    #undef DEFINITIONS

    static const uint8_t url[] = "https://example.test/a?%73ig=caf%C3%A9%2F&sig=wrong#tail";
    static const uint8_t unsafe_url[] = "https://example.test/a?sig=%C2%85";
    static const uint8_t raw_unsafe_url[] = "https://example.test/a?sig=caf\xc2\x85%2F";
    static const mpd_hls_variable master[] = {{(const uint8_t *)"lang", 4, (const uint8_t *)"fr", 2}};
    mpd_hls_variable_options options = {
        .effective_url = url, .effective_url_length = sizeof(url) - 1,
        .master_variables = master, .master_variable_count = 1,
        .max_expanded_bytes = sizeof(expected) - 1
    };
    const int32_t length = sizeof(source) - 1;
    mpd_hls_variable scratch[3], variables[3];
    mpd_hls_expansion_requirements sizes;
    mpd_hls_line lines[7];
    variable_token tokens[9];
    variable_edit_utf8 edits[5];
    uint8_t query[6], expanded[sizeof(expected) - 1];
    mpd_hls_expansion result;
    bool ok = measure(source, length, &options, NULL, 0, &sizes) == MPD_HLS_CAPACITY &&
        sizes.variables == 3 && sizes.lines == 0 && sizes.tokens == 0 && sizes.edits == 0 &&
        sizes.query_bytes == 0 && sizes.expanded_bytes == 0 &&
        measure(source, length, &options, scratch, 2, &sizes) == MPD_HLS_CAPACITY && sizes.variables == 3 &&
        measure(source, length, &options, scratch, 3, &sizes) == 0 &&
        sizes.lines == 7 && sizes.tokens == 9 && sizes.edits == 5 && sizes.variables == 3 &&
        sizes.query_bytes == 6 && sizes.expanded_bytes == sizeof(expected) - 1;
    mpd_hls_variable_workspace work = {
        .lines = lines, .line_capacity = sizes.lines, .tokens = tokens, .token_capacity = sizes.tokens,
        .edits = edits, .edit_capacity = sizes.edits, .variables = variables, .variable_capacity = sizes.variables,
        .query_values = query, .query_capacity = sizes.query_bytes,
        .expanded = expanded, .expanded_capacity = sizes.expanded_bytes
    };
    ok = ok && expand(source, length, &options, &work, &result) == 0 && result.variable_count == 3 &&
        result.source == expanded && result.source_length == sizeof(expected) - 1 &&
        memcmp(result.source, expected, sizeof(expected) - 1) == 0 &&
        variables[2].value == query && variables[2].value_length == 6 && memcmp(query, "caf\xc3\xa9/", 6) == 0;
    --work.expanded_capacity;
    ok = ok && expand(source, length, &options, &work, &result) == MPD_HLS_CAPACITY;
    ++work.expanded_capacity;
    --work.query_capacity;
    ok = ok && expand(source, length, &options, &work, &result) == MPD_HLS_CAPACITY;

    --options.max_expanded_bytes;
    ok = ok && measure(source, length, &options, scratch, 3, &sizes) == MPD_HLS_EXPANDED_LIMIT;
    options.max_expanded_bytes = 0;
    ok = ok && measure(definitions, sizeof(definitions) - 1, &options, scratch, 3, &sizes) == 0 &&
        sizes.lines == 5 && sizes.tokens == 4 && sizes.edits == 0 && sizes.variables == 3 &&
        sizes.query_bytes == 6 && sizes.expanded_bytes == 0;
    work.query_capacity = sizes.query_bytes;
    work.expanded = NULL;
    work.expanded_capacity = 0;
    work.edits = NULL;
    work.edit_capacity = 0;
    ok = ok && expand(definitions, sizeof(definitions) - 1, &options, &work, &result) == 0 &&
        result.source == definitions && result.source_length == sizeof(definitions) - 1;
    options.effective_url = unsafe_url;
    options.effective_url_length = sizeof(unsafe_url) - 1;
    ok = ok && measure(source, length, &options, scratch, 3, &sizes) == MPD_HLS_INVALID;
    options.effective_url = raw_unsafe_url;
    options.effective_url_length = sizeof(raw_unsafe_url) - 1;
    ok = ok && measure(source, length, &options, scratch, 3, &sizes) == MPD_HLS_INVALID;

    static const uint8_t empty[] = "#EXTM3U\n";
    static const uint8_t forward[] = "{$x}\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"y\"\n";
    static const uint8_t duplicate[] = "#EXT-X-DEFINE:NAME=\"x\",VALUE=\"y\"\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"z\"\n";
    static const uint8_t unterminated[] = "#EXT-X-DEFINE:NAME=\"x\",VALUE=\"y\"\n{$x\n";
    ok = ok && measure(empty, sizeof(empty) - 1, NULL, NULL, 0, &sizes) == 0 &&
        sizes.lines == 0 && sizes.tokens == 0 && sizes.edits == 0 && sizes.variables == 0 &&
        sizes.query_bytes == 0 && sizes.expanded_bytes == 0 &&
        measure(forward, sizeof(forward) - 1, NULL, scratch, 3, &sizes) == MPD_HLS_INVALID &&
        measure(duplicate, sizeof(duplicate) - 1, NULL, scratch, 3, &sizes) == MPD_HLS_INVALID &&
        measure(unterminated, sizeof(unterminated) - 1, NULL, scratch, 3, &sizes) == MPD_HLS_INVALID;

    printf("context,synthetic/hls-expansion-sizing,1,%d\n", ok);
    return ok;
}

#endif
