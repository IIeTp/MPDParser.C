#include "mpd_hls.h"

enum {
    KEY_METHOD, KEY_URI, KEY_FORMAT, KEY_VERSIONS, KEY_ID, KEY_IV, KEY_INLINE_PAYLOAD, KEY_FIELD_COUNT
};

static int key_field(const uint8_t *key, int32_t length)
{
    switch (length) {
    case 2: return mpd_match_ascii_prefix(key, length, "IV", 2, false) ? KEY_IV : -1;
    case 3: return mpd_match_ascii_prefix(key, length, "URI", 3, false) ? KEY_URI : -1;
    case 5: return mpd_match_ascii_prefix(key, length, "KEYID", 5, false) ? KEY_ID : -1;
    case 6: return mpd_match_ascii_prefix(key, length, "METHOD", 6, false) ? KEY_METHOD : -1;
    case 9: return mpd_match_ascii_prefix(key, length, "KEYFORMAT", 9, false) ? KEY_FORMAT : -1;
    case 17: return mpd_match_ascii_prefix(key, length, "KEYFORMATVERSIONS", 17, false) ? KEY_VERSIONS : -1;
    default: return -1;
    }
}

static int read_iv(const uint8_t *value, const uint8_t *end, uint8_t *iv)
{
    mpd_trim_utf8(&value, &end);
    if (mpd_match_ascii_prefix(value, (size_t)(end - value), "0x", 2, true))
        value += 2;
    int32_t count = (int32_t)(end - value);
    if (count < 1 || count > 32)
        return 0;

    for (int32_t index = 0; index < 16; ++index)
        iv[index] = 0;
    int32_t start = 32 - count;
    for (int32_t index = 0; index < count; ++index) {
        const int digit = mpd_ascii_hex_value(value[index]);
        if (digit < 0)
            return 0;
        int32_t nibble = start + index;
        iv[nibble / 2] |= (uint8_t)(digit << ((nibble & 1) == 0 ? 4 : 0));
    }
    return 1;
}

static int32_t key_payload_offset(const uint8_t *value, int32_t length)
{
    if (mpd_match_ascii_prefix(value, length, "base64:", 7, true))
        return 7;
    if (!mpd_match_ascii_prefix(value, length, "data:", 5, true))
        return -1;

    const uint8_t *end = value + length;
    for (const uint8_t *candidate = mpd_find_either_byte(value + 5, end, ';', ';');
         candidate != end; candidate = mpd_find_either_byte(candidate + 1, end, ';', ';')) {
        if (mpd_match_ascii_prefix(candidate, (size_t)(end - candidate), ";base64,", 8, true))
            return (int32_t)(candidate - value) + 8;
    }
    return -1;
}

int32_t hls_scan_key_fields(const uint8_t *source, int32_t length, mpd_hls_line *fields, int32_t capacity)
{
    if (length < 0 || (length != 0 && source == NULL) || fields == NULL || capacity < KEY_FIELD_COUNT)
        return MPD_HLS_INVALID;
    for (int32_t field = 0; field < KEY_FIELD_COUNT; ++field)
        fields[field] = (mpd_hls_line){ 0, 0 };
    fields[KEY_INLINE_PAYLOAD].start = -1;
    if (length == 0)
        return 0;

    const uint8_t *cursor = source;
    const uint8_t *end = source + length;
    mpd_hls_attribute attribute;
    while (mpd_hls_next_attribute(source, end, &cursor, &attribute)) {
        const int field = key_field(source + attribute.key_start, attribute.key_length);
        if (field >= 0)
            fields[field] = (mpd_hls_line){attribute.value_start, attribute.value_length};
    }

    const mpd_hls_line uri = fields[KEY_URI];
    const int32_t payload_offset = key_payload_offset(source + uri.start, uri.length);
    if (payload_offset >= 0)
        fields[KEY_INLINE_PAYLOAD] = (mpd_hls_line){ uri.start + payload_offset, uri.length - payload_offset };
    return 0;
}

