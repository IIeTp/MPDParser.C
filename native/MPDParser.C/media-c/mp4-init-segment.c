#include "mpd_media.h"
#include "../mpd-log-internal.h"

enum {
    MPD_INIT_ESDS_CAPACITY = 4,
    MPD_CODEC_AVC = 1,
    MPD_CODEC_HEVC = 2,
    MPD_CODEC_AAC = 3
};

typedef struct {
    double duration_seconds;
    uint32_t major_brand;
    uint32_t timescale;
    int32_t has_duration;
    int32_t pssh_offset;
    int32_t pssh_length;
    int32_t track_count;
} mpd_init_segment;

typedef struct {
    uint32_t track_id;
    uint32_t handler;
    uint32_t timescale;
    uint32_t entry_type;
    uint32_t codec;
    uint32_t codec_primary;
    uint32_t codec_secondary;
    uint32_t scheme;
    int32_t kid_offset;
} mpd_init_track;

typedef struct {
    const uint8_t *input;
    mpd_esds_frame *frames;
    int32_t frame_capacity;
    int32_t max_depth;
    int32_t max_boxes;
    int32_t max_pssh_bytes;
    int32_t status;
} mpd_init_reader;

typedef struct {
    int32_t offset;
    int32_t length;
    uint32_t type;
} mpd_init_box;

typedef struct {
    int32_t next;
    int32_t end;
} mpd_box_cursor;

static_assert(sizeof(mpd_init_segment) == 32, "MP4 init segment ABI");
static_assert(sizeof(mpd_init_track) == 36, "MP4 init track ABI");

static inline mpd_box_cursor children(mpd_init_reader *reader, mpd_init_box parent,
    int32_t skip, int32_t depth)
{
    if (depth > reader->max_depth)
        reader->status = MPD_BOX_LIMIT;

    return (mpd_box_cursor){parent.offset + skip, parent.offset + parent.length};
}

static inline int next_box(mpd_init_reader *reader, mpd_box_cursor *cursor, mpd_init_box *box)
{
    int32_t available = cursor->end - cursor->next;
    if (reader->status != MPD_BOX_SUCCESS || available < 8)
        return 0;

    const uint8_t *header = reader->input + cursor->next;
    int32_t size;
    int32_t header_size;
    if (!mpd_box_header(header, available, &size, &header_size)) {
        reader->status = MPD_BOX_MALFORMED;
        return 0;
    }

    if (reader->max_boxes <= 0) {
        reader->status = MPD_BOX_LIMIT;
        return 0;
    }

    --reader->max_boxes;
    box->type = mpd_be32(header + 4);
    box->offset = cursor->next + header_size;
    box->length = size - header_size;
    cursor->next += size;
    return 1;
}

// All siblings count against the budget, even after finding the first matching child.
static mpd_init_box first_child(mpd_init_reader *reader, mpd_init_box parent,
    int32_t depth, uint32_t type)
{
    mpd_init_box first = {0};
    mpd_init_box box;
    mpd_box_cursor cursor = children(reader, parent, 0, depth);
    while (next_box(reader, &cursor, &box)) {
        if (first.offset == 0 && box.type == type)
            first = box;
    }

    return first;
}

static void read_pssh(const mpd_init_reader *reader, mpd_init_box box, mpd_init_segment *result)
{
    mpd_payload_range range;
    if (result->pssh_offset < 0 && mpd_find_mp4_pssh_payload(reader->input + box.offset,
        box.length, reader->max_pssh_bytes, &range)) {
        result->pssh_offset = box.offset + range.offset;
        result->pssh_length = range.length;
    }
}

static void read_protection(const mpd_init_reader *reader, mpd_init_box box, mpd_init_track *track)
{
    const uint8_t *payload = reader->input + box.offset;
    if (box.type == MPD_FOURCC('s', 'c', 'h', 'm') && track->scheme == 0) {
        mpd_init_fields fields;
        if (mpd_parse_mp4_init_fields(box.type, payload, box.length, &fields))
            track->scheme = fields.primary;
    } else if (box.type == MPD_FOURCC('t', 'e', 'n', 'c') && track->kid_offset < 0) {
        const int32_t offset = mpd_tenc_key_id_offset(box.length);
        if (offset >= 0)
            track->kid_offset = box.offset + offset;
    }
}

