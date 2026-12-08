#include "../mpd-dash-utf8.h"

#include "../mpd-utf8.h"
#include "../mpd-bytes.h"

#include <stdint.h>
#include <stddef.h>

enum {
    IDENTITY_INVALID = -1,
    IDENTITY_OVERFLOW = -2,
    HAS_WIDTH = 1,
    HAS_HEIGHT = 2,
    SHA256_BLOCK_SIZE = 64
};

typedef struct {
    uint32_t words[8];
    uint64_t length;
    uint8_t block[SHA256_BLOCK_SIZE];
    unsigned used;
} sha256_state;

static_assert(sizeof(mpd_identity_text) == 16, "Manifest identity string span ABI");

// SHA-256 round constants and initial state from FIPS 180-4, sections 4.2.2 and 5.3.3.
static const uint32_t round_constants[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static inline uint32_t rotate_right(uint32_t value, unsigned shift)
{
    return (value >> shift) | (value << (32 - shift));
}

static void sha256_compress(sha256_state *state, const uint8_t *block)
{
    uint32_t schedule[64];
    for (unsigned i = 0; i < 16; ++i)
        schedule[i] = mpd_be32(block + i * 4);

    for (unsigned i = 16; i < 64; ++i) {
        uint32_t first = schedule[i - 15];
        uint32_t second = schedule[i - 2];
        uint32_t small0 = rotate_right(first, 7) ^ rotate_right(first, 18) ^ (first >> 3);
        uint32_t small1 = rotate_right(second, 17) ^ rotate_right(second, 19) ^ (second >> 10);
        schedule[i] = schedule[i - 16] + small0 + schedule[i - 7] + small1;
    }

    uint32_t a = state->words[0], b = state->words[1], c = state->words[2], d = state->words[3];
    uint32_t e = state->words[4], f = state->words[5], g = state->words[6], h = state->words[7];
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t large1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25);
        uint32_t choose = g ^ (e & (f ^ g));
        uint32_t temp1 = h + large1 + choose + round_constants[i] + schedule[i];
        uint32_t large0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22);
        uint32_t majority = (a & b) | (c & (a | b));
        uint32_t temp2 = large0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state->words[0] += a;
    state->words[1] += b;
    state->words[2] += c;
    state->words[3] += d;
    state->words[4] += e;
    state->words[5] += f;
    state->words[6] += g;
    state->words[7] += h;
}

