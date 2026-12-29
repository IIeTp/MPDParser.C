#include "hls-c/mpd_hls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { part = 8, duration = 2, independent = 4, gap = 8, range_declared = 16 };

typedef struct {
    const char *fields, *uri, *raw, *range;
    int32_t flags;
    uint64_t significand, scale;
} example;

static bool matches(const uint8_t *fields, int32_t length, mpd_hls_line span, const char *expected)
{
    return span.start >= 0 && span.start <= length && span.length == (int32_t)strlen(expected) &&
        span.length <= length - span.start && !memcmp(fields + span.start, expected, (size_t)span.length);
}

static bool check(const example *test, size_t shift)
{
    static const char prefix[] = "#EXT-X-PART:";
    const int32_t start = (int32_t)sizeof prefix - 1;
    const int32_t length = (int32_t)strlen(test->fields);
    uint8_t *storage = malloc(shift + start + length);
    if (!storage)
        exit(EXIT_FAILURE);
    uint8_t *input = storage + shift;
    memcpy(input, prefix, start);
    memcpy(input + start, test->fields, length);
    hls_snapshot_tag tag, exported;
    hls_decimal fields = {0};
    const int32_t kind = hls_read_snapshot_with_decimal(input, start + length, false, &tag, &fields);
    const int32_t public_kind = mpd_read_hls_snapshot_tag_utf8(input, start + length, 1, &exported);
    const bool ok = kind == part && public_kind == part && !memcmp(&tag, &exported, sizeof tag) &&
        tag.attributes_start == start && tag.flags == test->flags && tag.skipped == -1 &&
        matches(input + start, length, tag.uri, test->uri) &&
        matches(input + start, length, tag.raw_duration, test->raw) &&
        matches(input + start, length, tag.byte_range, test->range) &&
        (!(test->flags & duration) || (fields.significand == test->significand && fields.scale == test->scale &&
            tag.duration == (double)test->significand / (double)test->scale)) &&
        !memcmp(input, prefix, start) && !memcmp(input + start, test->fields, length);
    free(storage);
    return ok;
}

static bool check_tag(const uint8_t *input, int32_t length, int32_t media, int32_t master)
{
    hls_snapshot_tag tag;
    hls_decimal fields = {0};
    return mpd_read_hls_snapshot_tag_utf8(input, length, 0, &tag) == master &&
        mpd_read_hls_snapshot_tag_utf8(input, length, 1, &tag) == media &&
        hls_read_snapshot_with_decimal(input, length, false, &tag, &fields) == media;
}

static bool check_prefix(void)
{
    uint8_t prefix[] = "#EXT-X-PART:";
    const int32_t length = sizeof prefix - 1;
    for (int32_t i = 0; i < length; ++i) {
        if (!check_tag(prefix, i, 0, 0))
            return false;
        prefix[i] ^= 0x20;
        if (!check_tag(prefix, length, 0, 0))
            return false;
        prefix[i] ^= 0x20;
    }
    return check_tag(prefix, length, part, 0) &&
        check_tag((const uint8_t *)"#EXT-X-PART-INF:", 16, 5, 0) &&
        check_tag((const uint8_t *)"#EXT-X-PARTS:", 13, 0, 0) &&
        check_tag((const uint8_t *)"#EXT-X-START:", 13, 1, 1) &&
        check_tag((const uint8_t *)"#EXT-X-SESSION-DATA:", 20, 0, 2);
}

int main(void)
{
    if (!check_prefix()) {
        fputs("HLS part prefix or playlist type mismatch\n", stderr);
        return EXIT_FAILURE;
    }
    static const example cases[] = {
        {"", "", "", "", 0, 0, 0},
        {"DURATION=1,URI=\"x\"", "x", "1", "", duration, 1, 1},
        {"DURATION=1,URI=\"x\",", "x", "1", "", duration, 1, 1},
        {"DURATION=0.25,URI=\"a,b\",INDEPENDENT=YES,BYTERANGE=\"17@4\"",
            "a,b", "0.25", "17@4", duration | independent, 25, 100},
        {"DURATION=1,URI=\"x\",URI=\"y\",DURATION=0.125,GAP=YES",
            "y", "0.125", "", duration | gap, 125, 1000},
        {"DURATION=1,URI=\"x\",BYTERANGE=", "x", "1", "", duration | range_declared, 1, 1},
        {"DURATION=1,URI=\"x\",URI=\"unterminated", "x", "1", "", duration, 1, 1},
        {"URI=\"part\",DURATION=2,INDEPENDENT=yes", "part", "2", "", duration | independent, 2, 1},
        {"URI=\"part\",DURATION=\"0.5\",GAP=NO", "part", "0.5", "", duration, 5, 10},
        {"DURATION=0.5,URI=\"\",URI=\"ok\"", "ok", "0.5", "", duration, 5, 10},
        {"DURATION=,URI=\"missing\"", "missing", "", "", 0, 0, 0},
        {"DURATION=x,URI=\"part\",GAP=YES", "part", "x", "", gap, 0, 0},
        {"DURATION=1,URI=\"", "", "1", "", duration, 1, 1},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        for (size_t shift = 0; shift < 16; ++shift) {
            if (!check(&cases[i], shift)) {
                fprintf(stderr, "HLS part mismatch for case %zu at offset %zu\n", i, shift);
                return EXIT_FAILURE;
            }
        }
    }
    puts("HLS part fields, duplicate attributes and incomplete suffixes passed");
}
