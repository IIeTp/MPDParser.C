#include "mpd_media.h"

#if defined(_WIN32)
// clang's Win64 COFF floating-point marker. The freestanding DLL has no CRT.
int _fltused = 0;
#endif

int32_t mpd_parse_mp4_init_fields(uint32_t type, const uint8_t *payload, int32_t length,
    mpd_init_fields *result)
{
    if (length < 4 || !payload || !result)
        return 0;

    switch (type) {
    case MPD_FOURCC('m', 'v', 'h', 'd'):
    case MPD_FOURCC('m', 'd', 'h', 'd'):
    case MPD_FOURCC('t', 'k', 'h', 'd'): {
        int32_t offset = payload[0] == 1 ? 20 : 12;
        if (length < offset + 4)
            return 0;

        uint32_t primary = mpd_be32(payload + offset);
        if (primary == 0 && type != MPD_FOURCC('t', 'k', 'h', 'd'))
            return 0;

        result->primary = primary;
        if (type != MPD_FOURCC('m', 'v', 'h', 'd'))
            return 1;

        int64_t duration;
        if (offset == 20) {
            if (length < 32)
                return 1;

            // The version-1 reader treats the 64-bit duration as signed.
            uint64_t bits = mpd_be64(payload + 24);
            __builtin_memcpy(&duration, &bits, sizeof duration);
        } else {
            if (length < 20)
                return 1;

            duration = mpd_be32(payload + 16);
        }

        result->duration_seconds = (double)duration / (double)primary;
        return 2;
    }
    case MPD_FOURCC('a', 'v', 'c', 'C'):
        result->primary = mpd_be32(payload) & UINT32_C(0x00ffffff);
        return 1;
    case MPD_FOURCC('h', 'v', 'c', 'C'):
        if (length < 13)
            return 0;

        result->primary = payload[1] & 0x1f;
        result->secondary = payload[12];
        return 2;
    case MPD_FOURCC('h', 'd', 'l', 'r'):
        if (length < 12)
            return 0;

        result->primary = mpd_printable_fourcc(payload + 8);
        return 1;
    case MPD_FOURCC('f', 't', 'y', 'p'):
        result->primary = mpd_printable_fourcc(payload);
        return 1;
    case MPD_FOURCC('s', 'c', 'h', 'm'):
        if (length < 8)
            return 0;

        result->primary = mpd_printable_fourcc(payload + 4);
        return 1;
    default:
        return 0;
    }
}
