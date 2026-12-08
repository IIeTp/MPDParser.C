#ifndef MPD_MEDIA_H
#define MPD_MEDIA_H

#include "../mpd-bytes.h"

enum {
    MPD_BOX_SUCCESS = 0,
    MPD_BOX_MALFORMED = 1,
    MPD_BOX_LIMIT = 2,
    MPD_BOX_CAPACITY = 3
};

enum {
    MPD_INDEX_SUCCESS = 0,
    MPD_INDEX_MISSING = 1,
    MPD_INDEX_MALFORMED = 2,
    MPD_INDEX_UNSUPPORTED = 3,
    MPD_INDEX_LIMIT = 4,
    MPD_INDEX_CAPACITY = 5
};

typedef struct {
    uint32_t primary;
    uint32_t secondary;
    double duration_seconds;
} mpd_init_fields;

typedef struct {
    int32_t offset;
    int32_t length;
} mpd_payload_range;

typedef struct {
    int32_t end;
    int32_t resume;
} mpd_esds_frame;

typedef struct {
    int32_t count;
    uint32_t timescale;
    int64_t media_start;
    int64_t earliest_presentation_time;
} mpd_sidx_header;

typedef struct mpd_sidx_entry {
    int64_t start;
    int64_t end;
    int64_t duration;
} mpd_sidx_entry;

typedef struct {
    int64_t start;
    int64_t end;
} mpd_webm_range;

static_assert(sizeof(mpd_init_fields) == 16, "MP4 init field ABI");
static_assert(sizeof(mpd_payload_range) == 8, "MP4 PSSH payload ABI");
static_assert(sizeof(mpd_esds_frame) == 8, "ESDS frame ABI");
static_assert(sizeof(mpd_sidx_header) == 24, "SIDX header ABI");
static_assert(sizeof(mpd_sidx_entry) == 24, "SIDX entry ABI");
static_assert(sizeof(mpd_webm_range) == 16, "WebM range ABI");

int32_t mpd_parse_mp4_init_fields(uint32_t type, const uint8_t *payload, int32_t length,
    mpd_init_fields *result);
int32_t mpd_find_mp4_pssh_payload(const uint8_t *input, int32_t length, int32_t max_bytes,
    mpd_payload_range *result);
int32_t mpd_parse_mp4_esds(const uint8_t *input, int32_t length, int32_t max_depth,
    mpd_esds_frame *frames, int32_t capacity);

// Selects rows in [first, end_exclusive). Pass 0 and INT32_MAX to read all rows.
int32_t mpd_parse_sidx_window(const uint8_t *input, int32_t length, int64_t range_start,
    mpd_sidx_header *header, mpd_sidx_entry *entries, int32_t capacity, int32_t max_boxes,
    int32_t max_subsegments, int32_t first, int32_t end_exclusive);
int32_t mpd_parse_webm_cues_window(const uint8_t *input, int32_t length, int64_t range_start,
    mpd_webm_range *ranges, int32_t capacity, int32_t max_elements, int32_t max_ranges, int32_t max_depth,
    int32_t first, int32_t end_exclusive);

#define MPD_FOURCC(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static inline uint32_t mpd_printable_byte(uint8_t value)
{
    return value >= 0x20 && value <= 0x7e ? value : '?';
}

static inline uint32_t mpd_printable_fourcc(const uint8_t *input)
{
    return MPD_FOURCC(mpd_printable_byte(input[0]), mpd_printable_byte(input[1]),
        mpd_printable_byte(input[2]), mpd_printable_byte(input[3]));
}

enum { MPD_TENC_KEY_ID_SIZE = 16 };

static inline int32_t mpd_tenc_key_id_offset(int32_t length)
{
    enum { key_id_offset = 8 };
    return length >= key_id_offset + MPD_TENC_KEY_ID_SIZE ? key_id_offset : -1;
}

static inline bool mpd_contains_be32_marker(const uint8_t *input, int32_t length, uint32_t marker)
{
    if (length < 4)
        return false;
    const uint8_t *end = input + (length - 3);
#if defined(__SSE2__)
    const __m128i first = _mm_set1_epi8((char)(marker >> 24));
    const __m128i last = _mm_set1_epi8((char)marker);
    // Each candidate start has three more accessible bytes for its full marker.
    for (; end - input >= 16; input += 16) {
        const __m128i starts = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)input), first);
        const __m128i ends = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i_u *)(input + 3)), last);
        unsigned candidates = (unsigned)_mm_movemask_epi8(_mm_and_si128(starts, ends));
        for (; candidates != 0; candidates &= candidates - 1) {
            if (mpd_be32(input + __builtin_ctz(candidates)) == marker)
                return true;
        }
    }
#endif
    for (; input < end; ++input) {
        if (mpd_be32(input) == marker)
            return true;
    }
    return false;
}

// The caller ensures at least eight input bytes. A zero size extends to the end of the parent.
static inline int mpd_box_header(const uint8_t *input, int32_t available, int32_t *size, int32_t *header)
{
    uint64_t declared = mpd_be32(input);
    int32_t header_size = 8;
    if (declared == 1) {
        header_size = 16;
        if (available < header_size)
            return 0;
        declared = mpd_be64(input + 8);
    } else if (declared == 0) {
        declared = (uint32_t)available;
    }

    if (declared < (uint32_t)header_size || declared > (uint32_t)available)
        return 0;

    *size = (int32_t)declared;
    *header = header_size;
    return 1;
}

#endif