static void read_sample_entry(mpd_init_reader *reader, mpd_init_box entry, mpd_init_track *track)
{
    if (entry.length < 8)
        return;

    mpd_box_cursor cursor = children(reader, entry, 8, 7);
    mpd_init_box box;
    while (next_box(reader, &cursor, &box)) {
        const uint8_t *payload = reader->input + box.offset;
        mpd_init_fields fields;
        switch (box.type) {
        case MPD_FOURCC('a', 'v', 'c', 'C'):
            if (track->codec == 0 && mpd_parse_mp4_init_fields(box.type, payload, box.length, &fields)) {
                track->codec = MPD_CODEC_AVC;
                track->codec_primary = fields.primary;
            }
            break;
        case MPD_FOURCC('h', 'v', 'c', 'C'):
            if (track->codec == 0 && mpd_parse_mp4_init_fields(box.type, payload, box.length, &fields) == 2) {
                track->codec = MPD_CODEC_HEVC;
                track->codec_primary = fields.primary;
                track->codec_secondary = fields.secondary;
            }
            break;
        case MPD_FOURCC('e', 's', 'd', 's'):
            if (track->codec == 0) {
                int32_t profile = mpd_parse_mp4_esds(payload, box.length, reader->max_depth,
                    reader->frames, reader->frame_capacity);
                if (profile < 0) {
                    reader->status = MPD_INIT_ESDS_CAPACITY;
                } else if (profile > 0) {
                    track->codec = MPD_CODEC_AAC;
                    track->codec_primary = (uint32_t)profile;
                }
            }
            break;
        case MPD_FOURCC('s', 'i', 'n', 'f'): {
            mpd_box_cursor protection = children(reader, box, 0, 8);
            mpd_init_box item;
            while (next_box(reader, &protection, &item))
                read_protection(reader, item, track);
            break;
        }
        default:
            read_protection(reader, box, track);
            break;
        }
    }
}

static int read_track(mpd_init_reader *reader, mpd_init_box parent, mpd_init_track *track)
{
    mpd_init_box media = {0};
    mpd_init_box box;
    mpd_box_cursor cursor = children(reader, parent, 0, 2);
    while (next_box(reader, &cursor, &box)) {
        if (box.type == MPD_FOURCC('t', 'k', 'h', 'd')) {
            mpd_init_fields fields;
            track->track_id = mpd_parse_mp4_init_fields(box.type, reader->input + box.offset,
                box.length, &fields) ? fields.primary : 0;
        } else if (box.type == MPD_FOURCC('m', 'd', 'i', 'a')) {
            media = box;
        }
    }

    if (media.offset == 0 || reader->status != MPD_BOX_SUCCESS)
        return 0;

    mpd_init_box minf = {0};
    cursor = children(reader, media, 0, 3);
    while (next_box(reader, &cursor, &box)) {
        const uint8_t *payload = reader->input + box.offset;
        mpd_init_fields fields;
        switch (box.type) {
        case MPD_FOURCC('m', 'd', 'h', 'd'):
            track->timescale = mpd_parse_mp4_init_fields(box.type, payload,
                box.length, &fields) ? fields.primary : 0;
            break;
        case MPD_FOURCC('h', 'd', 'l', 'r'):
            track->handler = mpd_parse_mp4_init_fields(box.type, payload,
                box.length, &fields) ? fields.primary : 0;
            break;
        case MPD_FOURCC('m', 'i', 'n', 'f'):
            minf = box;
            break;
        }
    }

    if (minf.offset == 0 || reader->status != MPD_BOX_SUCCESS)
        return 0;

    mpd_init_box stbl = first_child(reader, minf, 4, MPD_FOURCC('s', 't', 'b', 'l'));
    if (stbl.offset == 0 || reader->status != MPD_BOX_SUCCESS)
        return 0;

    mpd_init_box stsd = first_child(reader, stbl, 5, MPD_FOURCC('s', 't', 's', 'd'));
    if (stsd.length < 8 || reader->status != MPD_BOX_SUCCESS)
        return 0;

    cursor = children(reader, stsd, 8, 6);
    mpd_init_box entry;
    if (!next_box(reader, &cursor, &entry))
        return 0;

    while (next_box(reader, &cursor, &box)) {
        // Only the first sample entry contributes metadata, but all sizes must be valid.
    }

    if (reader->status != MPD_BOX_SUCCESS)
        return 0;

    uint32_t type = entry.type;
    track->entry_type = MPD_FOURCC(mpd_printable_byte((uint8_t)(type >> 24)),
        mpd_printable_byte((uint8_t)(type >> 16)), mpd_printable_byte((uint8_t)(type >> 8)),
        mpd_printable_byte((uint8_t)type));
    read_sample_entry(reader, entry, track);
    return reader->status == MPD_BOX_SUCCESS;
}

