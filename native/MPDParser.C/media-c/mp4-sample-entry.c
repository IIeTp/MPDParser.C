#include "mpd_media.h"

static int32_t read_descriptor_length(const uint8_t *input, int32_t *offset, int32_t end)
{
    int32_t length = 0;
    for (int32_t group = 0; group < 4 && *offset < end; ++group) {
        uint8_t byte = input[(*offset)++];
        length = (length << 7) | (byte & 0x7f);
        if ((byte & 0x80) == 0)
            return length;
    }

    return -1;
}

static int32_t aac_profile(uint8_t indication)
{
    switch (indication) {
    case 0x40:
        return 2;
    case 0x66:
        return 5;
    case 0x67:
        return 7;
    case 0x68:
        return 29;
    default:
        return 0;
    }
}

int32_t mpd_parse_mp4_esds(const uint8_t *input, int32_t length, int32_t max_depth,
    mpd_esds_frame *frames, int32_t capacity)
{
    if (!input || length <= 0 || max_depth < 0 || capacity < 0 || (capacity > 0 && !frames))
        return 0;

    int32_t end = length;
    int32_t cursor = 0;
    int32_t depth = 0;
    for (;;) {
        if (cursor < end) {
            const int32_t tag_offset = cursor++;
            int32_t declared = read_descriptor_length(input, &cursor, end);
            if (declared >= 0) {
                const uint8_t tag = input[tag_offset];
                // A truncated body is clipped to its parent's end.
                int32_t remaining = end - cursor;
                int32_t size = declared < remaining ? declared : remaining;

                // The first complete decoder indication is authoritative, even if the codec is unknown.
                if (tag == 0x04 && size > 0)
                    return aac_profile(input[cursor]);

                if (tag == 0x03 && size > 3 && depth < max_depth) {
                    if (depth == capacity)
                        return -2;

                    int32_t child_end = cursor + size;
                    frames[depth].end = end;
                    frames[depth].resume = child_end;
                    ++depth;

                    end = child_end;
                    cursor += 3;
                } else {
                    cursor += size;
                }
                continue;
            }
        }

        // An incomplete descriptor ends only its own level.
        if (depth == 0)
            return 0;

        --depth;
        end = frames[depth].end;
        cursor = frames[depth].resume;
    }
}

int32_t mpd_parse_mp4_tenc(const uint8_t *input, int32_t length, uint8_t *kid)
{
    const int32_t offset = mpd_tenc_key_id_offset(length);
    if (!input || !kid || offset < 0)
        return 0;

    uint8_t key_id[MPD_TENC_KEY_ID_SIZE];
    __builtin_memcpy(key_id, input + offset, sizeof key_id);
    __builtin_memcpy(kid, key_id, sizeof key_id);
    return 1;
}
