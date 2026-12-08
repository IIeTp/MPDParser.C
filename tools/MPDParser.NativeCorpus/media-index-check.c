#include "media-c/mpd_media.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int32_t mpd_parse_mp4_tenc(const uint8_t *input, int32_t length, uint8_t *kid);

static void check_sidx(void)
{
    uint8_t input[] = {
        0, 0, 0, 68, 's', 'i', 'd', 'x',
        0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 3, 232,
        0, 0, 0, 9, 0, 0, 0, 4, 0, 0, 0, 3,
        0, 0, 0, 10, 0, 0, 0, 20, 0, 0, 0, 0,
        0, 0, 0, 15, 0, 0, 0, 30, 0, 0, 0, 0,
        0, 0, 0, 25, 0, 0, 0, 40, 0, 0, 0, 0,
    };
    mpd_sidx_header header;
    mpd_sidx_entry entries[3];
    assert(mpd_parse_sidx_window(input, sizeof input, 100, &header, entries, 3, 1, 3, 0, INT32_MAX) ==
        MPD_INDEX_SUCCESS);
    assert(header.count == 3 && header.timescale == 1000 && header.media_start == 172 &&
        header.earliest_presentation_time == 9);
    assert(entries[0].start == 172 && entries[0].end == 181 && entries[0].duration == 20);
    assert(entries[1].start == 182 && entries[1].end == 196 && entries[1].duration == 30);
    assert(entries[2].start == 197 && entries[2].end == 221 && entries[2].duration == 40);
    assert(mpd_parse_sidx_window(input, sizeof input, 100, &header, entries, 1, 1, 3, 1, 2) ==
        MPD_INDEX_SUCCESS);
    assert(header.count == 1 && entries[0].start == 182 && entries[0].end == 196 && entries[0].duration == 30);
    assert(mpd_parse_sidx_window(input, sizeof input, 100, &header, entries, 1, 1, 3, 0, INT32_MAX) ==
        MPD_INDEX_CAPACITY);
    assert(mpd_parse_sidx_window(input, sizeof input, 100, &header, NULL, 0, 1, 3, 3, 3) == MPD_INDEX_SUCCESS);
    assert(header.count == 0);

    input[sizeof input - 12] = 128; // Hierarchical third reference falls outside the selected window.
    assert(mpd_parse_sidx_window(input, sizeof input, 100, &header, entries, 1, 1, 3, 1, 2) ==
        MPD_INDEX_UNSUPPORTED);
    assert(mpd_parse_sidx_window(input, sizeof input - 1, 100, &header, entries, 3, 1, 3, 0, INT32_MAX) ==
        MPD_INDEX_MALFORMED);
}

static void check_webm(void)
{
    static const uint8_t input[] = {
        0x18, 0x53, 0x80, 0x67, 0xf8,
        0x1c, 0x53, 0xbb, 0x6b, 0x95,
        0xbb, 0x85, 0xb7, 0x83, 0xf1, 0x81, 10,
        0xbb, 0x85, 0xb7, 0x83, 0xf1, 0x81, 30,
        0xbb, 0x85, 0xb7, 0x83, 0xf1, 0x81, 60,
    };
    mpd_webm_range ranges[3];
    assert(mpd_parse_webm_cues_window(input, sizeof input, 100, ranges, 3, 16, 3, 4, 0, INT32_MAX) == 3);
    assert(ranges[0].start == 115 && ranges[0].end == 134);
    assert(ranges[1].start == 135 && ranges[1].end == 164);
    assert(ranges[2].start == 165 && ranges[2].end == 224);
    assert(mpd_parse_webm_cues_window(input, sizeof input, 100, ranges, 1, 16, 3, 4, 1, 2) == 1);
    assert(ranges[0].start == 135 && ranges[0].end == 164);
    assert(mpd_parse_webm_cues_window(input, sizeof input, 100, ranges, 1, 16, 3, 4, 2, INT32_MAX) == 1);
    assert(ranges[0].start == 165 && ranges[0].end == 224);
    assert(mpd_parse_webm_cues_window(input, sizeof input, 100, NULL, 0, 16, 3, 4, 3, 3) == 0);
    assert(mpd_parse_webm_cues_window(input, sizeof input, 100, ranges, 1, 16, 3, 4, 0, INT32_MAX) < 0);
}

static void check_missing_markers(void)
{
    enum { webm_missing = -1, webm_malformed = -2 };
    static const uint8_t sidx[] = {'s', 'i', 'd', 'x'};
    static const uint8_t cues[] = {0x1c, 0x53, 0xbb, 0x6b};
    uint8_t input[40];
    mpd_sidx_header header;

    memset(input, sidx[0], sizeof input);
    memcpy(input, sidx, sizeof sidx); // A SIDX marker needs four preceding size bytes.
    input[7] = sidx[3]; // A matching first and last byte can still be a near miss.
    assert(mpd_parse_sidx_window(input, sizeof input, -1, &header, NULL, 0, 1, 0, 0, 0) == MPD_INDEX_MISSING);
    memcpy(input + 19, sidx, sizeof sidx);
    assert(mpd_parse_sidx_window(input, sizeof input, -1, &header, NULL, 0, 1, 0, 0, 0) == MPD_INDEX_MALFORMED);
    input[21] = sidx[0];
    memcpy(input + sizeof input - sizeof sidx, sidx, sizeof sidx);
    assert(mpd_parse_sidx_window(input, sizeof input - 1, -1, &header, NULL, 0, 1, 0, 0, 0) == MPD_INDEX_MISSING);
    assert(mpd_parse_sidx_window(input, sizeof input, -1, &header, NULL, 0, 1, 0, 0, 0) == MPD_INDEX_MALFORMED);

    memset(input, cues[0], sizeof input);
    input[3] = cues[3];
    assert(mpd_parse_webm_cues_window(input, sizeof input, -1, NULL, 0, 1, 0, 4, 0, 0) == webm_missing);
    memcpy(input + 15, cues, sizeof cues);
    assert(mpd_parse_webm_cues_window(input, sizeof input, -1, NULL, 0, 1, 0, 4, 0, 0) == webm_malformed);
    input[17] = cues[0];
    memcpy(input + sizeof input - sizeof cues, cues, sizeof cues);
    assert(mpd_parse_webm_cues_window(input, sizeof input - 1, -1, NULL, 0, 1, 0, 4, 0, 0) == webm_missing);
    assert(mpd_parse_webm_cues_window(input, sizeof input, -1, NULL, 0, 1, 0, 4, 0, 0) == webm_malformed);
}

static void check_tenc(void)
{
    static const uint8_t expected[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    uint8_t input[26] = {0}, key_id[sizeof expected] = {0};
    memcpy(input + 8, expected, sizeof expected);
    assert(mpd_parse_mp4_tenc(input, 23, key_id) == 0);
    assert(memcmp(key_id, (uint8_t[sizeof expected]){0}, sizeof key_id) == 0);
    assert(mpd_parse_mp4_tenc(input, 24, key_id) == 1);
    assert(memcmp(key_id, expected, sizeof key_id) == 0);
    assert(mpd_parse_mp4_tenc(input, 24, input + 10) == 1);
    assert(memcmp(input + 10, expected, sizeof expected) == 0);
}

int main(void)
{
    check_sidx();
    check_webm();
    check_missing_markers();
    check_tenc();
    puts("Media SIDX, WebM and TENC checks passed.");
    return 0;
}