static int32_t read_mp4_init_segment(const uint8_t *input, int32_t length, int32_t max_depth,
    int32_t max_boxes, int32_t max_pssh_bytes, mpd_esds_frame *frames, int32_t frame_capacity,
    mpd_init_segment *result, mpd_init_track *tracks, int32_t track_capacity)
{
    if (!input || length <= 0 || !result || track_capacity < 0 || (track_capacity > 0 && !tracks) ||
        frame_capacity < 0 || (frame_capacity > 0 && !frames))
        return MPD_BOX_MALFORMED;

    *result = (mpd_init_segment){.pssh_offset = -1};
    mpd_init_reader reader = {input, frames, frame_capacity, max_depth, max_boxes,
        max_pssh_bytes, MPD_BOX_SUCCESS};

    mpd_init_box movie = {0};
    mpd_init_box box;
    mpd_box_cursor cursor = children(&reader, (mpd_init_box){0, length, 0}, 0, 0);
    while (next_box(&reader, &cursor, &box)) {
        switch (box.type) {
        case MPD_FOURCC('f', 't', 'y', 'p'):
            if (result->major_brand == 0 && box.length >= 4)
                result->major_brand = mpd_printable_fourcc(input + box.offset);
            break;
        case MPD_FOURCC('m', 'o', 'o', 'v'):
            movie = box;
            mpd_log_values(MPD_LOG_TRACE, "mov", "Found moov box", "payload_offset", box.offset, "payload_size", box.length);
            break;
        case MPD_FOURCC('p', 's', 's', 'h'):
            read_pssh(&reader, box, result);
            break;
        }
    }

    if (reader.status != MPD_BOX_SUCCESS)
        return reader.status;
    if (movie.offset == 0)
        return MPD_BOX_MALFORMED;

    cursor = children(&reader, movie, 0, 1);
    while (next_box(&reader, &cursor, &box)) {
        switch (box.type) {
        case MPD_FOURCC('m', 'v', 'h', 'd'): {
            mpd_init_fields fields;
            int32_t count = mpd_parse_mp4_init_fields(box.type, input + box.offset, box.length, &fields);
            if (count > 0)
                result->timescale = fields.primary;
            if (count == 2) {
                result->duration_seconds = fields.duration_seconds;
                result->has_duration = 1;
            }
            break;
        }
        case MPD_FOURCC('p', 's', 's', 'h'):
            read_pssh(&reader, box, result);
            break;
        case MPD_FOURCC('t', 'r', 'a', 'k'): {
            mpd_init_track track = {.kid_offset = -1};
            if (read_track(&reader, box, &track)) {
                if (result->track_count < track_capacity)
                    tracks[result->track_count] = track;

                ++result->track_count;
            }
            break;
        }
        }
    }

    if (reader.status != MPD_BOX_SUCCESS)
        return reader.status;

    return result->track_count > track_capacity ? MPD_BOX_CAPACITY : MPD_BOX_SUCCESS;
}

int32_t mpd_parse_mp4_init_segment(const uint8_t *input, int32_t length, int32_t max_depth,
    int32_t max_boxes, int32_t max_pssh_bytes, mpd_esds_frame *frames, int32_t frame_capacity,
    mpd_init_segment *result, mpd_init_track *tracks, int32_t track_capacity)
{
    const int32_t status = read_mp4_init_segment(input, length, max_depth, max_boxes, max_pssh_bytes,
        frames, frame_capacity, result, tracks, track_capacity);
    if (status != MPD_BOX_SUCCESS)
        return mpd_log_result(MPD_LOG_BOX, status, MPD_LOG_DEBUG, "mov", "MP4 initialization segment");
    mpd_log_values(MPD_LOG_DEBUG, "mov", "Parsed MP4 initialization segment",
        "tracks", result->track_count, "timescale", result->timescale);
    return status;
}
