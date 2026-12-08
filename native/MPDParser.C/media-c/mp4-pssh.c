#include "mpd_media.h"

#include <stdckdint.h>

static int supported_system_id(const uint8_t *input)
{
    uint64_t high = mpd_be64(input);
    uint64_t low = mpd_be64(input + 8);
    return (high == UINT64_C(0xedef8ba979d64ace) && low == UINT64_C(0xa3c827dcd51d21ed)) ||
        (high == UINT64_C(0x9a04f07998404286) && low == UINT64_C(0xab92e65be0885f95));
}

int32_t mpd_find_mp4_pssh_payload(const uint8_t *input, int32_t length, int32_t max_bytes,
    mpd_payload_range *result)
{
    if (length < 24 || !input || !result || max_bytes < 0)
        return 0;

    uint8_t version = input[0];
    if (version > 1 || !supported_system_id(input + 4))
        return 0;

    int32_t size_offset = 20;
    if (version == 1) {
        if (length < 28)
            return 0;

        uint32_t ids = mpd_be32(input + 20);
        int32_t ids_bytes;
        if (ckd_mul(&ids_bytes, ids, 16) || ids_bytes > length - 28)
            return 0;

        size_offset = 24 + ids_bytes;
    }

    uint32_t size = mpd_be32(input + size_offset);
    int32_t start = size_offset + 4;
    if (size > (uint32_t)max_bytes || size > (uint32_t)(length - start))
        return 0;

    result->offset = start;
    result->length = (int32_t)size;
    return 1;
}
