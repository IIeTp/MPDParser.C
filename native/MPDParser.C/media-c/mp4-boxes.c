#include "mpd_media.h"

typedef struct {
    uint32_t type;
    int32_t payload_offset;
    int32_t payload_length;
} mpd_box_record;

static_assert(sizeof(mpd_box_record) == 12, "MP4 box record ABI");

int32_t mpd_scan_mp4_boxes(const uint8_t *input, int32_t length, mpd_box_record *records,
    int32_t capacity, int32_t max_boxes, int32_t *count)
{
    if (!count)
        return MPD_BOX_MALFORMED;

    *count = 0;
    if (length < 0 || capacity < 0 || (capacity > 0 && !records))
        return MPD_BOX_MALFORMED;
    if (length < 8)
        return MPD_BOX_SUCCESS;
    if (!input)
        return MPD_BOX_MALFORMED;

    int32_t seen = 0;
    int32_t status = MPD_BOX_SUCCESS;
    int32_t offset = 0;
    do {
        const uint8_t *box = input + offset;
        int32_t size;
        int32_t header;
        if (!mpd_box_header(box, length - offset, &size, &header)) {
            status = MPD_BOX_MALFORMED;
            break;
        }

        if (seen >= max_boxes) {
            status = MPD_BOX_LIMIT;
            break;
        }

        if (seen < capacity) {
            records[seen].type = mpd_printable_fourcc(box + 4);
            records[seen].payload_offset = offset + header;
            records[seen].payload_length = size - header;
        }

        ++seen;
        offset += size;
    } while (length - offset >= 8);

    *count = seen;
    // Keep counting a valid prefix past the output capacity, then retry with a larger buffer.
    return seen > capacity ? MPD_BOX_CAPACITY : status;
}