int32_t mpd_hls_read_key_fields_utf8(const uint8_t *source, int32_t length,
    mpd_hls_line *fields, int32_t capacity, uint8_t *iv)
{
    if (iv == NULL)
        return MPD_HLS_INVALID;
    const int32_t status = hls_scan_key_fields(source, length, fields, capacity);
    if (status < 0)
        return status;
    const mpd_hls_line raw_iv = fields[KEY_IV];
    return raw_iv.length != 0 ? read_iv(source + raw_iv.start, source + raw_iv.start + raw_iv.length, iv) : 0;
}

static int base64_digit(uint8_t character)
{
    if ((unsigned)(character - 'A') <= 25)
        return character - 'A';
    if ((unsigned)(character - 'a') <= 25)
        return character - 'a' + 26;
    if ((unsigned)(character - '0') <= 9)
        return character - '0' + 52;
    if (character == '+')
        return 62;
    if (character == '/')
        return 63;
    return -1;
}

int32_t mpd_hls_decode_inline_key_utf8(const uint8_t *source, int32_t length, uint8_t *output, int32_t capacity)
{
    if (length < 0 || capacity < 0 || (length != 0 && source == NULL) || (capacity != 0 && output == NULL))
        return MPD_HLS_INVALID;
    uint32_t bits = 0;
    int count = 0;
    int padding = 0;
    int32_t written = 0;
    bool finished = false;
    for (int32_t index = 0; index < length; ++index) {
        uint8_t character = source[index];
        if (character == ' ' || character == '\t' || character == '\r' || character == '\n')
            continue;
        if (finished)
            return MPD_HLS_INVALID;
        int digit = base64_digit(character);
        if (digit < 0) {
            if (character != '=' || count < 2)
                return MPD_HLS_INVALID;
            ++padding;
            digit = 0;
        } else if (padding != 0) {
            return MPD_HLS_INVALID;
        }
        bits = bits << 6 | (unsigned)digit;
        if (++count == 4) {
            const int copied = 3 - padding;
            if (copied > capacity - written)
                return MPD_HLS_CAPACITY;
            output[written++] = (uint8_t)(bits >> 16);
            if (copied > 1)
                output[written++] = (uint8_t)(bits >> 8);
            if (copied > 2)
                output[written++] = (uint8_t)bits;
            finished = padding != 0;
            bits = 0;
            count = 0;
        }
    }
    return count == 0 ? written : MPD_HLS_INVALID;
}

int32_t mpd_hls_normalize_key_id_utf8(const uint8_t *source, int32_t length, uint8_t *output, int32_t capacity)
{
    if (length < 0 || capacity < 0 || (length != 0 && source == NULL) || (capacity != 0 && output == NULL))
        return MPD_HLS_INVALID;
    if (length == 0)
        return 0;
    const uint8_t *end = source + length;
    mpd_trim_utf8(&source, &end);
    if (mpd_match_ascii_prefix(source, (size_t)(end - source), "urn:uuid:", 9, true))
        source += 9;
    if (mpd_match_ascii_prefix(source, (size_t)(end - source), "0x", 2, true))
        source += 2;

    int32_t written = 0;
    while (source < end) {
        uint32_t character;
        const int32_t width = mpd_read_utf8_scalar(source, (int32_t)(end - source), &character);
        if (width <= 0)
            return MPD_HLS_INVALID;
        source += width;
        if (character == '-' || character == '{' || character == '}' || character == '[' || character == ']' ||
            mpd_utf8_whitespace(character))
            continue;
        if (character > 127)
            return MPD_HLS_INVALID;
        if (written == capacity)
            return MPD_HLS_CAPACITY;
        output[written++] = (unsigned)(character - 'A') <= 25 ? (uint8_t)(character + 32) : character;
    }
    return written;
}
