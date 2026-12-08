#include <stddef.h>

#include "mpd-utf8.h"

#if defined(_WIN32)
void *memcpy(void *restrict destination, const void *restrict source, size_t count)
{
    unsigned char *write = destination;
    const unsigned char *read = source;
    for (size_t i = 0; i < count; ++i)
        write[i] = read[i];
    return destination;
}

void *memset(void *destination, int value, size_t count)
{
    unsigned char *write = destination;
    for (size_t i = 0; i < count; ++i)
        write[i] = (unsigned char)value;
    return destination;
}
#endif

int32_t mpd_validate_utf8(const uint8_t *source, int32_t length)
{
    if (length == 0)
        return 0;
    if (length < 0 || !source)
        return -1;

    return mpd_utf8_is_valid(source, source + length) ? 0 : -1;
}