static void sha256_init(sha256_state *state)
{
    static const uint32_t initial[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    __builtin_memcpy(state->words, initial, sizeof initial);
    state->length = 0;
    state->used = 0;
}

static inline void sha256_add_byte(sha256_state *state, uint8_t value)
{
    ++state->length;
    state->block[state->used++] = value;
    if (state->used == SHA256_BLOCK_SIZE) {
        sha256_compress(state, state->block);
        state->used = 0;
    }
}

static void sha256_add_bytes(sha256_state *state, const uint8_t *value, unsigned length)
{
    state->length += length;
    if (state->used && length) {
        const unsigned available = SHA256_BLOCK_SIZE - state->used;
        const unsigned prefix = length < available ? length : available;
        __builtin_memcpy(state->block + state->used, value, prefix);
        state->used += prefix;
        value += prefix;
        length -= prefix;
        if (state->used == SHA256_BLOCK_SIZE) {
            sha256_compress(state, state->block);
            state->used = 0;
        }
    }
    while (length >= SHA256_BLOCK_SIZE) {
        sha256_compress(state, value);
        value += SHA256_BLOCK_SIZE;
        length -= SHA256_BLOCK_SIZE;
    }
    if (length) {
        __builtin_memcpy(state->block, value, length);
        state->used = length;
    }
}

static void sha256_finish(sha256_state *state, uint8_t *digest)
{
    uint64_t bits = state->length * 8;
    unsigned used = state->used;
    state->block[used++] = 0x80;
    if (used > 56) {
        __builtin_memset(state->block + used, 0, SHA256_BLOCK_SIZE - used);
        sha256_compress(state, state->block);
        used = 0;
    }

    __builtin_memset(state->block + used, 0, 56 - used);
    mpd_write_be32(state->block + 56, (uint32_t)(bits >> 32));
    mpd_write_be32(state->block + 60, (uint32_t)bits);
    sha256_compress(state, state->block);
    for (unsigned i = 0; i < 8; ++i)
        mpd_write_be32(digest + i * 4, state->words[i]);
}

static int valid_fields(const mpd_identity_text *fields, unsigned count)
{
    if (!fields)
        return 0;

    for (unsigned i = 0; i < count; ++i) {
        if (fields[i].length < -1 || (fields[i].length > 0 && !fields[i].value))
            return 0;
        if (fields[i].length > 0 && !mpd_utf8_is_valid(fields[i].value, fields[i].value + fields[i].length))
            return 0;
    }

    return 1;
}

static uint64_t utf8_length(mpd_identity_text text)
{
    return text.length > 0 ? (uint64_t)text.length : 0;
}

static void sha256_add_utf8(sha256_state *state, mpd_identity_text text)
{
    if (text.length > 0)
        sha256_add_bytes(state, text.value, (uint32_t)text.length);
}

static uint8_t *write_magnitude(uint8_t *end, uint64_t magnitude)
{
    do {
        uint64_t quotient = magnitude / 10;
        *--end = (uint8_t)('0' + (magnitude - quotient * 10));
        magnitude = quotient;
    } while (magnitude != 0);

    return end;
}

static const uint8_t *write_invariant(uint8_t *end, int64_t value)
{
    uint64_t bits = (uint64_t)value;
    uint8_t *digits = write_magnitude(end, value < 0 ? 0u - bits : bits);
    if (value < 0)
        *--digits = '-';

    return digits;
}

static int add_v2_prefix(sha256_state *state, uint64_t length)
{
    if (state->length + 5u + length > INT32_MAX)
        return 0;

    uint8_t prefix[5];
    prefix[0] = 1;
    mpd_write_be32(prefix + 1, (uint32_t)length);
    sha256_add_bytes(state, prefix, sizeof prefix);
    return 1;
}

static int add_v2_null(sha256_state *state)
{
    if (state->length == INT32_MAX)
        return 0;

    sha256_add_byte(state, 0);
    return 1;
}

static int add_v2_ascii(sha256_state *state, const char *value, unsigned length)
{
    if (!add_v2_prefix(state, length))
        return 0;

    sha256_add_bytes(state, (const uint8_t *)value, length);
    return 1;
}

static int add_v2_text(sha256_state *state, mpd_identity_text value)
{
    if (value.length < 0)
        return add_v2_null(state);

    if (!add_v2_prefix(state, utf8_length(value)))
        return 0;

    sha256_add_utf8(state, value);
    return 1;
}

static int add_v2_number(sha256_state *state, int64_t number, int present)
{
    if (!present)
        return add_v2_null(state);

    uint8_t buffer[20];
    uint8_t *end = buffer + sizeof buffer;
    const uint8_t *digits = write_invariant(end, number);
    return add_v2_ascii(state, (const char *)digits, (unsigned)(end - digits));
}

enum {
    V2_DECLARED_ID, V2_ADAPTATION_ID, V2_CODEC, V2_MIME, V2_LANGUAGE, V2_LABEL, V2_CHANNELS,
    V2_AUDIO_GROUP, V2_GROUP, V2_PLAYLIST, V2_EXTENSION, V2_CONTAINER, V2_DYNAMIC_RANGE, V2_KIND_OVERRIDE,
    V2_FIELD_COUNT
};

int32_t mpd_manifest_track_id_v2_utf8(int32_t kind, int64_t bitrate, int32_t width, int32_t height,
    int32_t dimension_flags, const mpd_identity_text *fields, uint8_t *digest)
{
    if (!digest || !valid_fields(fields, V2_FIELD_COUNT) || (dimension_flags & ~(HAS_WIDTH | HAS_HEIGHT)) != 0)
        return IDENTITY_INVALID;

    static const char *const kind_names[] = {"Video", "Audio", "Text", "Unknown"};
    static const unsigned kind_lengths[] = {5, 5, 4, 7};
    int known_kind = (uint32_t)kind < sizeof kind_lengths / sizeof kind_lengths[0];
    if (!known_kind && fields[V2_KIND_OVERRIDE].length < 0)
        return IDENTITY_INVALID;

    sha256_state state;
    sha256_init(&state);
    if (!add_v2_ascii(&state, fields[V2_PLAYLIST].length < 0 ? "dash" : "hls",
                      fields[V2_PLAYLIST].length < 0 ? 4u : 3u) ||
        !(known_kind ? add_v2_ascii(&state, kind_names[kind], kind_lengths[kind]) :
                      add_v2_text(&state, fields[V2_KIND_OVERRIDE])) ||
        !add_v2_text(&state, fields[V2_DECLARED_ID]) || !add_v2_text(&state, fields[V2_ADAPTATION_ID]) ||
        !add_v2_text(&state, fields[V2_CODEC]) || !add_v2_text(&state, fields[V2_MIME]) ||
        !add_v2_number(&state, bitrate, 1) || !add_v2_number(&state, width, dimension_flags & HAS_WIDTH) ||
        !add_v2_number(&state, height, dimension_flags & HAS_HEIGHT))
        return IDENTITY_OVERFLOW;

    for (unsigned field = V2_LANGUAGE; field <= V2_DYNAMIC_RANGE; ++field) {
        if (!add_v2_text(&state, fields[field]))
            return IDENTITY_OVERFLOW;
    }

    sha256_finish(&state, digest);
    return 0;
}
