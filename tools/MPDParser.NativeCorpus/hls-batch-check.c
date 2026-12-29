#include "hls-c/mpd_hls.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { max_events = 256, max_batch = 65 };
static unsigned checks;

// Check the tag and pending URI independently of the full event scanner.
static void check_extinf(const uint8_t *input, int32_t length)
{
    static const char upper[] = "#EXTINF:", lower[] = "#extinf:";
    bool expected = length >= 8;
    for (int i = 0; i < 8 && expected; ++i)
        expected = input[i] == upper[i] || input[i] == lower[i];
    bool pending = false;
    hls_media_event event;
    ++checks;
    if (mpd_hls_read_media_event_line(input, input + length, &pending, &event) &&
        (event.kind == MPD_HLS_EVENT_EXTINF) == expected && pending == expected &&
        (!expected || (event.start == 8 && event.length == length - 8)))
        return;
    fprintf(stderr, "HLS EXTINF mismatch in case %u, length %d\n", checks, length);
    exit(EXIT_FAILURE);
}

static void check_tag_prefixes(void)
{
    static const uint8_t tag[] = "#EXTINF:5,";
    for (int length = 1; length < (int)sizeof(tag); ++length) {
        // Sanitizer builds must catch even a single byte read beyond the line.
        uint8_t *input = malloc((size_t)length);
        if (input == NULL)
            exit(EXIT_FAILURE);
        memcpy(input, tag, (size_t)length);
        check_extinf(input, length);
        free(input);
    }
    for (unsigned mask = 0; mask < 64; ++mask) {
        uint8_t input[sizeof(tag)];
        memcpy(input + 1, tag, sizeof(tag) - 1);
        for (int i = 0; i < 6; ++i)
            if (mask & (1u << i))
                input[i + 2] += 'a' - 'A';
        check_extinf(input + 1, sizeof(tag) - 1);
    }
    for (int i = 0; i < 8; ++i) {
        uint8_t input[sizeof(tag) - 1];
        memcpy(input, tag, sizeof(input));
        for (unsigned byte = 0; byte <= UINT8_MAX; ++byte) {
            input[i] = (uint8_t)byte;
            check_extinf(input, sizeof(input));
        }
    }
}

// Use a complete event scan for expected values and an independent LF
// search for the position from which the next batch must resume.
static void check(const uint8_t *input, int32_t length, int32_t capacity, int32_t mode)
{
    const bool master = mode == 1;
    bool pending = mode == 2;
    mpd_hls_event all[max_events];
    const uint64_t result = mpd_scan_hls_events_utf8(input, length, 0, all, max_events, mode, NULL);
    const int32_t count = (int32_t)result;
    const uint8_t *end = input + length;
    const uint8_t *cursor = input;
    int32_t total = 0;
    if (count < 0 || count > max_events)
        goto failed;
    do {
        hls_media_event media[max_batch + 1];
        mpd_hls_event tracks[max_batch + 1];
        media[capacity].kind = tracks[capacity].kind = -1;
        const uint8_t *before = cursor;
        const bool previous = pending;
        const int32_t n = master
            ? mpd_hls_read_master_event_batch(input, end, &cursor, tracks, capacity)
            : mpd_hls_read_media_event_batch(input, end, &cursor, &pending, media, capacity);
        ++checks;
        if (n != (count - total < capacity ? count - total : capacity) ||
            media[capacity].kind != -1 || tracks[capacity].kind != -1)
            goto failed;
        if (!capacity) {
            if (cursor != before || pending != previous)
                goto failed;
            return;
        }
        bool expected = previous;
        for (int32_t i = 0; i < n; ++i) {
            const mpd_hls_event *event = &all[total + i];
            if (master) {
                if (memcmp(&tracks[i], event, sizeof(*event)))
                    goto failed;
            } else {
                const bool other = event->kind == MPD_HLS_EVENT_OTHER;
                if (media[i].kind != event->kind ||
                    media[i].start != (other ? event->line_start : event->value_start) ||
                    media[i].length != (other ? event->line_length : event->value_length))
                    goto failed;
                if (event->kind == MPD_HLS_EVENT_EXTINF || event->kind == MPD_HLS_EVENT_BYTERANGE)
                    expected = true;
                if (event->kind == MPD_HLS_EVENT_MEDIA_URI)
                    expected = false;
            }
        }
        total += n;
        const uint8_t *next = end;
        if (n == capacity) {
            const uint8_t *last = input + all[total - 1].line_start;
            const uint8_t *lf = memchr(last, '\n', (size_t)(end - last));
            if (lf)
                next = lf + 1;
        }
        if (cursor != next || pending != expected || (cursor != end && cursor <= before))
            goto failed;
    } while (cursor != end);
    if (total == count && (master || pending == (bool)((result >> 32) & 1)))
        return;
failed:
    fprintf(stderr, "HLS batch mismatch at length %d, capacity %d, mode %d, event %d\n",
            length, capacity, mode, total);
    exit(EXIT_FAILURE);
}

static void check_exact_buffers(void)
{
    const int32_t lengths[] = {15, 16, 17, 63, 64, 65, 127, 128, 129, 255, 256, 257, 4096, 4097};
    const int32_t capacities[] = {0, 1, 2, 15, 16, 63, 64, 65};
    for (size_t j = 0; j < sizeof lengths / sizeof *lengths; ++j) {
        const int32_t length = lengths[j];
        for (size_t offset = 0; offset < 16; ++offset) {
            // End the allocation at the last input byte so ASan can detect
            // an overrun even when the last line crosses several blocks.
            uint8_t *base = malloc((size_t)length + offset);
            if (!base)
                exit(EXIT_FAILURE);
            uint8_t *input = base + offset;
            for (int layout = 0; layout < 4; ++layout) {
                memset(input, layout == 1 ? '\n' : 'a', (size_t)length);
                if (layout == 2) {
                    for (int32_t i = 1; i < length && i < 256; i += 2)
                        input[i] = '\n';
                } else if (layout == 3) {
                    for (int32_t i = 63; i < length; i += 64) {
                        input[i] = '\r';
                        if (i + 1 < length)
                            input[i + 1] = '\n';
                    }
                }
                for (int mode = 0; mode <= 2; ++mode)
                    for (size_t k = 0; k < sizeof capacities / sizeof *capacities; ++k)
                        check(input, length, capacities[k], mode);
            }
            free(base);
        }
    }
}

int main(void)
{
    check_tag_prefixes();
    check_exact_buffers();
    static const char group[] =
        "\r\n #EXTINF:5, \n#comment\n  \n a.ts\r\n#EXT-X-BYTERANGE:10@0\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=32\nb.ts\n\t#EXT-X-ENDLIST\r\n";
    uint8_t input[24 * (sizeof(group) - 1)];
    for (size_t i = 0; i < sizeof(input); i += sizeof(group) - 1)
        memcpy(input + i, group, sizeof(group) - 1);
    for (int mode = 0; mode <= 2; ++mode) {
        for (int capacity = 0; capacity <= max_batch; ++capacity) {
            for (size_t n = 0; n < sizeof(group); ++n) {
                check(input, (int32_t)n, capacity, mode);
                check(input, (int32_t)(sizeof(input) - n), capacity, mode);
            }
        }
    }
    printf("%u HLS batch checks passed\n", checks);
    return EXIT_SUCCESS;
}
