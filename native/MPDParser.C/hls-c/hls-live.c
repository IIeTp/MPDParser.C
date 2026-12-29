#include "hls-compact-internal.h"
#include "hls-compact-runs.h"
#include "hls-duration-storage.h"
#include "hls-range-storage.h"
#include "hls-expansion-lines.h"
#include "hls-url-packed.h"
#include "mpd_hls.h"
#include "../mpd-bytes.h"
#include "../mpd-log-internal.h"

#include <float.h>
#include <stdckdint.h>

enum {
    TAG_DURATION_VALID = 2,
    TAG_INDEPENDENT = 4,
    TAG_GAP = 8,
    TAG_RANGE_DECLARED = 16,
    TAG_EMPTY_REMOVED_RANGES = 32,
    RANGE_VALID = 1,
    RANGE_EXPLICIT = 2,
    media_event_batch_capacity = 64, date_updates_inline = 16,
    date_index_buckets = 128, date_index_threshold = 32
};

enum {
    hls_warn_duration = 1u,
    hls_warn_range = 2u,
    hls_warn_bitrate = 4u,
    hls_warn_date = 8u
};

static_assert(sizeof(mpd_hls_live_text) == 16, "HLS UTF-8 text ABI");
static_assert(sizeof(mpd_hls_live_segment) == 80, "HLS segment ABI");
static_assert(offsetof(mpd_hls_live_segment, declared_bitrate_kbps) == 76, "HLS bitrate ABI");
static_assert(sizeof(mpd_hls_live_map) == 40, "HLS map ABI");
static_assert(sizeof(mpd_hls_live_key) == 136, "HLS key ABI");
static_assert(sizeof(mpd_hls_live_declaration) == 72, "HLS declaration ABI");

typedef struct {
    const uint8_t *attributes;
    int32_t length, previous;
} date_update;

typedef struct {
    int32_t buckets[date_index_buckets];
} date_range_index;

typedef union {
    hls_duration_writer duration;
    hls_range_writer range;
} hls_row_writer;

enum { compact_url_cache = 4 };

typedef struct {
    mpd_hls_live_text entries[compact_url_cache];
    unsigned next;
} hls_url_reference_cache;

typedef struct {
    int32_t (*date)(void *context, const mpd_hls_live_declaration *row);
    void *context;
    int32_t *positions;
    int32_t count, position_capacity;
} hls_declaration_visit;

typedef struct {
    mpd_hls_stream_row_fn callback;
    void *context;
    const mpd_hls_stream_row_workspace *rows;
    const mpd_hls_stream_metadata_workspace *metadata;
    hls_declaration_visit *declarations;
    int32_t pending;
    bool segment_first, delta;
    mpd_hls_live_segment previous_segment;
    const mpd_hls_live_segment *previous_part;
    mpd_hls_live_key current_key;
    mpd_hls_live_map current_map;
} live_media_visit;

typedef struct {
    int64_t implicit_size;
    uint32_t flags;
} hls_range_result;

typedef struct {
    const mpd_hls_live_workspace *work;
    hls_url_reference_cache references;
    mpd_hls_live_text cached_urls[compact_url_cache];
    date_update *date_updates;
    date_range_index *date_index;
    const mpd_hls_compact_workspace *compact_work;
    hls_row_writer *row_storage;
    hls_packed_view *row_writers;
    uint8_t *row_url;
    live_media_visit *visit;
    const mpd_hls_compact_snapshot *compact_previous;
    mpd_hls_compact_snapshot *compact;
    int32_t date_update_count, max_date_index, date_linear_lookups, text_limit, segment_url_mode, part_url_mode;
    mpd_url_base base;
    mpd_url_span shared;
    mpd_hls_live_text *url_prefix, previous_prefix;
    mpd_hls_live_snapshot output;
    mpd_hls_live_text transient_url;
    mpd_hls_byte_range pending_range;
    hls_range_result pending_range_result;
    uint8_t *map_remap, *key_remap;
    int32_t map_slots, key_slots, remap_bytes;
    int64_t sequence, program_date_time;
    int32_t discontinuity, map, key, part_start;
    uint32_t bitrate_kbps;
    int32_t media_sequence_event, discontinuity_event, skip_event;
    uint8_t logged_warnings;
    bool source_header;
    int32_t old_map, old_map_output, old_key, old_key_output;
    double duration;
    hls_decimal duration_decimal, part_duration_decimal;
    bool duration_valid, sequence_exhausted, gap, reuse_previous_prefix;
    bool transient_line, had_resolved, adaptive_prefix, checked_prefix;
    bool capture_segment_decimal, capture_part_decimal;
    bool date_index_ready, own_source_declarations;
} live_state;

static void warn_playlist(live_state *state, uint8_t warning, const char *message)
{
    if (!(state->logged_warnings & warning)) {
        state->logged_warnings |= warning;
        mpd_log_values(MPD_LOG_WARNING, "hls.media", message, "sequence", state->sequence, NULL, 0);
    }
}

#define LIVE_LIT(text, literal) \
    ((text).length == sizeof(literal) - 1 && \
    mpd_match_ascii_prefix((text).bytes, (size_t)(text).length, literal, sizeof(literal) - 1, false))

static mpd_hls_live_text slice(const uint8_t *source, mpd_hls_line field)
{
    return (mpd_hls_live_text){source + field.start, field.length};
}

static bool text_valid(mpd_hls_live_text text)
{
    return text.length >= 0 && (text.length == 0 || text.bytes != NULL);
}

static bool same_text(mpd_hls_live_text a, mpd_hls_live_text b)
{
    return a.length == b.length && (a.length <= 0 || hls_equal_bytes(a.bytes, b.bytes, a.length));
}

static inline int32_t find_url_reference(const hls_url_reference_cache *cache, mpd_hls_live_text reference)
{
    const unsigned count = cache->next < compact_url_cache ? cache->next : compact_url_cache;
    mpd_profile_work("cache.lookup", count);
    for (unsigned i = 0; i < count; ++i) {
        const unsigned index = (cache->next - i - 1) % compact_url_cache;
        const mpd_hls_live_text cached = cache->entries[index];
#if defined(MPD_CORPUS_WORK)
        if (reference.length != cached.length) {
            mpd_profile_work("cache.length", 0);
        } else if (reference.bytes == cached.bytes) {
            mpd_profile_work("cache.pointer", reference.length);
        } else {
            const size_t size = (size_t)reference.length;
            mpd_profile_work(size < 16 ? "cache.short" : "cache.long", size);
            // Keep this diagnostic scan separate from the parser's prefix counters.
            size_t common = 0;
            while (common < size && reference.bytes[common] == cached.bytes[common])
                ++common;
            if (common == size) {
                mpd_profile_work("cache.equal", size);
            } else {
                mpd_profile_work("cache.prefix", common);
                mpd_profile_work(common < 8 ? "cache.first" :
                    size - common <= 8 ? "cache.last" : "cache.middle", size);
            }
        }
#endif
        // Cache entries have already passed the nonempty reference check.
        if (reference.length == cached.length && (reference.bytes == cached.bytes ||
            mpd_bytes_equal(reference.bytes, cached.bytes, (size_t)reference.length))) {
            mpd_profile_work("cache.hit", i + 1);
            return (int32_t)index;
        }
    }
    mpd_profile_work("cache.miss", count);
    return -1;
}

static inline unsigned remember_url_reference(hls_url_reference_cache *cache, mpd_hls_live_text reference)
{
    const unsigned index = cache->next++ % compact_url_cache;
    cache->entries[index] = reference;
    return index;
}

static bool is_space_text(mpd_hls_live_text text)
{
    if (text.length == 0)
        return true;
    if (*text.bytes < 0x80 && !mpd_ascii_space(*text.bytes))
        return false;
    const uint8_t *end = text.bytes + text.length;
    mpd_trim_utf8(&text.bytes, &end);
    return text.bytes == end;
}

static int32_t own_text(live_state *state, mpd_hls_live_text *text)
{
    if (!text_valid(*text))
        return MPD_HLS_INVALID;
    if (text->length == 0) {
        *text = (mpd_hls_live_text){0};
        return 0;
    }
    int32_t used = state->output.bytes_used;
    if (text->length > state->text_limit - used)
        return MPD_HLS_CAPACITY;

    uint8_t *written = state->work->bytes + used;
    __builtin_memcpy(written, text->bytes, (size_t)text->length);
    state->output.bytes_used = used + text->length;
    text->bytes = written;
    return 0;
}

static int32_t text_offset(mpd_hls_live_text text, mpd_hls_live_text owner)
{
    const uintptr_t address = (uintptr_t)text.bytes, start = (uintptr_t)owner.bytes;
    if (text.length <= 0 || text.length > owner.length || address < start ||
        address - start > (uint32_t)(owner.length - text.length))
        return -1;
    return (int32_t)(address - start);
}

static bool owns_text(const live_state *state, mpd_hls_live_text text)
{
    return text_offset(text, (mpd_hls_live_text){state->work->bytes, state->output.bytes_used}) >= 0;
}

static int32_t own_declaration_attributes(live_state *state, mpd_hls_live_declaration *row)
{
    const int32_t id_offset = text_offset(row->id, row->attributes);
    const int32_t status = own_text(state, &row->attributes);
    if (status == 0 && id_offset >= 0)
        row->id.bytes = row->attributes.bytes + id_offset;
    return status;
}

static int32_t own_retained_text(live_state *state, mpd_hls_live_text *text)
{
    if (state->work)
        return own_text(state, text);
    if (!text_valid(*text))
        return MPD_HLS_INVALID;
    return ckd_add(&state->output.bytes_used, state->output.bytes_used, text->length) ? MPD_HLS_CAPACITY : 0;
}

static int32_t own_url(live_state *state, mpd_hls_live_text *text)
{
    if (!state->work) {
        const int32_t length = mpd_hls_write_prefixed_url_utf8(state->previous_prefix, *text, NULL, 0);
        if (length < 0)
            return length;
        return ckd_add(&state->output.bytes_used, state->output.bytes_used, length) ? MPD_HLS_CAPACITY : 0;
    }
    if (text->length >= 0)
        return own_text(state, text);

    const mpd_hls_live_text prefix = state->previous_prefix;
    if (!hls_valid_prefixed_url(prefix, *text))
        return MPD_HLS_INVALID;
    mpd_hls_live_text tail = {text->bytes, ~text->length};
    if (state->reuse_previous_prefix) {
        if (state->url_prefix->length == 0) {
            int32_t status = hls_store_shared_prefix(state->shared, state->url_prefix,
                state->work->bytes, state->text_limit, &state->output.bytes_used);
            if (status < 0)
                return status;
        }
        int32_t status = own_text(state, &tail);
        if (status == 0)
            *text = (mpd_hls_live_text){tail.bytes, ~tail.length};
        return status;
    }

    int32_t start = state->output.bytes_used;
    int32_t status = own_text(state, &(mpd_hls_live_text){prefix.bytes, prefix.length});
    if (status < 0)
        return status;
    status = own_text(state, &tail);
    if (status < 0)
        return status;
    *text = (mpd_hls_live_text){state->work->bytes + start, state->output.bytes_used - start};
    return 0;
}

static int32_t store_adaptive_url(live_state *state, mpd_hls_live_text reference, mpd_hls_live_text *url)
{
    uint8_t bytes[2048];
    int32_t size = mpd_url_resolve_from_base(&state->base, reference.bytes, reference.length, MPD_URL_HLS,
        bytes, (int32_t)sizeof bytes);
    if (size == MPD_HLS_CAPACITY)
        return 1; // The ordinary writer handles URLs longer than the small scratch.
    if (size <= 0)
        return size < 0 ? size : MPD_HLS_INVALID;

    if (!state->adaptive_prefix) {
        // This first attempt requires an empty prefix. Any earlier transient miss
        // after a successful URL would have started the attempt itself.
        const unsigned next = state->references.next;
        const mpd_hls_live_text first = next ? state->cached_urls[(next - 1) % compact_url_cache] :
            state->transient_url;
        const int32_t limit = size < first.length ? size : first.length;
        int32_t shared_end = 0;
        for (int32_t i = 0; i < limit && bytes[i] == first.bytes[i]; ++i) {
            if (bytes[i] == '/')
                shared_end = i + 1;
        }
        if ((size_t)shared_end <= state->shared.length + 32)
            return 1;
        const mpd_url_span prefix = {bytes, (size_t)shared_end};
        int32_t status = hls_store_shared_prefix(prefix, state->url_prefix,
            state->work->bytes, state->text_limit, &state->output.bytes_used);
        if (status < 0)
            return status;
        state->adaptive_prefix = true;
    }

    const mpd_hls_live_text prefix = *state->url_prefix;
    const bool matches = size >= prefix.length && hls_equal_bytes(bytes, prefix.bytes, prefix.length);
    mpd_hls_live_text text = matches ? (mpd_hls_live_text){bytes + prefix.length, size - prefix.length}
        : (mpd_hls_live_text){bytes, size};
    int32_t status = own_text(state, &text);
    if (status < 0)
        return status;
    *url = (mpd_hls_live_text){text.bytes, matches ? ~text.length : text.length};
    return 0;
}

static int32_t resolve(live_state *state, mpd_hls_live_text reference, mpd_hls_live_text *url)
{
    const bool visits_metadata = state->visit && state->visit->metadata;
    if (!visits_metadata) {
        const int32_t cached_index = find_url_reference(&state->references, reference);
        if (cached_index >= 0) {
            *url = state->cached_urls[cached_index];
            return 0;
        }
    }
    if (is_space_text(reference))
        return MPD_HLS_INVALID;

    int32_t status = 1;
    if (state->visit) {
        status = hls_store_url(&state->base, (mpd_url_span){0}, NULL, state->work->bytes,
            state->text_limit, &state->output.bytes_used, reference, url);
    } else if (state->adaptive_prefix) {
        status = store_adaptive_url(state, reference, url);
        if (status == 1) {
            mpd_hls_live_text full;
            status = hls_store_url(&state->base, (mpd_url_span){0}, NULL, state->work->bytes,
                state->text_limit, &state->output.bytes_used, reference, &full);
            if (status == 0)
                *url = full;
        }
    } else {
        if (state->transient_line && state->had_resolved && !state->checked_prefix &&
            state->url_prefix->length == 0) {
            state->checked_prefix = true;
            status = store_adaptive_url(state, reference, url);
        }
        if (status == 1) {
            const mpd_url_span shared = hls_url_prefix_after_first(state->shared, state->had_resolved);
            status = hls_store_url(&state->base, shared, state->url_prefix,
                state->work->bytes, state->text_limit, &state->output.bytes_used, reference, url);
        }
    }
    if (status < 0 || url->length == 0)
        return status < 0 ? status : MPD_HLS_INVALID;
    if (visits_metadata)
        return 0;
    state->had_resolved = true;
    if (!state->transient_line) {
        const unsigned index = remember_url_reference(&state->references, reference);
        state->cached_urls[index] = *url;
    } else {
        state->transient_url = *url;
    }
    return 0;
}

static void discard_repeated_stream_url(live_state *state, int32_t before, mpd_hls_live_text prior)
{
    if (!state->visit || state->output.bytes_used == before)
        return;
    state->output.bytes_used = before;
    if (state->visit->metadata)
        return;
    if (state->transient_line)
        state->transient_url = prior;
    else
        state->cached_urls[(state->references.next - 1) % compact_url_cache] = prior;
}

static bool read_sequence(mpd_hls_live_text text, int64_t max, int64_t *result)
{
    return text.length > 0 && mpd_hls_read_sequence_utf8(text.bytes, text.bytes + text.length, max, result);
}

#ifndef MPD_HLS_PREPARED_TU
static uint32_t read_bitrate(mpd_hls_live_text value)
{
    int64_t bitrate;
    return read_sequence(value, UINT32_MAX, &bitrate) ? (uint32_t)bitrate : 0;
}
#endif

static inline bool add_fraction_digit(const uint8_t *p, const uint8_t *end, double *value, double *fraction)
{
    (void)end;
    const unsigned digit = (unsigned)(*p - '0');
    if (digit > 9) {
        mpd_profile_work("decimal.invalid", end - p);
        return false;
    }
    mpd_profile_work("decimal.fraction", 1);
    *fraction *= 0.1;
    *value += digit * (*fraction);
    return true;
}

static bool read_decimal_with_fields(mpd_hls_live_text text, double *result, hls_decimal *decimal)
{
    if (decimal)
        decimal->scale = 0;
    if (text.length <= 0) {
        mpd_profile_work("decimal.empty", 0);
        return false;
    }
    mpd_profile_work(decimal ? "decimal.fields" : "decimal.number", text.length);
    const uint8_t *start = text.bytes, *end = text.bytes + text.length;
    mpd_trim_utf8(&start, &end);
    mpd_profile_work("decimal.trim", text.length - (end - start));
    if (hls_read_decimal_fields(start, end, result, decimal)) {
        mpd_profile_work("decimal.exact", end - start);
        return true;
    }

    mpd_profile_work(end - start > 16 ? "decimal.wide" : "decimal.retry", end - start);
    bool has_digit = false;
    double value = 0.0;
    for (; start < end; ++start) {
        const unsigned digit = (unsigned)(*start - '0');
        if (digit > 9)
            break;
        has_digit = true;
        mpd_profile_work("decimal.whole", 1);
        value = value * 10 + digit;
        if (value > DBL_MAX) {
            mpd_profile_work("decimal.overflow", end - start - 1);
            return false;
        }
    }
    if (start < end) {
        if (*start != '.') {
            mpd_profile_work("decimal.invalid", end - start);
            return false;
        }
        mpd_profile_work("decimal.point", 1);
        ++start;
        has_digit = has_digit || start < end;
        double fraction = 1.0;
        // A one-digit whole part over the 16-byte limit has at least 15 fractional digits.
        // A fixed prefix lets Clang fold the scales with the same per-digit rounding.
        if (end - start >= 15) {
            for (int i = 0; i < 15; ++i)
                if (!add_fraction_digit(start++, end, &value, &fraction))
                    return false;
        }
        while (start < end)
            if (!add_fraction_digit(start++, end, &value, &fraction))
                return false;
    }
    if (!has_digit) {
        mpd_profile_work("decimal.missing", 0);
        return false;
    }
    mpd_profile_work("decimal.accepted", 0);
    *result = value;
    return true;
}

static bool read_decimal(mpd_hls_live_text text, double *result)
{
    return read_decimal_with_fields(text, result, NULL);
}

[[maybe_unused]] static int64_t read_date(mpd_hls_live_text text)
{
    int64_t date;
    return mpd_hls_program_date_time_utf8(text.bytes, text.length, &date) == 1 ? date : -1;
}

#ifdef MPD_HLS_PREPARED_TU
static int32_t read_header(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count);
#else
static int32_t read_header(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count)
{
    for (int32_t i = 0; i < count; ++i) {
        const hls_media_event *event = events + i;
        int32_t index = start + i;
        mpd_hls_live_text value = {source + event->start, event->length};
        if (event->kind == MPD_HLS_EVENT_MEDIA_URI)
            return 1;

        if (event->kind == MPD_HLS_EVENT_MEDIA_SEQUENCE) {
            if (state->media_sequence_event >= 0 ||
                !read_sequence(value, INT64_MAX, &state->output.media_sequence))
                return MPD_HLS_INVALID;
            state->media_sequence_event = index;
        } else if (event->kind == MPD_HLS_EVENT_DISCONTINUITY_SEQUENCE) {
            int64_t sequence;
            if (state->discontinuity_event >= 0 || !read_sequence(value, INT32_MAX, &sequence))
                return MPD_HLS_INVALID;
            state->output.discontinuity_sequence = (int32_t)sequence;
            state->discontinuity_event = index;
        } else if (event->kind == MPD_HLS_EVENT_OTHER) {
            const uint8_t *line = value.bytes;
            const size_t length = (size_t)value.length;
            if (mpd_match_ascii_prefix(line, length, "#EXT-X-PART:", 12, false))
                return 1;
            if (mpd_match_ascii_prefix(line, length, "#EXT-X-SKIP:", 12, false)) {
                hls_snapshot_tag tag;
                if (state->skip_event >= 0 ||
                    mpd_read_hls_snapshot_tag_utf8(line, value.length, 1, &tag) != MPD_HLS_TAG_SKIP ||
                    tag.skipped < 0)
                    return MPD_HLS_INVALID;
                state->skip_event = index;
                state->output.flags |= MPD_HLS_LIVE_DELTA;
                state->output.skipped_segments = tag.skipped;
                if (tag.removed_ranges.length > 0 || (tag.flags & TAG_EMPTY_REMOVED_RANGES)) {
                    state->output.flags |= MPD_HLS_LIVE_REMOVED_DATE_RANGES;
                    state->output.removed_date_ranges = slice(line + tag.attributes_start, tag.removed_ranges);
                }
            }
        }
    }

    return 0;
}
#endif

static bool valid_buffer(const void *buffer, int32_t count)
{
    return count >= 0 && (count == 0 || buffer != NULL);
}

static bool valid_work(const mpd_hls_live_workspace *work)
{
    return work &&
        valid_buffer(work->maps, work->map_capacity) && valid_buffer(work->keys, work->key_capacity) &&
        valid_buffer(work->declarations, work->declaration_capacity) && valid_buffer(work->bytes, work->byte_capacity);
}

static bool valid_previous(const mpd_hls_compact_snapshot *old)
{
    const mpd_hls_live_snapshot *media = &old->media;
    int32_t segments, parts, spans;
    return media->media_sequence >= 0 && old->history_segments >= 0 && old->history_parts >= 0 &&
        old->history_count >= 0 && old->part_history_count >= 0 && old->segments.count >= 0 && old->parts.count >= 0 &&
        !ckd_add(&segments, old->history_segments, old->segments.count) && segments == media->segment_count &&
        !ckd_add(&parts, old->history_parts, old->parts.count) && parts == media->part_count &&
        !ckd_add(&spans, old->history_count, old->part_history_count) && valid_buffer(old->history, spans) &&
        (old->history_count == 0) == (old->history_segments == 0) &&
        (old->part_history_count == 0) == (old->history_parts == 0) &&
        valid_buffer(media->maps, media->map_count) && valid_buffer(media->keys, media->key_count) &&
        valid_buffer(media->declarations, media->declaration_count);
}

static int32_t retained_index(const uint8_t *remap, int32_t slots, int32_t old)
{
    int32_t index = 0;
    if (old < slots)
        __builtin_memcpy(&index, remap + (size_t)old * sizeof index, sizeof index);
    return index - 1;
}

static void save_retained_index(uint8_t *remap, int32_t slots, int32_t old, int32_t index)
{
    if (old < slots) {
        ++index;
        __builtin_memcpy(remap + (size_t)old * sizeof index, &index, sizeof index);
    }
}

static int32_t store_key(live_state *state, const mpd_hls_live_key *key, int32_t *index)
{
    const int32_t capacity = state->work ? state->work->key_capacity : INT32_MAX;
    if (state->output.key_count == capacity)
        return MPD_HLS_CAPACITY;
    *index = state->output.key_count++;
    if (state->work)
        state->work->keys[*index] = *key;
    return 0;
}

static int32_t clone_key(live_state *state, const mpd_hls_live_snapshot *previous, int32_t old, int32_t *index)
{
    if (old == -1) {
        *index = -1;
        return 0;
    }
    if ((uint32_t)old >= (uint32_t)previous->key_count)
        return MPD_HLS_INVALID;
    if (old == state->old_key) {
        *index = state->old_key_output;
        return 0;
    }
    const int32_t retained = retained_index(state->key_remap, state->key_slots, old);
    if (retained >= 0) {
        *index = retained;
        return 0;
    }

    mpd_hls_live_key copy = previous->keys[old];
    for (int32_t field = 0; field < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++field) {
        int32_t status = field == MPD_HLS_LIVE_KEY_URI
            ? own_url(state, copy.fields + field) : own_retained_text(state, copy.fields + field);
        if (status < 0)
            return status;
    }
    int32_t status = store_key(state, &copy, index);
    if (status == 0) {
        save_retained_index(state->key_remap, state->key_slots, old, *index);
        state->old_key = old;
        state->old_key_output = *index;
    }
    return status;
}

static int32_t store_map(live_state *state, const mpd_hls_live_map *map, int32_t *index)
{
    const int32_t capacity = state->work ? state->work->map_capacity : INT32_MAX;
    if (state->output.map_count == capacity)
        return MPD_HLS_CAPACITY;
    *index = state->output.map_count++;
    if (state->work)
        state->work->maps[*index] = *map;
    return 0;
}

static int32_t clone_map(live_state *state, const mpd_hls_live_snapshot *previous, int32_t old, int32_t *index)
{
    if (old == -1) {
        *index = -1;
        return 0;
    }
    if ((uint32_t)old >= (uint32_t)previous->map_count)
        return MPD_HLS_INVALID;
    if (old == state->old_map) {
        *index = state->old_map_output;
        return 0;
    }
    const int32_t retained = retained_index(state->map_remap, state->map_slots, old);
    if (retained >= 0) {
        *index = retained;
        return 0;
    }

    mpd_hls_live_map copy = previous->maps[old];
    int32_t status = clone_key(state, previous, copy.key, &copy.key);
    if (status < 0)
        return status;
    status = own_url(state, &copy.url);
    if (status < 0)
        return status;
    status = store_map(state, &copy, index);
    if (status == 0) {
        save_retained_index(state->map_remap, state->map_slots, old, *index);
        state->old_map = old;
        state->old_map_output = *index;
    }
    return status;
}

static bool is_removed(mpd_hls_live_text ids, mpd_hls_live_text id)
{
    if (ids.length == 0 || id.length == 0)
        return false;
    const uint8_t *cursor = ids.bytes, *end = ids.bytes + ids.length;
    while (cursor < end) {
        const uint8_t *separator = mpd_find_either_byte(cursor, end, '\t', '\t');
        if (same_text(id, (mpd_hls_live_text){cursor, (int32_t)(separator - cursor)}))
            return true;
        cursor = separator < end ? separator + 1 : end;
    }
    return false;
}

static int32_t retain_date_ranges(live_state *state, const mpd_hls_live_snapshot *previous)
{
    if (!(state->output.flags & MPD_HLS_LIVE_REMOVED_DATE_RANGES))
        return 0;
    for (int32_t i = 0; i < previous->declaration_count; ++i) {
        mpd_hls_live_declaration row = previous->declarations[i];
        if (row.kind != MPD_HLS_TAG_DATE_RANGE)
            continue;
        if (!text_valid(row.id))
            return MPD_HLS_INVALID;
        if (is_removed(state->output.removed_date_ranges, row.id))
            continue;
        const int32_t capacity = state->work ? state->work->declaration_capacity : INT32_MAX;
        if (state->output.declaration_count == capacity)
            return MPD_HLS_CAPACITY;
        int32_t status = own_retained_text(state, &row.id);
        if (status < 0)
            return status;
        status = own_retained_text(state, &row.attributes);
        if (status < 0)
            return status;
        status = own_url(state, &row.url);
        if (status < 0)
            return status;
        if (state->work) {
            row.last_msn = -1;
            state->work->declarations[state->output.declaration_count] = row;
        } else if (ckd_add(&state->output.bytes_used, state->output.bytes_used, row.attributes.length) ||
            ckd_add(&state->output.bytes_used, state->output.bytes_used, 1)) {
            return MPD_HLS_CAPACITY;
        }
        ++state->output.declaration_count;
    }
    return 0;
}

static bool exact_duration_integer(double value, uint64_t *integer)
{
    if (!(value >= 0 && value <= 0x1p53))
        return false;
    *integer = (uint64_t)value;
    return hls_duration_bits((double)*integer) == hls_duration_bits(value);
}

static bool sum_retained_cycles(const hls_duration_reader *durations, int32_t first, int32_t count, double *total)
{
    const int32_t period = durations->format.period;
    uint64_t sum;
    if (period <= 0 || count / period < 2 || !exact_duration_integer(*total, &sum))
        return false;
    // Positive whole seconds up to the exact integer limit can be grouped.
    // Doubles outside this domain keep their original addition order.
    uint64_t cycle = 0;
    for (int32_t i = 0; i < period; ++i) {
        double value;
        uint64_t integer;
        if (!hls_duration_at(durations, i, &value) || !exact_duration_integer(value, &integer))
            return false;
        cycle += integer;
    }
    const uint64_t limit = UINT64_C(1) << 53;
    uint64_t repeated;
    if (ckd_mul(&repeated, cycle, (uint32_t)(count / period)) || repeated > limit - sum)
        return false;
    sum += repeated;
    const int32_t remainder = count % period;
    for (int32_t i = 0; i < remainder; ++i) {
        double value;
        uint64_t integer;
        if (!hls_duration_at(durations, first + i, &value) || !exact_duration_integer(value, &integer) ||
            integer > limit - sum)
            return false;
        sum += integer;
    }
    *total = (double)sum;
    return true;
}

static bool sum_retained_palette(const hls_duration_reader *durations, int32_t first, int32_t count, double *total)
{
    if ((uint32_t)first > (uint32_t)durations->count || (uint32_t)count > (uint32_t)(durations->count - first))
        return false;
    const unsigned width = durations->width;
    const unsigned mask = (1u << width) - 1u;
    const unsigned values = (unsigned)durations->format.values;
    double palette[hls_duration_table_size];
    const size_t palette_bytes = values * sizeof *palette;
    __builtin_memcpy(palette, durations->payload, palette_bytes);
    const uint8_t *ids = durations->payload + palette_bytes;
    uint64_t position = (uint64_t)first * width;
    double sum = *total;
    if (values == 4) {
        while (count != 0 && (position & 7u) != 0) {
            sum += palette[hls_duration_palette_id(ids, position, 3u)];
            position += 2;
            --count;
        }
        const uint8_t *packed = ids + (position >> 3);
        const uint8_t *end = packed + count / 4;
        // All two-bit indexes are valid. Keep the original addition order.
        for (; packed != end; ++packed) {
            const unsigned indexes = *packed;
            sum += palette[indexes & 3u];
            sum += palette[(indexes >> 2) & 3u];
            sum += palette[(indexes >> 4) & 3u];
            sum += palette[indexes >> 6];
        }
        position += (uint64_t)(count / 4) * 8;
        count %= 4;
    }
    for (int32_t i = 0; i < count; ++i, position += width) {
        const unsigned slot = hls_duration_palette_id(ids, position, mask);
        if (slot >= values)
            return false;
        // Keep the addition order of the original segment durations.
        sum += palette[slot];
    }
    *total = sum;
    return true;
}

static bool sum_retained_prediction(const hls_duration_reader *durations, int32_t first, int32_t count, double *total)
{
    if ((uint32_t)first > (uint32_t)durations->count || (uint32_t)count > (uint32_t)(durations->count - first))
        return false;
    const uint64_t step = hls_duration_load(durations->payload, 0);
    double sum = *total;
    while (count > 0) {
        const uint8_t *block = durations->payload + hls_duration_block_offset((uint32_t)first);
        const uint32_t within = (uint32_t)first & (hls_duration_block_rows - 1);
        const int32_t available = hls_duration_block_rows - (int32_t)within;
        const int32_t take = count < available ? count : available;
        uint64_t bits = hls_duration_predicted_bits(block, step, within);
        const uint8_t *corrections = block + hls_duration_word_bytes;
        for (uint32_t bit = within; bit < within + (uint32_t)take; ++bit) {
            double value;
            __builtin_memcpy(&value, &bits, sizeof value);
            sum += value;
            bits += step + ((corrections[bit / 8] >> (bit % 8)) & 1u);
        }
        first += take;
        count -= take;
    }
    *total = sum;
    return true;
}

static bool sum_retained_decimal(const hls_duration_reader *durations, int32_t first, int32_t count, double *total)
{
    if ((uint32_t)first > (uint32_t)durations->count || (uint32_t)count > (uint32_t)(durations->count - first))
        return false;
    const unsigned encoding = (unsigned)durations->format.values;
    const int64_t base = (int64_t)hls_duration_load(durations->payload, 0);
    const double divisor = (double)(int64_t)hls_duration_decimal_scale(encoding);
    const uint8_t *cells = durations->payload + hls_duration_word_bytes + (size_t)first * sizeof(uint16_t);
#if defined(__SSE2__)
    const __m128d scale = _mm_set1_pd(divisor), origin = _mm_set1_pd((double)base);
    __m128d accumulator = _mm_set_sd(*total);
    for (; count >= 4; count -= 4, cells += 4 * sizeof(uint16_t)) {
        const __m128i halfs = _mm_loadl_epi64((const __m128i *)cells);
        const __m128i offsets = _mm_unpacklo_epi16(halfs, _mm_setzero_si128());
        const __m128d first_pair = _mm_div_pd(_mm_add_pd(_mm_cvtepi32_pd(offsets), origin), scale);
        const __m128d second_pair = _mm_div_pd(_mm_add_pd(_mm_cvtepi32_pd(_mm_srli_si128(offsets, 8)), origin), scale);
        // All numerators are exact binary64 integers. Keep addition serial.
        accumulator = _mm_add_sd(accumulator, first_pair);
        accumulator = _mm_add_sd(accumulator, _mm_unpackhi_pd(first_pair, first_pair));
        accumulator = _mm_add_sd(accumulator, second_pair);
        accumulator = _mm_add_sd(accumulator, _mm_unpackhi_pd(second_pair, second_pair));
    }
    double sum = _mm_cvtsd_f64(accumulator);
#else
    double sum = *total;
#endif
    for (int32_t i = 0; i < count; ++i)
        sum += hls_duration_decimal_value(cells, (uint32_t)i, base, divisor);
    *total = sum;
    return true;
}

static int32_t retain_run(live_state *state, const mpd_hls_compact_run *run, int32_t first, int32_t count,
    const mpd_hls_compact_span *prior, bool part, const hls_duration_reader *durations, int32_t *map, int32_t *key)
{
    if (!part) {
        int64_t actual;
        const int64_t expected = state->output.media_sequence + state->output.segment_count;
        if (run->parts_per_sequence != 0 || ckd_add(&actual, run->sequence, first - run->first) ||
            actual != expected || run->discontinuity < state->discontinuity)
            return MPD_HLS_LIVE_MISSING_HISTORY;
        if (state->work) {
            double total = state->output.duration;
            const double duration = run->duration;
            const double exact_integer_limit = 0x1p53;
            // Whole seconds up to 2^53 give the same total as repeated additions.
            if (durations) {
                if (durations->width) {
                    if (!sum_retained_palette(durations, first, count, &total))
                        return MPD_HLS_INVALID;
                } else if (durations->format.values >= hls_duration_decimal_first) {
                    if (!sum_retained_decimal(durations, first, count, &total))
                        return MPD_HLS_INVALID;
                } else if (durations->format.values >= hls_duration_predicted) {
                    if (!sum_retained_prediction(durations, first, count, &total))
                        return MPD_HLS_INVALID;
                } else if (!sum_retained_cycles(durations, first, count, &total)) {
                    for (int32_t i = 0; i < count; ++i) {
                        double value;
                        if (!hls_duration_at(durations, first + i, &value))
                            return MPD_HLS_INVALID;
                        total += value;
                    }
                }
            } else if (count > 1 && duration >= 0 && duration <= exact_integer_limit &&
                total >= 0 && total <= exact_integer_limit &&
                duration == (double)(int64_t)duration && total == (double)(int64_t)total &&
                duration * count <= exact_integer_limit - total) {
                total += duration * count;
            } else {
                for (int32_t i = 0; i < count; ++i)
                    total += duration;
            }
            if (!(total <= DBL_MAX))
                return MPD_HLS_INVALID;
            state->output.duration = total;
        }
        state->discontinuity = run->discontinuity;
    }
    int32_t old_map = run->map, old_key = run->key;
    if (prior && ((old_map >= 0 && (ckd_add(&old_map, old_map, prior->map_delta) || old_map < 0)) ||
        (old_key >= 0 && (ckd_add(&old_key, old_key, prior->key_delta) || old_key < 0))))
        return MPD_HLS_INVALID;
    const mpd_hls_live_snapshot *previous = &state->compact_previous->media;
    int32_t status = clone_map(state, previous, old_map, map);
    if (status < 0)
        return status;
    status = clone_key(state, previous, old_key, key);
    if (status < 0)
        return status;
    if (!part) {
        state->map = *map;
        state->key = *key;
        state->bitrate_kbps = run->bitrate_kbps;
    }
    return 0;
}

// Runs keep the same map and key throughout. Retain their source storage and
// coalesce adjacent slices with the same index translation. Span descriptors
// never depend on earlier snapshot headers or their metadata arrays.
static int32_t retain_rows(live_state *state, bool part, int32_t first, int32_t count)
{
    mpd_hls_compact_snapshot *next = state->compact;
    int32_t *span_count = part ? &next->part_history_count : &next->history_count;
    const int32_t offset = part ? next->history_count : 0;
    int32_t *written = part ? &state->output.part_count : &state->output.segment_count;
    while (count > 0) {
        const mpd_hls_compact_span *prior;
        int32_t ordinal = first;
        const mpd_hls_compact_rows *rows = hls_compact_find_rows(state->compact_previous, part, &ordinal, &prior);
        if (!rows)
            return MPD_HLS_INVALID;
        int32_t index = hls_compact_run_index(rows, ordinal);
        if (index < 0)
            return MPD_HLS_INVALID;
        const int32_t available = (prior ? prior->first + prior->count : rows->count) - ordinal;
        const int32_t take = count < available ? count : available;
        if (take <= 0)
            return MPD_HLS_INVALID;
        const int32_t end = ordinal + take;
        hls_duration_reader durations;
        const bool read_durations = !part && state->work && rows->duration_offset_plus_one > 0;
        if (read_durations && !hls_duration_open(rows, &durations))
            return MPD_HLS_INVALID;
        mpd_hls_compact_span current = {.rows = *rows};
        while (ordinal < end) {
            const mpd_hls_compact_run *run = rows->runs + index++;
            const int32_t next_run = index < rows->run_count ? rows->runs[index].first : rows->count;
            if (next_run <= ordinal)
                return MPD_HLS_INVALID;
            const int32_t size = (next_run < end ? next_run : end) - ordinal;
            int32_t map, key;
            const int32_t status = retain_run(state, run, ordinal, size, prior, part,
                read_durations ? &durations : NULL, &map, &key);
            if (status < 0)
                return status;
            const int32_t map_delta = map < 0 ? 0 : map - run->map;
            const int32_t key_delta = key < 0 ? 0 : key - run->key;
            if (current.count == 0 || current.map_delta != map_delta || current.key_delta != key_delta ||
                (!state->work && state->remap_bytes)) {
                int32_t slot;
                if (ckd_add(&slot, offset, *span_count) || slot == INT32_MAX ||
                    (state->work && slot >= state->compact_work->history_capacity))
                    return MPD_HLS_CAPACITY;
                if (current.count && state->work)
                    state->compact_work->history[slot - 1] = current;
                ++*span_count;
                current.first = ordinal;
                current.count = 0;
                current.output_first = *written;
                current.map_delta = map_delta;
                current.key_delta = key_delta;
            }
            current.count += size;
            *written += size;
            ordinal += size;
        }
        if (state->work)
            state->compact_work->history[offset + *span_count - 1] = current;
        first += take;
        count -= take;
    }
    return 0;
}

static inline bool part_sequence_at(const mpd_hls_compact_snapshot *previous, int32_t ordinal,
    int64_t *sequence)
{
    const mpd_hls_compact_span *span;
    const mpd_hls_compact_rows *rows = hls_compact_find_rows(previous, true, &ordinal, &span);
    mpd_hls_live_segment row;
    if (!rows || !hls_compact_at(rows, ordinal, span, &row))
        return false;
    *sequence = row.sequence;
    return true;
}

static int32_t part_lower_bound(const mpd_hls_compact_snapshot *previous, int64_t sequence,
    int32_t lo, int32_t hi)
{
    while (lo < hi) {
        const int32_t mid = lo + (hi - lo) / 2;
        int64_t value;
        if (!part_sequence_at(previous, mid, &value))
            return MPD_HLS_INVALID;
        if (value < sequence)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static int32_t retain_parts_between(live_state *state, const mpd_hls_compact_snapshot *previous,
    int64_t first, int64_t limit)
{
    int32_t lo = 0, hi = previous->media.part_count;
    // Both lower bounds check the same rows until the first split.
    while (lo < hi) {
        const int32_t mid = lo + (hi - lo) / 2;
        int64_t sequence;
        if (!part_sequence_at(previous, mid, &sequence))
            return MPD_HLS_INVALID;
        if (sequence >= limit) {
            hi = mid;
        } else if (sequence < first) {
            lo = mid + 1;
        } else {
            const int32_t begin = part_lower_bound(previous, first, lo, mid);
            const int32_t end = part_lower_bound(previous, limit, mid + 1, hi);
            if (begin < 0 || end < 0)
                return MPD_HLS_INVALID;
            return retain_rows(state, true, begin, end - begin);
        }
    }
    return 0;
}

enum { inline_remap_slots = 16 };

// For long metadata lists, borrow the unused end of the output byte arena.
// The remap is scratch and can be released before reading new declarations.
static int32_t prepare_remap(live_state *state, const mpd_hls_live_snapshot *previous,
    int32_t *maps, int32_t *keys)
{
    const int32_t extra_maps = previous->map_count > inline_remap_slots ? previous->map_count : 0;
    const int32_t extra_keys = previous->key_count > inline_remap_slots ? previous->key_count : 0;
    int32_t extra_slots;
    if (ckd_add(&extra_slots, extra_maps, extra_keys) ||
        ckd_mul(&state->remap_bytes, extra_slots, sizeof(int32_t)))
        return MPD_HLS_CAPACITY;
    state->map_slots = extra_maps ? inline_remap_slots : previous->map_count;
    state->key_slots = extra_keys ? inline_remap_slots : previous->key_count;
    state->map_remap = (uint8_t *)maps;
    state->key_remap = (uint8_t *)keys;
    if (state->work && state->remap_bytes) {
        if (state->remap_bytes > state->text_limit - state->output.bytes_used)
            return MPD_HLS_CAPACITY;
        state->text_limit -= state->remap_bytes;
        uint8_t *scratch = state->work->bytes + state->text_limit;
        if (extra_maps) {
            state->map_slots = extra_maps;
            state->map_remap = scratch;
        }
        if (extra_keys) {
            state->key_slots = extra_keys;
            state->key_remap = scratch + (size_t)extra_maps * sizeof(int32_t);
        }
    }
    __builtin_memset(state->map_remap, 0, (size_t)state->map_slots * sizeof(int32_t));
    __builtin_memset(state->key_remap, 0, (size_t)state->key_slots * sizeof(int32_t));
    return 0;
}

[[maybe_unused]] static int32_t retain_compact_prefix(live_state *state)
{
    const mpd_hls_compact_snapshot *previous = state->compact_previous;
    const int64_t sequence = state->output.media_sequence;
    const int64_t skipped = state->output.skipped_segments;
    if (state->visit && state->visit->delta)
        return 0;
    if (!previous)
        return skipped ? MPD_HLS_LIVE_MISSING_HISTORY : 0;
    if (sequence < previous->media.media_sequence)
        return MPD_HLS_LIVE_STALE;
    if (skipped > 0) {
        const int64_t first = sequence - previous->media.media_sequence;
        if (first >= previous->media.segment_count || skipped > previous->media.segment_count - first)
            return MPD_HLS_LIVE_MISSING_HISTORY;
        int32_t maps[inline_remap_slots], keys[inline_remap_slots];
        int32_t status = prepare_remap(state, &previous->media, maps, keys);
        if (status == 0) {
            status = retain_rows(state, false, (int32_t)first, (int32_t)skipped);
            if (status == 0 && previous->media.part_count > 0)
                status = retain_parts_between(state, previous, sequence, state->sequence);
        }
        state->map_remap = state->key_remap = NULL;
        state->map_slots = state->key_slots = 0;
        if (status < 0)
            return status;
        if (state->work) {
            state->text_limit += state->remap_bytes;
            state->compact->history = state->compact_work->history;
        }
        state->compact->history_segments = state->output.segment_count;
        state->compact->history_parts = state->output.part_count;
        state->part_start = state->output.part_count;
    }
    return retain_date_ranges(state, &previous->media);
}


static bool urls_across_prefixes(mpd_hls_live_text a, mpd_hls_live_text a_prefix,
    mpd_hls_live_text b, mpd_hls_live_text b_prefix)
{
    if (a_prefix.bytes == b_prefix.bytes && a_prefix.length == b_prefix.length)
        return hls_equal_urls(&a_prefix, a, b);
    if (a.length >= 0)
        return hls_equal_urls(&b_prefix, a, b);
    if (b.length >= 0)
        return hls_equal_urls(&a_prefix, a, b);

    const int32_t common = a_prefix.length < b_prefix.length ? a_prefix.length : b_prefix.length;
    if (!hls_equal_bytes(a_prefix.bytes, b_prefix.bytes, common))
        return false;
    const int32_t a_tail = ~a.length, b_tail = ~b.length;
    if (a_prefix.length == b_prefix.length)
        return a_tail == b_tail && hls_equal_bytes(a.bytes, b.bytes, a_tail);
    if (a_prefix.length > b_prefix.length) {
        const int32_t extra = a_prefix.length - common;
        return b_tail - a_tail == extra && a_prefix.bytes &&
            hls_equal_bytes(a_prefix.bytes + common, b.bytes, extra) &&
            hls_equal_bytes(a.bytes, b.bytes + extra, a_tail);
    }
    const int32_t extra = b_prefix.length - common;
    return a_tail - b_tail == extra && b_prefix.bytes &&
        hls_equal_bytes(b_prefix.bytes + common, a.bytes, extra) &&
        hls_equal_bytes(b.bytes, a.bytes + extra, b_tail);
}

static mpd_hls_live_text current_prefix(const live_state *state)
{
    return *state->url_prefix;
}

static const mpd_hls_live_segment *media_row(const live_state *state, bool part, int32_t index,
    mpd_hls_live_segment *scratch, mpd_hls_live_text *prefix)
{
    if (state->visit) {
        *prefix = (mpd_hls_live_text){0};
        const int32_t count = part ? state->output.part_count : state->output.segment_count;
        return index == count - 1 ? (part ? state->visit->previous_part : &state->visit->previous_segment) : NULL;
    }
    const mpd_hls_compact_span *span;
    const mpd_hls_compact_rows *rows = hls_compact_find_rows(state->compact, part, &index, &span);
    if (!rows || !hls_compact_at(rows, index, span, scratch))
        return NULL;
    *prefix = span ? rows->prefix : current_prefix(state);
    return scratch;
}


static inline mpd_url_span trim_row_reference(mpd_hls_live_text uri)
{
    if (!uri.bytes || uri.length == 0)
        return (mpd_url_span){0};
    const uint8_t *start = uri.bytes, *end = start + uri.length;
    mpd_trim_utf8(&start, &end);
    return (mpd_url_span){start, (size_t)(end - start)};
}

static inline mpd_url_span row_reference_text(mpd_hls_live_text uri, bool trimmed)
{
    return trimmed ? (mpd_url_span){uri.bytes, (size_t)uri.length} : trim_row_reference(uri);
}

static int32_t resolve_row_full(const mpd_url_base *base, mpd_url_span shared, mpd_hls_live_text uri,
    bool trimmed, uint8_t *bytes, int32_t capacity, mpd_url_span *verbatim_tail, const uint8_t **borrowed)
{
    if (shared.length || borrowed) {
        const mpd_url_span text = row_reference_text(uri, trimmed);
        const uint8_t *rejected = NULL;
        const mpd_url_span tail = shared.length && text.length
            ? mpd_url_flat_relative_tail_scan(text, borrowed ? &rejected : NULL) : (mpd_url_span){0};
        if (tail.bytes) {
            int32_t size;
            if (ckd_add(&size, shared.length, tail.length))
                return MPD_HLS_INVALID;
            if (verbatim_tail)
                *verbatim_tail = tail;
            if (!bytes)
                return size;
            if (size > capacity)
                return MPD_HLS_CAPACITY;
            __builtin_memcpy(bytes, shared.bytes, shared.length);
            __builtin_memcpy(bytes + shared.length, tail.bytes, tail.length);
            return size;
        }
        // The resolver keeps a scheme-bearing HLS URI verbatim. It also
        // keeps the raw URI when it has no usable base.
        if (borrowed && (!shared.length || (rejected && *rejected == ':')) &&
            ((!base->usable && trimmed) || mpd_url_has_scheme(text))) {
            *borrowed = text.bytes;
            return (int32_t)text.length;
        }
    }
    return mpd_url_resolve_from_base(base, uri.bytes, uri.length, MPD_URL_HLS, bytes, capacity);
}

enum { row_url_certified = 1 };

__attribute__((noinline))
static int32_t resolve_packed_row(live_state *state, bool part, int32_t mode, bool comparison,
    mpd_hls_live_text reference, mpd_hls_live_text *url)
{
    // MEDIA_URI comes from a nonempty, trimmed line. PART uses an attribute value.
    if (!state->row_url || (part && is_space_text(reference)))
        return MPD_HLS_INVALID;
    // Sizing verified the numeric recipe. Only an implicit byte range needs
    // the URL while reading rows.
    const bool recipe_only = mode == hls_packed_numeric;
    if (recipe_only && !comparison) {
        *url = (mpd_hls_live_text){0};
        return 0;
    }
    if (mode == hls_packed_token_reference && !comparison) {
        const mpd_url_span text = row_reference_text(reference, !part);
        *url = (mpd_hls_live_text){text.bytes, (int32_t)text.length};
        return 0;
    }
    if (mode == hls_packed_affixes && !comparison) {
        const hls_packed_view *writer = state->row_writers + part;
        const mpd_hls_live_text literal = writer->relative_literal;
        if (reference.length == ~literal.length && hls_equal_bytes(reference.bytes, literal.bytes, reference.length)) {
            *url = literal;
            // The complete URL was already certified in the owning lane.
            return row_url_certified;
        }
        const mpd_url_span text = row_reference_text(reference, !part);
        const int32_t shared_head = writer->shared_head;
        const mpd_url_span tail = state->shared.length ? mpd_url_flat_relative_tail(text) : (mpd_url_span){0};
        if (tail.bytes && shared_head) {
            if (tail.length > (size_t)(hls_packed_affix_bytes - shared_head))
                return MPD_HLS_CAPACITY;
            // The writer reads this tail synchronously. Its validated header already owns the directory.
            *url = (mpd_hls_live_text){tail.bytes, ~(int32_t)tail.length};
            return 0;
        }
        if (!tail.bytes && mpd_url_has_scheme(text)) {
            if (text.length > hls_packed_affix_bytes)
                return MPD_HLS_CAPACITY;
            *url = (mpd_hls_live_text){text.bytes, (int32_t)text.length};
            return 0;
        }
    }

    const mpd_hls_compact_rows *rows = part ? &state->compact->parts : &state->compact->segments;
    const int32_t size = recipe_only
        ? hls_packed_write(rows, rows->count, state->row_url, hls_packed_affix_bytes)
        : resolve_row_full(&state->base, state->shared, reference, !part, state->row_url, hls_packed_affix_bytes, NULL, NULL);
    if (size <= 0)
        return size < 0 ? size : MPD_HLS_INVALID;
    *url = (mpd_hls_live_text){state->row_url, size};
    return 0;
}

__attribute__((always_inline))
static inline int32_t resolve_row(live_state *state, bool part, bool comparison, bool borrow_url, mpd_hls_live_text reference,
    mpd_hls_live_text *url)
{
    if (state->visit) {
        const live_media_visit *visit = state->visit;
        const mpd_hls_stream_row_workspace *rows = visit->rows;
        uint8_t *bytes = part ? rows->part_urls + (size_t)visit->pending * (size_t)rows->url_capacity :
            rows->segment_urls[state->output.segment_count & 1];
        const uint8_t *resolved = bytes;
        const int32_t size = resolve_row_full(&state->base, state->shared, reference, !part, bytes, rows->url_capacity,
            NULL, borrow_url ? &resolved : NULL);
        if (size <= 0 || (resolved == bytes && size > rows->url_capacity))
            return size < 0 ? size : size ? MPD_HLS_CAPACITY : MPD_HLS_INVALID;
        *url = (mpd_hls_live_text){resolved, size};
        return 0;
    }
    const int32_t mode = part ? state->part_url_mode : state->segment_url_mode;
    return mode ? resolve_packed_row(state, part, mode, comparison, reference, url) : resolve(state, reference, url);
}

static void flush_live_parts(const live_state *state)
{
    live_media_visit *visit = state->visit;
    const int32_t first = state->output.part_count - visit->pending;
    for (int32_t i = 0; i < visit->pending; ++i)
        visit->callback(visit->context, true, first + i, visit->rows->parts + i);
    visit->pending = 0;
}

#if defined(MPD_CORPUS_WORK)
// Record the original URI and the row before compact storage moves duration or range fields.
static void profile_live_row(const live_state *state, bool part, const mpd_hls_live_segment *row,
    int32_t length, bool literal, bool implicit)
{
#define RECORD(field, bytes) mpd_profile_work(part ? "part." field : "segment." field, bytes)
    RECORD("uri", length);
    if (state->visit) {
        RECORD("visit", length);
        RECORD("callback", 0);
    } else {
        switch (part ? state->part_url_mode : state->segment_url_mode) {
        case 0: RECORD("ordinary", length); break;
        case hls_packed_affixes: RECORD("affix", length); break;
        case hls_packed_numeric:
            if (implicit)
                RECORD("numeric_url", length);
            else
                RECORD("recipe", length);
            break;
        case hls_packed_token: RECORD("token", length); break;
        case hls_packed_token_reference: RECORD("reference", length); break;
        }
        const mpd_hls_compact_rows *rows = part ? &state->compact->parts : &state->compact->segments;
        if (rows->duration_offset_plus_one > 0)
            RECORD("duration", 0);
        else if (rows->duration_offset_plus_one < 0)
            RECORD("range", 0);
        else
            RECORD("inline", 0);
    }
    if (literal)
        RECORD("literal", 0);
    else
        RECORD("computed", 0);
    if (row->flags & MPD_HLS_LIVE_DURATION_VALID)
        RECORD("valid", 0);
    else
        RECORD("invalid", 0);
    if (row->flags & MPD_HLS_LIVE_GAP)
        RECORD("gap", 0);
    else
        RECORD("present", 0);
    if (row->flags & MPD_HLS_LIVE_HAS_RANGE) {
        if (implicit)
            RECORD("inferred", 0);
        else
            RECORD("explicit", 0);
    } else if (row->flags & MPD_HLS_LIVE_RANGE_VALID) {
        RECORD("whole", 0);
    } else {
        RECORD("bad_range", 0);
    }
#undef RECORD
    if (!part) {
        const int32_t pending = state->output.part_count - state->part_start;
        mpd_profile_work(pending ? "segment.pending" : "segment.direct", pending);
    }
}
#else
#define profile_live_row(state, part, row, length, literal, implicit) ((void)0)
#endif

static int32_t append_compact_row(const live_state *state, bool part, mpd_hls_live_segment *row,
    const hls_decimal *decimal, bool literal)
{
    if (state->visit) {
        live_media_visit *visit = state->visit;
        if (part) {
            visit->previous_part = row;
            ++visit->pending;
        } else {
            visit->callback(visit->context, false, state->output.segment_count, row);
            if (row->flags & MPD_HLS_LIVE_HAS_RANGE) {
                visit->previous_segment = *row;
            } else {
                // Only report coordinates are needed. A borrowed URL may
                // stop being valid as soon as the source window moves.
                visit->previous_segment.sequence = row->sequence;
                visit->previous_segment.flags = 0;
            }
            if (visit->segment_first)
                flush_live_parts(state);
        }
        return 0;
    }
    mpd_hls_compact_rows *rows = part ? &state->compact->parts : &state->compact->segments;
    const mpd_hls_compact_rows_buffer *buffer = part ? &state->compact_work->parts : &state->compact_work->segments;
    const int32_t mode = part ? state->part_url_mode : state->segment_url_mode;
    if (mode != 0 && mode != hls_packed_numeric) {
        hls_packed_view *writer = state->row_writers + part;
        if (literal) {
            if ((uint32_t)rows->count >= (uint32_t)writer->header.count)
                return MPD_HLS_INVALID;
        } else {
            const int32_t status = hls_packed_store(writer, rows->count, row->url.bytes, row->url.length);
            if (status < 0)
                return status;
        }
    }
    if (rows->duration_offset_plus_one > 0) {
        const int32_t status = hls_duration_append(&state->row_storage[part].duration, row->duration, rows->count, decimal);
        if (status < 0)
            return status;
        row->duration = 0;
    } else if (rows->duration_offset_plus_one < 0) {
        if (!hls_range_append(&state->row_storage[part].range, rows->count, row))
            return MPD_HLS_INVALID;
        row->range = (mpd_hls_byte_range){0};
        row->flags &= ~(uint32_t)MPD_HLS_LIVE_HAS_RANGE;
    }
    mpd_profile_work(part ? "part.commit" : "segment.commit", 0);
    return hls_compact_append(rows, buffer, row, current_prefix(state));
}

static bool previous_url_matches(const live_state *state, const mpd_hls_compact_rows *rows, int32_t ordinal,
    const mpd_hls_live_segment *previous, mpd_hls_live_text previous_prefix, mpd_hls_live_text url)
{
    const mpd_hls_live_text prefix = current_prefix(state);
    if (previous->url.length != 0)
        return urls_across_prefixes(previous->url, previous_prefix, url, prefix);
    if (!hls_rows_packed(rows))
        return false;
    uint8_t bytes[hls_packed_affix_bytes];
    const int32_t size = hls_compact_write_row_url(rows, ordinal, bytes, sizeof bytes);
    return size > 0 && hls_equal_urls(&prefix, (mpd_hls_live_text){bytes, size}, url);
}

// Every result replaces the previous range, even when the new tag is empty.
static inline hls_range_result read_range(mpd_hls_byte_range *range, mpd_hls_live_text text)
{
    const int32_t status = text.bytes ? mpd_parse_hls_byte_range_utf8(text.bytes, text.length, 0, range) : 0;
    if (status == (RANGE_VALID | RANGE_EXPLICIT))
        return (hls_range_result){0, MPD_HLS_LIVE_RANGE_VALID | MPD_HLS_LIVE_HAS_RANGE};

    const int64_t implicit_size = status & RANGE_VALID ? range->end : 0;
    *range = (mpd_hls_byte_range){0};
    return (hls_range_result){implicit_size, text.bytes ? 0 : MPD_HLS_LIVE_RANGE_VALID};
}

static void finish_implicit_range(const live_state *state, mpd_hls_live_segment *row, int64_t size,
    bool part, int32_t ordinal)
{
    if (ordinal < (part ? state->part_start : 0))
        return;
    const mpd_hls_compact_rows *rows = part ? &state->compact->parts : &state->compact->segments;
    mpd_hls_live_segment previous;
    mpd_hls_live_text prefix;
    if (state->visit) {
        const mpd_hls_live_segment *previous_row = part ? state->visit->previous_part : &state->visit->previous_segment;
        if (!previous_row)
            return;
        previous = *previous_row;
        prefix = (mpd_hls_live_text){0};
    } else if (rows->count != 0) {
        // The current read has already appended the immediately preceding row.
        ordinal = rows->count - 1;
        if (!hls_compact_last(rows, &previous))
            return;
        prefix = current_prefix(state);
    } else {
        const mpd_hls_compact_span *span;
        rows = hls_compact_find_rows(state->compact, part, &ordinal, &span);
        if (!rows || !hls_compact_at(rows, ordinal, span, &previous))
            return;
        prefix = rows->prefix;
    }
    if (!(previous.flags & MPD_HLS_LIVE_HAS_RANGE) || (part && previous.map != row->map))
        return;
    if (!previous_url_matches(state, rows, ordinal, &previous, prefix, row->url))
        return;
    int64_t end;
    if (!mpd_add_offset(previous.range.end, (uint64_t)size, &end))
        return;
    row->range = (mpd_hls_byte_range){previous.range.end, end};
    row->flags |= MPD_HLS_LIVE_RANGE_VALID | MPD_HLS_LIVE_HAS_RANGE;
}

static int32_t visit_live_map(live_state *state, const mpd_hls_live_map *map, int32_t before)
{
    live_media_visit *visit = state->visit;
    const mpd_hls_stream_metadata_workspace *metadata = visit->metadata;
    if (map->url.length > metadata->map_url_capacity || state->output.map_count == INT32_MAX)
        return MPD_HLS_CAPACITY;
    __builtin_memcpy(metadata->map_url, map->url.bytes, (size_t)map->url.length);
    visit->current_map = *map;
    visit->current_map.url.bytes = metadata->map_url;
    state->map = state->output.map_count++;
    state->output.bytes_used = before;
    metadata->map(visit->context, state->map, &visit->current_map);
    return 0;
}

static int32_t visit_live_key(live_state *state, const mpd_hls_live_key *key, int32_t before)
{
    live_media_visit *visit = state->visit;
    const mpd_hls_stream_metadata_workspace *metadata = visit->metadata;
    if (state->output.key_count == INT32_MAX)
        return MPD_HLS_CAPACITY;
    visit->current_key = *key;
    int32_t used = 0;
    for (int32_t i = 0; i < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++i) {
        mpd_hls_live_text *field = visit->current_key.fields + i;
        if (field->length == 0)
            continue;
        if (field->length > metadata->key_text_capacity - used)
            return MPD_HLS_CAPACITY;
        uint8_t *output = metadata->key_text + used;
        __builtin_memcpy(output, field->bytes, (size_t)field->length);
        field->bytes = output;
        used += field->length;
    }
    state->key = state->output.key_count++;
    state->output.bytes_used = before;
    metadata->key(visit->context, state->key, &visit->current_key);
    return 0;
}

[[maybe_unused]] static int32_t read_map(live_state *state, mpd_hls_live_text value)
{
    mpd_hls_line range;
    const mpd_hls_line uri = hls_read_uri_attributes(value.bytes, value.length, &range);
    if (uri.start < 0 || is_space_text(slice(value.bytes, uri)))
        return 0;

    const int32_t before = state->output.bytes_used;
    mpd_hls_live_map row = {.key = state->key};
    int32_t status = resolve(state, slice(value.bytes, uri), &row.url);
    if (status < 0)
        return status;
    const hls_map_range_status range_status = hls_read_map_range(value.bytes, value.length, range, &row.range);
    if (range_status != HLS_MAP_RANGE_INVALID)
        row.flags = MPD_HLS_LIVE_RANGE_VALID;
    if (range_status == HLS_MAP_RANGE_PRESENT)
        row.flags |= MPD_HLS_LIVE_HAS_RANGE;

    const bool visiting = state->visit && state->visit->metadata;
    if (state->map >= 0) {
        const mpd_hls_live_map *prior = visiting ? &state->visit->current_map : state->work->maps + state->map;
        if (prior->key == row.key && prior->flags == row.flags && prior->range.start == row.range.start &&
            prior->range.end == row.range.end && hls_equal_urls(state->url_prefix, prior->url, row.url)) {
            discard_repeated_stream_url(state, before, prior->url);
            return 0;
        }
    }
    return visiting ? visit_live_map(state, &row, before) : store_map(state, &row, &state->map);
}

[[maybe_unused]] static int32_t read_key(live_state *state, mpd_hls_live_text value)
{
    mpd_hls_line fields[MPD_HLS_LIVE_KEY_FIELD_COUNT];
    mpd_hls_live_key row = {0};
    row.has_iv = mpd_hls_read_key_fields_utf8(value.bytes, value.length, fields,
                                             MPD_HLS_LIVE_KEY_FIELD_COUNT, row.iv);
    if (row.has_iv < 0)
        return row.has_iv;
    for (int32_t field = 0; field < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++field) {
        if (fields[field].length > 0)
            row.fields[field] = slice(value.bytes, fields[field]);
    }
    mpd_hls_live_text method = row.fields[MPD_HLS_LIVE_KEY_METHOD];
    if (method.length == 0)
        return 0;
    if (method.length == 4 && mpd_match_ascii_prefix(method.bytes, 4, "none", 4, true)) {
        state->key = -1;
        return 0;
    }

    const mpd_hls_live_text uri = row.fields[MPD_HLS_LIVE_KEY_URI];
    const bool resolved_uri = !is_space_text(uri);
    const int32_t before = state->output.bytes_used;
    if (resolved_uri) {
        int32_t status = resolve(state, uri, row.fields + MPD_HLS_LIVE_KEY_URI);
        if (status < 0)
            return status;
    }
    const bool visiting = state->visit && state->visit->metadata;
    if (state->key >= 0) {
        const mpd_hls_live_key *prior = visiting ? &state->visit->current_key : state->work->keys + state->key;
        int32_t field = 0;
        for (; field < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++field) {
            const bool equal = field == MPD_HLS_LIVE_KEY_URI
                ? hls_equal_urls(state->url_prefix, prior->fields[field], row.fields[field])
                : same_text(prior->fields[field], row.fields[field]);
            if (!equal)
                break;
        }
        if (field == MPD_HLS_LIVE_KEY_FIELD_COUNT) {
            discard_repeated_stream_url(state, before, prior->fields[MPD_HLS_LIVE_KEY_URI]);
            return 0;
        }
    }
    if (visiting)
        return visit_live_key(state, &row, before);
    for (int32_t field = 0; field < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++field) {
        if (row.fields[field].length == 0 || (field == MPD_HLS_LIVE_KEY_URI && resolved_uri))
            continue;
        const int32_t status = own_text(state, row.fields + field);
        if (status < 0)
            return status;
    }
    return store_key(state, &row, &state->key);
}

static int32_t read_part_fields(const uint8_t *attrs, const hls_snapshot_tag *tag, mpd_hls_live_segment *part,
    int64_t *implicit_size, hls_decimal *decimal)
{
    part->duration = tag->duration;
    if (!(tag->flags & TAG_DURATION_VALID) &&
        !read_decimal_with_fields(slice(attrs, tag->raw_duration), &part->duration, decimal))
        return MPD_HLS_INVALID;
    if (!(part->duration > 0))
        return MPD_HLS_INVALID;
    part->flags = MPD_HLS_LIVE_DURATION_VALID;
    if (tag->flags & TAG_INDEPENDENT)
        part->flags |= MPD_HLS_LIVE_INDEPENDENT;
    if (tag->flags & TAG_GAP)
        part->flags |= MPD_HLS_LIVE_GAP;

    mpd_hls_live_text range = {0};
    if (tag->byte_range.length || (tag->flags & TAG_RANGE_DECLARED))
        range = slice(attrs, tag->byte_range);
    const hls_range_result result = read_range(&part->range, range);
    *implicit_size = result.implicit_size;
    part->flags |= result.flags;
    return 0;
}

static int32_t append_part(live_state *state, const uint8_t *attrs, const hls_snapshot_tag *tag, hls_decimal *decimal)
{
    if (state->sequence_exhausted)
        return MPD_HLS_INVALID;
    int32_t count = state->output.part_count;
    if (count == INT32_MAX || state->compact->parts.count >= state->compact_work->parts.capacity)
        return MPD_HLS_CAPACITY;

    mpd_hls_live_segment local;
    mpd_hls_live_segment *part = &local;
    if (state->visit) {
        const live_media_visit *visit = state->visit;
        if (visit->pending == visit->rows->part_capacity)
            return MPD_HLS_CAPACITY;
        part = visit->rows->parts + visit->pending;
    }
    *part = (mpd_hls_live_segment){
        .sequence = state->sequence, .program_date_time = -1,
        .discontinuity = state->discontinuity, .part_index = count - state->part_start,
        .map = state->map, .key = state->key
    };
    int64_t implicit_size;
    int32_t status = read_part_fields(attrs, tag, part, &implicit_size, decimal);
    if (status < 0)
        return status;
    const bool borrow_url = implicit_size == 0 && !(part->flags & MPD_HLS_LIVE_HAS_RANGE);
    status = resolve_row(state, true, implicit_size != 0, borrow_url, slice(attrs, tag->uri), &part->url);
    if (status < 0)
        return status;
    if (implicit_size) {
        finish_implicit_range(state, part, implicit_size, true, count - 1);
        if (!(part->flags & MPD_HLS_LIVE_HAS_RANGE))
            warn_playlist(state, hls_warn_range, "Cannot infer HLS part byte range offset, ignoring range");
    }
    profile_live_row(state, true, part, tag->uri.length, status > 0, implicit_size != 0);
    status = append_compact_row(state, true, part, decimal, status > 0);
    mpd_profile_work(status < 0 ? "part.failed" : "part.accepted", 0);
    if (status < 0)
        return status;
    state->output.part_count = count + 1;
    return 0;
}

static int32_t supersede_parts(const live_state *state, int32_t map)
{
    if (state->visit) {
        const live_media_visit *visit = state->visit;
        for (int32_t i = visit->pending; i > 0 && visit->rows->parts[i - 1].map == map; --i)
            visit->rows->parts[i - 1].flags |= MPD_HLS_LIVE_SUPERSEDED;
        if (!visit->segment_first)
            flush_live_parts(state);
        return 0;
    }
    const mpd_hls_compact_rows *parts = &state->compact->parts;
    const int32_t pending = state->part_start - state->compact->history_parts;
    if ((uint32_t)pending > (uint32_t)parts->count)
        return MPD_HLS_INVALID;
    // Pending parts share the segment's sequence and discontinuity. A MAP
    // change or discontinuity ends a run before new parts can be superseded,
    // so superseded parts within each run always form a prefix.
    int32_t end = parts->count;
    for (int32_t run = parts->run_count; end > pending && run > 0; ) {
        mpd_hls_compact_run *current = state->compact_work->parts.runs + --run;
        if (current->map != map)
            break;
        current->superseded_count = end - current->first;
        end = current->first;
    }
    return 0;
}

[[maybe_unused]] static int32_t append_segment(live_state *state, mpd_hls_live_text uri)
{
    if (state->sequence_exhausted)
        return MPD_HLS_INVALID;
    int32_t count = state->output.segment_count;
    if (count == INT32_MAX || state->compact->segments.count >= state->compact_work->segments.capacity)
        return MPD_HLS_CAPACITY;
    if (state->output.duration > DBL_MAX - state->duration)
        return MPD_HLS_INVALID;

    mpd_hls_live_segment segment = {
        .range = state->pending_range,
        .duration = state->duration, .sequence = state->sequence, .program_date_time = state->program_date_time,
        .discontinuity = state->discontinuity, .part_index = -1, .map = state->map, .key = state->key,
        .flags = state->duration_valid ? MPD_HLS_LIVE_DURATION_VALID : 0,
        .declared_bitrate_kbps = state->bitrate_kbps
    };
    const hls_range_result range = state->pending_range_result;
    const int64_t implicit_size = range.implicit_size;
    segment.flags |= range.flags;
    const bool borrow_url = implicit_size == 0 && !(range.flags & MPD_HLS_LIVE_HAS_RANGE);
    int32_t status = resolve_row(state, false, implicit_size != 0, borrow_url, uri, &segment.url);
    if (status < 0)
        return status;

    const bool literal = status > 0;
    if (implicit_size) {
        finish_implicit_range(state, &segment, implicit_size, false, count - 1);
        if (!(segment.flags & MPD_HLS_LIVE_HAS_RANGE))
            warn_playlist(state, hls_warn_range, "Cannot infer EXT-X-BYTERANGE offset, ignoring range");
    }
    if (state->gap)
        segment.flags |= MPD_HLS_LIVE_GAP;
    if (state->part_start != state->output.part_count) {
        status = supersede_parts(state, segment.map);
        if (status < 0)
            return status;
    }

    profile_live_row(state, false, &segment, uri.length, literal, implicit_size != 0);
    status = append_compact_row(state, false, &segment, &state->duration_decimal, literal);
    mpd_profile_work(status < 0 ? "segment.failed" : "segment.accepted", 0);
    if (status < 0)
        return status;
    state->output.segment_count = count + 1;
    state->output.duration += state->duration;
    state->part_start = state->output.part_count;
    state->duration = 0;
    state->duration_valid = true;
    state->program_date_time = -1;
    state->pending_range = (mpd_hls_byte_range){0};
    state->pending_range_result = (hls_range_result){.flags = MPD_HLS_LIVE_RANGE_VALID};
    state->gap = false;
    if (state->sequence == INT64_MAX)
        state->sequence_exhausted = true;
    else
        ++state->sequence;
    return 0;
}

#undef profile_live_row
static bool is_yes(mpd_hls_live_text text)
{
    return text.length == 3 && mpd_match_ascii_prefix(text.bytes, 3, "yes", 3, true);
}

static bool has_attribute(mpd_hls_live_text attrs, mpd_hls_live_text name)
{
    const uint8_t *cursor = attrs.bytes, *end = attrs.bytes + attrs.length;
    mpd_hls_attribute attr;
    while (mpd_hls_next_attribute(attrs.bytes, end, &cursor, &attr)) {
        if (same_text(name, (mpd_hls_live_text){attrs.bytes + attr.key_start, attr.key_length}))
            return true;
    }
    return false;
}

static int32_t remember_date_update(live_state *state, const mpd_hls_live_declaration *prior)
{
    int32_t index = state->date_update_count;
    date_update update = {prior->attributes.bytes, prior->attributes.length, (int32_t)prior->last_msn};
    if (index < date_updates_inline) {
        state->date_updates[index] = update;
    } else {
        if (state->text_limit - state->output.bytes_used < (int32_t)sizeof update)
            return MPD_HLS_CAPACITY;
        state->text_limit -= (int32_t)sizeof update;
        __builtin_memcpy(state->work->bytes + state->text_limit, &update, sizeof update);
    }
    ++state->date_update_count;
    return index;
}

static date_update get_date_update(const live_state *state, int32_t index)
{
    if (index < date_updates_inline)
        return state->date_updates[index];

    size_t offset = (size_t)(index - date_updates_inline + 1) * sizeof(date_update);
    date_update update;
    __builtin_memcpy(&update, state->work->bytes + ((size_t)state->work->byte_capacity - offset), sizeof update);
    return update;
}

enum {
    date_attribute_filter_words = 64, date_attribute_filter_shift = 12,
    date_id_filter_words = 256, date_id_filter_shift = 16
};

static inline uint32_t date_text_hash(mpd_hls_live_text text)
{
    uint32_t hash = UINT32_C(2166136261);
    for (int32_t i = 0; i < text.length; ++i)
        hash = (hash ^ text.bytes[i]) * UINT32_C(16777619);
    return hash;
}

static inline bool remember_date_text(uint64_t *filter, uint32_t words, uint32_t shift, mpd_hls_live_text text)
{
    const uint32_t hash = date_text_hash(text);
    const uint32_t a = hash & (64u * words - 1u);
    const uint32_t b = (hash >> shift) & (64u * words - 1u);
    const uint64_t bit_a = UINT64_C(1) << (a % 64u), bit_b = UINT64_C(1) << (b % 64u);
    const bool present = (filter[a / 64u] & bit_a) && (filter[b / 64u] & bit_b);
    filter[a / 64u] |= bit_a;
    filter[b / 64u] |= bit_b;
    return present;
}

static void seed_date_attributes(uint64_t *filter, mpd_hls_live_text attrs)
{
    mpd_hls_attribute attr;
    const uint8_t *cursor = attrs.bytes;
    while (mpd_hls_next_attribute(attrs.bytes, attrs.bytes + attrs.length, &cursor, &attr)) {
        const mpd_hls_live_text name = {attrs.bytes + attr.key_start, attr.key_length};
        remember_date_text(filter, date_attribute_filter_words, date_attribute_filter_shift, name);
    }
}

static int32_t merge_date_attributes(live_state *state, mpd_hls_live_declaration *row, mpd_hls_live_text older,
    uint64_t *filter, int32_t begin, bool *changed)
{
    if (!older.length)
        return 0;
    const mpd_hls_live_text newer = *changed
        ? (mpd_hls_live_text){state->work->bytes + begin, state->output.bytes_used - begin}
        : row->attributes;
    const uint8_t *cursor = older.bytes;
    mpd_hls_attribute attr;
    while (mpd_hls_next_attribute(older.bytes, older.bytes + older.length, &cursor, &attr)) {
        const mpd_hls_live_text name = {older.bytes + attr.key_start, attr.key_length};
        // A hash hit needs an exact attribute name comparison.
        if (remember_date_text(filter, date_attribute_filter_words, date_attribute_filter_shift, name) &&
            has_attribute(newer, name))
            continue;
        if (!*changed) {
            const int32_t status = own_declaration_attributes(state, row);
            if (status < 0)
                return status;
            *changed = true;
        }
        int32_t value_end = attr.value_start + attr.value_length;
        if (older.bytes[attr.value_start - 1] == '"')
            ++value_end;
        const int32_t length = value_end - attr.key_start;
        if (length >= state->text_limit - state->output.bytes_used)
            return MPD_HLS_CAPACITY;
        state->work->bytes[state->output.bytes_used++] = ',';
        mpd_hls_live_text piece = {name.bytes, length};
        const int32_t status = own_text(state, &piece);
        if (status < 0)
            return status;
    }
    return 0;
}

static int32_t finish_date_range(live_state *state, mpd_hls_live_declaration *row)
{
    const int32_t begin = state->output.bytes_used;
    bool changed = false;
    uint64_t filter[date_attribute_filter_words] = {0};
    seed_date_attributes(filter, row->attributes);
    for (int32_t index = (int32_t)row->last_msn; index >= 0;) {
        const date_update update = get_date_update(state, index);
        index = update.previous;
        const int32_t status = merge_date_attributes(state, row, (mpd_hls_live_text){update.attributes, update.length},
            filter, begin, &changed);
        if (status < 0)
            return status;
    }
    if (changed)
        row->attributes.length = state->output.bytes_used - begin;
    row->last_msn = -1;
    return 0;
}

static bool date_id_after(mpd_hls_live_text id, mpd_hls_live_text previous)
{
    const size_t length = (size_t)(id.length < previous.length ? id.length : previous.length);
    const size_t common = mpd_matching_prefix(id.bytes, previous.bytes, length);
    return common == length ? id.length > previous.length : id.bytes[common] > previous.bytes[common];
}

static inline uint32_t date_bucket(mpd_hls_live_text id)
{
    const uint32_t hash = date_text_hash(id);
    return (hash ^ (hash >> 16)) & (date_index_buckets - 1);
}

static void index_date_ranges(live_state *state)
{
    *state->date_index = (date_range_index){0};
    // Keep the first matching declaration first even when indexing history.
    for (int32_t i = state->output.declaration_count; i > 0;) {
        --i;
        mpd_hls_live_declaration *row = state->work->declarations + i;
        if (row->kind != MPD_HLS_TAG_DATE_RANGE || !row->id.length)
            continue;
        const uint32_t bucket = date_bucket(row->id);
        row->last_part = state->date_index->buckets[bucket];
        state->date_index->buckets[bucket] = i + 1;
    }
    state->date_index_ready = true;
}

static mpd_hls_live_declaration *find_date_range(live_state *state, mpd_hls_live_text id, uint32_t *bucket)
{
    mpd_hls_live_declaration *rows = state->work->declarations;
    const int32_t count = state->output.declaration_count;
    if (!state->date_index_ready) {
        const int32_t maximum = state->max_date_index;
        // A new maximum cannot match a previous ID. Delta may already have rows.
        const bool has_history = state->compact_previous || (state->visit && state->visit->delta);
        if (!has_history && (maximum < 0 || date_id_after(id, rows[maximum].id))) {
            state->max_date_index = count;
            return NULL;
        }
        // One late update on a sorted playlist is cheaper to scan directly.
        if (count < date_index_threshold || ++state->date_linear_lookups <= 2) {
            for (int32_t i = 0; i < count; ++i)
                if (rows[i].kind == MPD_HLS_TAG_DATE_RANGE && same_text(rows[i].id, id))
                    return rows + i;
            return NULL;
        }
        index_date_ranges(state);
    }

    *bucket = date_bucket(id);
    for (int32_t link = state->date_index->buckets[*bucket]; link != 0;) {
        mpd_hls_live_declaration *row = rows + link - 1;
        if (same_text(row->id, id))
            return row;
        link = (int32_t)row->last_part;
    }
    return NULL;
}

static mpd_hls_live_text date_range_id(mpd_hls_live_text attributes)
{
    const uint8_t *cursor = attributes.bytes, *end = cursor + attributes.length;
    mpd_hls_live_text id = {0};
    mpd_hls_attribute attr;
    while (mpd_hls_next_attribute(attributes.bytes, end, &cursor, &attr)) {
        const mpd_hls_live_text name = {attributes.bytes + attr.key_start, attr.key_length};
        if (LIVE_LIT(name, "ID")) {
            id = (mpd_hls_live_text){attributes.bytes + attr.value_start, attr.value_length};
            // Only a later ID can change the selected value.
            if (mpd_find_either_byte(cursor, end, 'I', 'I') == end)
                break;
        }
    }
    return id;
}

static void read_declaration_fields(live_state *state, mpd_hls_live_declaration *row, mpd_hls_live_text *uri)
{
    const mpd_hls_live_text attrs = row->attributes;
    const int32_t kind = row->kind;
    const uint8_t *cursor = attrs.bytes, *end = attrs.bytes + attrs.length;
    mpd_hls_attribute attr;
    while (mpd_hls_next_attribute(attrs.bytes, end, &cursor, &attr)) {
        mpd_hls_live_text name = {attrs.bytes + attr.key_start, attr.key_length};
        mpd_hls_live_text value = {attrs.bytes + attr.value_start, attr.value_length};
        if (LIVE_LIT(name, "URI"))
            *uri = value;
        else if (kind == MPD_HLS_TAG_RENDITION_REPORT && LIVE_LIT(name, "LAST-MSN"))
            read_sequence(value, INT64_MAX, &row->last_msn);
        else if (kind == MPD_HLS_TAG_RENDITION_REPORT && LIVE_LIT(name, "LAST-PART"))
            read_sequence(value, INT64_MAX, &row->last_part);
        else if (kind == MPD_HLS_TAG_PART_INFORMATION && LIVE_LIT(name, "PART-TARGET"))
            read_decimal(value, &state->output.part_target);
        else if (kind == MPD_HLS_TAG_SERVER_CONTROL) {
            if (LIVE_LIT(name, "HOLD-BACK"))
                read_decimal(value, &state->output.hold_back);
            else if (LIVE_LIT(name, "PART-HOLD-BACK"))
                read_decimal(value, &state->output.part_hold_back);
            else if (LIVE_LIT(name, "CAN-SKIP-UNTIL"))
                read_decimal(value, &state->output.can_skip_until);
            else if (LIVE_LIT(name, "CAN-BLOCK-RELOAD"))
                state->output.flags = (state->output.flags & ~MPD_HLS_LIVE_CAN_BLOCK_RELOAD) |
                    (is_yes(value) ? MPD_HLS_LIVE_CAN_BLOCK_RELOAD : 0);
            else if (LIVE_LIT(name, "CAN-SKIP-DATERANGES"))
                state->output.flags = (state->output.flags & ~MPD_HLS_LIVE_CAN_SKIP_DATE_RANGES) |
                    (is_yes(value) ? MPD_HLS_LIVE_CAN_SKIP_DATE_RANGES : 0);
        }
    }
}

static int32_t read_declaration(live_state *state, int32_t kind, mpd_hls_live_text attrs)
{
    mpd_hls_live_declaration row = {.attributes = attrs, .last_msn = -1, .last_part = -1, .kind = kind};
    mpd_hls_live_text uri = {0};
    if (kind == MPD_HLS_TAG_DATE_RANGE)
        row.id = date_range_id(attrs);
    else
        read_declaration_fields(state, &row, &uri);

    if ((kind == MPD_HLS_TAG_PRELOAD_HINT || kind == MPD_HLS_TAG_RENDITION_REPORT) && !is_space_text(uri)) {
        int32_t status = resolve(state, uri, &row.url);
        if (status < 0)
            return status;
    }
    hls_declaration_visit *visit = state->visit ? state->visit->declarations : NULL;
    if (visit && kind == MPD_HLS_TAG_DATE_RANGE)
        return visit->date(visit->context, &row);
    if (state->transient_line || state->own_source_declarations) {
        const int32_t status = own_declaration_attributes(state, &row);
        if (status < 0)
            return status;
    }
    uint32_t bucket = 0;
    mpd_hls_live_declaration *prior = row.id.length > 0 ? find_date_range(state, row.id, &bucket) : NULL;
    if (prior) {
        // Keep past attribute lists as views until all updates have been seen.
        int32_t history = (int32_t)prior->last_msn;
        if (!same_text(prior->attributes, row.attributes)) {
            if (state->own_source_declarations)
                return MPD_HLS_INVALID;
            history = remember_date_update(state, prior);
            if (history < 0)
                return history;
        }
        row.last_msn = history;
        row.last_part = prior->last_part;
        *prior = row;
        return 0;
    }
    if (state->output.declaration_count == state->work->declaration_capacity)
        return MPD_HLS_CAPACITY;
    if (visit) {
        if (state->output.declaration_count == visit->position_capacity)
            return MPD_HLS_CAPACITY;
        visit->positions[state->output.declaration_count] = visit->count;
    }
    if (row.id.length > 0 && state->date_index_ready) {
        row.last_part = state->date_index->buckets[bucket];
        state->date_index->buckets[bucket] = state->output.declaration_count + 1;
    }
    state->work->declarations[state->output.declaration_count++] = row;
    return 0;
}

[[maybe_unused]] static int32_t read_auxiliary(live_state *state, mpd_hls_live_text line, int32_t event_index)
{
    if (LIVE_LIT(line, "#EXT-X-GAP")) {
        state->gap = true;
        return 0;
    }
    hls_snapshot_tag tag;
    hls_decimal *fields = state->capture_part_decimal ? &state->part_duration_decimal : NULL;
    // The header pass has already applied SKIP. Replay only checks its position.
    int32_t kind = hls_read_snapshot_with_decimal(line.bytes, line.length, false, &tag, fields);
    if (kind <= MPD_HLS_TAG_NONE)
        return kind;
    if (kind == MPD_HLS_TAG_SKIP)
        return event_index == state->skip_event ? 0 : MPD_HLS_INVALID;

    const uint8_t *attrs = line.bytes + tag.attributes_start;
    if (kind == MPD_HLS_TAG_PART)
        return append_part(state, attrs, &tag, fields);
    return read_declaration(state, kind, (mpd_hls_live_text){attrs, line.length - tag.attributes_start});
}

#if defined(MPD_CORPUS_WORK)
static inline void profile_extinf(mpd_hls_live_text value, const char *path, int32_t bytes, bool fraction)
{
    mpd_profile_work(path, bytes);
    if (bytes < value.length)
        mpd_profile_work("duration.title", value.length - bytes - 1);
    if (fraction) {
        static const char *const widths[] = {
            "duration.width1", "duration.width2", "duration.width3", "duration.width4",
            "duration.width5", "duration.width6", "duration.width7"
        };
        mpd_profile_work(widths[bytes - 3], bytes - 2);
    }
}
#else
#define profile_extinf(value, path, bytes, fraction) ((void)0)
#endif

static __attribute__((noinline)) bool read_extinf_fraction(mpd_hls_live_text value, double *duration, hls_decimal *decimal)
{
    const uint8_t *end = value.bytes + value.length;
    // A validated short decimal before the final comma has no title to scan.
    if (value.length >= 4 && value.length <= 10 && end[-1] == ',' &&
        hls_read_short_fraction(value.bytes, end - 1, duration, decimal)) {
        profile_extinf(value, "duration.framed", value.length - 1, true);
        return true;
    }
    const uint8_t *comma = mpd_find_either_byte(value.bytes, end, ',', ',');
    if (hls_read_short_fraction(value.bytes, comma, duration, decimal)) {
        profile_extinf(value, "duration.fraction", (int32_t)(comma - value.bytes), true);
        return true;
    }
    *duration = 0;
    const int32_t bytes = (int32_t)(comma - value.bytes);
    const bool parsed = read_decimal_with_fields((mpd_hls_live_text){value.bytes, bytes}, duration, decimal);
    profile_extinf(value, parsed ? "duration.general" : "duration.invalid", bytes, false);
    return parsed;
}

static inline bool read_extinf(mpd_hls_live_text value, double *duration, hls_decimal *decimal)
{
    mpd_profile_work(decimal ? "duration.fields" : "duration.number", value.length);
    if (value.length > 0 && (value.length == 1 || value.bytes[1] == ',') &&
        hls_read_decimal_digit(value.bytes[0], duration, decimal)) {
        profile_extinf(value, "duration.digit", 1, false);
        return true;
    }
    return read_extinf_fraction(value, duration, decimal);
}
#undef profile_extinf

#ifdef MPD_HLS_PREPARED_TU
static int32_t read_events(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count);
#else
static int32_t read_source_sequence(live_state *state, mpd_hls_live_text value, int32_t index, bool discontinuity)
{
    int32_t *seen = discontinuity ? &state->discontinuity_event : &state->media_sequence_event;
    if (!state->source_header)
        return index == *seen ? 0 : MPD_HLS_INVALID;
    int64_t number;
    if (*seen >= 0 || state->output.segment_count || state->output.part_count ||
        !read_sequence(value, discontinuity ? INT32_MAX : INT64_MAX, &number))
        return MPD_HLS_INVALID;
    if (discontinuity) {
        int32_t adjusted;
        if (ckd_add(&adjusted, state->discontinuity, number))
            return MPD_HLS_INVALID;
        state->output.discontinuity_sequence = (int32_t)number;
        state->discontinuity = adjusted;
    } else {
        state->sequence = state->output.media_sequence = number;
    }
    *seen = index;
    return 0;
}

static int32_t read_events(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count)
{
    hls_decimal *decimal = state->capture_segment_decimal ? &state->duration_decimal : NULL;
    for (int32_t i = 0; i < count; ++i) {
        const hls_media_event *event = events + i;
        int32_t index = start + i;
        mpd_hls_live_text value = {source + event->start, event->length};
        int32_t status = 0;
        switch (event->kind) {
        case MPD_HLS_EVENT_MEDIA_URI:
            status = append_segment(state, value);
            break;
        case MPD_HLS_EVENT_EXTINF:
            state->duration_valid = read_extinf(value, &state->duration, decimal);
            if (!state->duration_valid)
                warn_playlist(state, hls_warn_duration, "Invalid EXTINF duration, keeping segment without valid duration");
            break;
        case MPD_HLS_EVENT_BITRATE:
            state->bitrate_kbps = read_bitrate(value);
            if (state->bitrate_kbps == 0)
                warn_playlist(state, hls_warn_bitrate, "Ignoring EXT-X-BITRATE with no positive value in range");
            break;
        case MPD_HLS_EVENT_BYTERANGE: {
            mpd_hls_live_text range = value;
            if (state->transient_line && value.length == 0)
                range = (mpd_hls_live_text){0};
            state->pending_range_result = read_range(&state->pending_range, range);
            if (state->pending_range_result.flags == 0 && state->pending_range_result.implicit_size == 0)
                warn_playlist(state, hls_warn_range, "Invalid EXT-X-BYTERANGE, ignoring range");
            break;
        }
        case MPD_HLS_EVENT_MAP:
            status = read_map(state, value);
            break;
        case MPD_HLS_EVENT_KEY:
            status = read_key(state, value);
            break;
        case MPD_HLS_EVENT_PROGRAM_DATE_TIME: {
            int64_t date = read_date(value);
            if (date >= 0)
                state->program_date_time = date;
            else
                warn_playlist(state, hls_warn_date, "Invalid EXT-X-PROGRAM-DATE-TIME, ignoring timestamp");
            break;
        }
        case MPD_HLS_EVENT_MEDIA_SEQUENCE:
            status = read_source_sequence(state, value, index, false);
            break;
        case MPD_HLS_EVENT_DISCONTINUITY_SEQUENCE:
            status = read_source_sequence(state, value, index, true);
            break;
        case MPD_HLS_EVENT_DISCONTINUITY:
            if (state->discontinuity == INT32_MAX)
                return MPD_HLS_INVALID;
            if (state->visit)
                flush_live_parts(state);
            ++state->discontinuity;
            state->part_start = state->output.part_count;
            break;
        case MPD_HLS_EVENT_PLAYLIST_TYPE:
            if (!is_space_text(value))
                state->output.playlist_type = value;
            break;
        case MPD_HLS_EVENT_TARGETDURATION: {
            int64_t duration;
            if (!read_sequence(value, INT32_MAX, &duration))
                return MPD_HLS_INVALID;
            state->output.target_duration = (int32_t)duration;
            break;
        }
        case MPD_HLS_EVENT_ENDLIST:
            state->output.flags |= MPD_HLS_LIVE_ENDLIST;
            break;
        case MPD_HLS_EVENT_OTHER:
            status = read_auxiliary(state, value, index);
            break;
        default:
            break;
        }
        if (status < 0)
            return status;
    }
    return 0;
}
#endif

#ifdef MPD_HLS_PREPARED_TU
static int32_t prepare_media(live_state *state, const uint8_t *effective_url, int32_t url_length);
#else
static int32_t prepare_media(live_state *state, const uint8_t *effective_url, int32_t url_length)
{
    if (ckd_add(&state->sequence, state->output.media_sequence, state->output.skipped_segments))
        return MPD_HLS_INVALID;
    state->discontinuity = state->output.discontinuity_sequence;
    mpd_url_prepare_base(&state->base, effective_url, (size_t)url_length);
    state->shared = mpd_url_shared_directory(&state->base);
    if (state->shared.length) {
        for (int lane = 0; lane < 2; ++lane) {
            const int32_t mode = lane ? state->part_url_mode : state->segment_url_mode;
            if (mode != hls_packed_affixes)
                continue;
            hls_packed_view *writer = state->row_writers + lane;
            if (state->shared.length > (size_t)writer->header.head ||
                !hls_equal_bytes(state->shared.bytes, writer->layout, (int32_t)state->shared.length))
                continue;
            writer->shared_head = (int32_t)state->shared.length;
            const int32_t length = writer->header.head - writer->shared_head;
            // Reuse only literals in a fresh arena without replay scratch.
            if (state->compact_previous || state->compact_work->expansion || length == 0 ||
                writer->header.unit != 0 || writer->header.tail != 0 || writer->header.affix_token_bytes != 0)
                continue;
            const uint8_t *literal = writer->layout + writer->shared_head;
            const mpd_url_span text = trim_row_reference((mpd_hls_live_text){literal, length});
            const mpd_url_span tail = mpd_url_flat_relative_tail(text);
            if (tail.bytes == literal && tail.length == (size_t)length)
                writer->relative_literal = (mpd_hls_live_text){literal, ~length};
        }
    }
    const mpd_hls_live_text prefix = state->previous_prefix;
    state->reuse_previous_prefix = prefix.length > 0 && prefix.bytes &&
        state->shared.length == (size_t)prefix.length &&
        hls_equal_bytes(state->shared.bytes, prefix.bytes, prefix.length);
    return retain_compact_prefix(state);
}
#endif

__attribute__((noinline))
static bool media_utf8_valid(const uint8_t *begin, const uint8_t *end)
{
    mpd_profile_work("media.input", end - begin);
#if defined(__SSE2__)
    // Test four ASCII blocks together before falling back to the full decoder.
    while (end - begin >= 64) {
        const __m128i a = _mm_loadu_si128((const __m128i_u *)begin);
        const __m128i b = _mm_loadu_si128((const __m128i_u *)(begin + 16));
        const __m128i c = _mm_loadu_si128((const __m128i_u *)(begin + 32));
        const __m128i d = _mm_loadu_si128((const __m128i_u *)(begin + 48));
        if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(a, b), _mm_or_si128(c, d))) != 0) {
            mpd_profile_work("media.lookahead", 64);
            break;
        }
        mpd_profile_work("media.ascii64", 64);
        begin += 64;
    }
#endif
    mpd_profile_work("media.tail", end - begin);
    return mpd_utf8_is_valid(begin, end);
}

static int32_t read_streamed_events(live_state *state, const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, bool validated_utf8)
{
    const uint8_t *first = mpd_skip_utf8_bom(source, length), *end = source + length;
    if (!validated_utf8 && !media_utf8_valid(first, end))
        return MPD_HLS_INVALID;

    hls_media_event events[media_event_batch_capacity];
    const uint8_t *cursor = first;
    bool pending_uri = false;
    int32_t start = 0, count, status;
    for (;;) {
        count = mpd_hls_read_media_event_batch(source, end, &cursor, &pending_uri, events, media_event_batch_capacity);
        status = read_header(state, source, events, start, count);
        if (status < 0)
            return status;
        if (status > 0 || cursor == end)
            break;
        start += count;
    }

    status = prepare_media(state, effective_url, url_length);
    if (status < 0)
        return status;

    // The usual header fits in the first batch. Replay from the original start
    // only when the header crossed a batch, after delta and sequence are known.
    if (start != 0) {
        start = 0;
        cursor = first;
        pending_uri = false;
        count = mpd_hls_read_media_event_batch(source, end, &cursor, &pending_uri, events, media_event_batch_capacity);
    }
    for (;;) {
        status = read_events(state, source, events, start, count);
        if (status < 0 || cursor == end)
            return status;
        start += count;
        count = mpd_hls_read_media_event_batch(source, end, &cursor, &pending_uri, events, media_event_batch_capacity);
    }
}

typedef struct {
    mpd_hls_expansion_lines lines;
    bool pending_uri;
} expanded_event_reader;

typedef struct {
    const uint8_t *source;
    hls_media_event event;
    bool scratch_backed;
} expanded_event;

static inline int32_t next_expanded_event(const mpd_hls_compact_workspace *work, expanded_event_reader *reader,
    expanded_event *output)
{
    for (;;) {
        const bool first = reader->lines.offset == 0;
        mpd_hls_expansion_line line;
        const int32_t status = mpd_hls_next_expansion_line_utf8(&reader->lines, work->line, work->line_capacity, &line);
        if (status <= 0)
            return status;
        const uint8_t *source = first ? mpd_skip_utf8_bom(line.bytes, line.length) : line.bytes;
        if (mpd_hls_read_media_event_line(source, line.bytes + line.length,
            &reader->pending_uri, &output->event)) {
            output->source = source;
            output->scratch_backed = line.scratch_backed;
            return 1;
        }
    }
}

static int32_t playback_expansion_pass(live_state *state, mpd_hls_expansion_lines lines, bool header)
{
    expanded_event_reader reader = {.lines = lines};
    int32_t index = 0;
    for (;;) {
        expanded_event item;
        int32_t status = next_expanded_event(state->compact_work, &reader, &item);
        if (status <= 0)
            return status;
        const hls_media_event *event = &item.event;
        state->transient_line = item.scratch_backed;
        if (header) {
            status = read_header(state, item.source, event, index, 1);
            if (status == 0 && item.scratch_backed && state->skip_event == index)
                status = state->work ? own_text(state, &state->output.removed_date_ranges) : 0;
        } else {
            status = read_events(state, item.source, event, index, 1);
            if (status == 0 && item.scratch_backed && event->kind == MPD_HLS_EVENT_PLAYLIST_TYPE &&
                state->output.playlist_type.bytes == item.source + event->start)
                status = own_text(state, &state->output.playlist_type);
        }
        if (status != 0)
            return status;
        ++index;
    }
}

static int32_t classify_expansion(const mpd_hls_compact_workspace *work, mpd_hls_expansion_lines lines)
{
    bool first = true, header = false, started = false, master = false, media = false;
    for (;;) {
        mpd_hls_expansion_line line;
        int32_t status = mpd_hls_next_expansion_line_utf8(&lines, work->line, work->line_capacity, &line);
        if (status < 0)
            return status;
        if (status == 0)
            break;

        const uint8_t *start = first ? mpd_skip_utf8_bom(line.bytes, line.length) : line.bytes;
        const uint8_t *end = line.bytes + line.length;
        first = false;
        if (!started) {
            const uint8_t *trimmed = mpd_skip_utf8_space(start, end);
            if (trimmed != end) {
                started = true;
                header = mpd_match_ascii_prefix(trimmed, (size_t)(end - trimmed), "#extm3u", 7, true);
            }
        }
        if (!media) {
            const int32_t markers = mpd_hls_playlist_markers(line.bytes, line.length);
            media = (markers & HLS_PLAYLIST_HAS_TARGET) != 0;
            if (media && header)
                return 0;
            master |= (markers & MPD_HLS_CLASSIFY_MASTER) != 0;
        }
    }
    return !header ? MPD_HLS_INVALID : (master && !media ? MPD_HLS_MEDIA_UNSUPPORTED : 0);
}

static int32_t read_expanded_lines(live_state *state, mpd_hls_expansion_lines lines,
    const uint8_t *effective_url, int32_t url_length)
{
    int32_t status = playback_expansion_pass(state, lines, true);
    if (status < 0)
        return status;
    status = prepare_media(state, effective_url, url_length);
    if (status < 0)
        return status;
    return playback_expansion_pass(state, lines, false);
}

static int32_t classify_media(const uint8_t *source, int32_t length)
{
    int32_t kind = mpd_classify_hls_playlist_utf8(source, length, MPD_HLS_CLASSIFY_HEADER | MPD_HLS_CLASSIFY_MASTER);
    if ((kind & MPD_HLS_CLASSIFY_HEADER) == 0)
        return MPD_HLS_INVALID;
    return kind & MPD_HLS_CLASSIFY_MASTER ? MPD_HLS_MEDIA_UNSUPPORTED : 0;
}

#ifndef MPD_HLS_PREPARED_TU
static int32_t measure_retained_history(const uint8_t *source, int32_t length, const uint8_t *effective_url,
    int32_t url_length, const mpd_hls_compact_snapshot *previous, const mpd_hls_compact_workspace *work,
    mpd_hls_expansion_lines lines, mpd_hls_media_storage *storage, uint32_t *bitrate_kbps)
{
    if (!valid_previous(previous))
        return MPD_HLS_INVALID;
    mpd_hls_compact_snapshot view = {0};
    live_state state = {
        .compact = &view, .compact_previous = previous, .compact_work = work, .previous_prefix = previous->segments.prefix,
        .map = -1, .key = -1, .old_key = -1, .old_map = -1,
        .media_sequence_event = -1, .discontinuity_event = -1, .skip_event = -1
    };
    int32_t status;
    if (lines.edit_count) {
        status = playback_expansion_pass(&state, lines, true);
        // Edited header lines borrow replay scratch. Count every prior range for sizing.
        state.output.removed_date_ranges = (mpd_hls_live_text){0};
    } else {
        hls_media_event events[media_event_batch_capacity];
        const uint8_t *cursor = mpd_skip_utf8_bom(source, length), *end = source + length;
        bool pending_uri = false;
        int32_t start = 0;
        do {
            const int32_t count = mpd_hls_read_media_event_batch(source, end, &cursor, &pending_uri, events, media_event_batch_capacity);
            status = read_header(&state, source, events, start, count);
            start += count;
        } while (status == 0 && cursor < end);
    }
    if (status < 0)
        return status;
    status = prepare_media(&state, effective_url, url_length);
    if (status < 0)
        return status;
    int32_t bytes;
    if (ckd_add(&bytes, state.output.bytes_used, state.remap_bytes))
        return MPD_HLS_CAPACITY;
    *storage = (mpd_hls_media_storage){
        .rows = {.maps = state.output.map_count, .keys = state.output.key_count, .declarations = state.output.declaration_count},
        .text_bytes = bytes, .history_spans = view.history_count + view.part_history_count
    };
    *bitrate_kbps = state.bitrate_kbps;
    return 0;
}


#endif

typedef struct {
    mpd_hls_live_text id, attributes;
} date_range_measure;

typedef struct {
    mpd_hls_compact_run current;
    int32_t count, partial_periods;
} media_run_bound;

typedef struct {
    media_run_bound ordinary, shared;
    hls_duration_measure durations;
    hls_decimal decimal;
    mpd_hls_live_text range_uri;
    int64_t range_end;
    bool unknown_range, variable_duration;
} media_run_measure;

typedef struct {
    int64_t base, last, program_date_time;
    uint64_t duration_bits;
    int32_t runs, discontinuity;
    uint32_t flags, bitrate_kbps;
    bool enabled;
} media_range_measure;

typedef struct {
    media_run_measure segments, parts;
    media_range_measure ranges;
    mpd_hls_byte_range segment_range;
    int64_t implicit_size, program_date_time;
    double duration;
    int32_t epoch, part_start;
    uint32_t range_flags, bitrate_kbps;
    bool invalid_duration, gap, retained_segment;
} media_timing_measure;

static inline void measure_start_bound(media_run_bound *bound, const mpd_hls_compact_run *run)
{
    // A prior run can enter a periodic part run mid-sequence. Its
    // remaining partial sequence can require one extra run.
    if (bound->current.first > 0 && bound->current.parts_per_sequence > 1)
        ++bound->partial_periods;
    ++bound->count;
    bound->current = *run;
}

static void measure_variable_duration(media_run_measure *lane, const mpd_hls_live_segment *row, int32_t index,
    bool split, bool duration_changed)
{
    media_run_bound *ordinary = &lane->ordinary, *shared = &lane->shared;
    if (!lane->variable_duration) {
        lane->variable_duration = true;
        *shared = *ordinary;
        hls_duration_measure_start(&lane->durations, ordinary->current.duration, index);
    }
    hls_duration_measure_add(&lane->durations, row->duration, index, &lane->decimal);

    // Both runs contain the previous row and therefore have the same metadata.
    const bool matches = !split && hls_compact_metadata_matches(&shared->current, row);
    // Segment sizing uses each segment ordinal as its sequence, so range-free
    // segments with matching metadata are consecutive in both layouts.
    const bool no_range = !(row->flags & MPD_HLS_LIVE_HAS_RANGE);
    const bool simple_segment = no_range && row->part_index < 0;
#if defined(MPD_CORPUS_WORK)
    if (matches && simple_segment)
        mpd_profile_work("geometry.skipped", 0);
#endif
    const bool extends = matches && (simple_segment || hls_compact_extend_geometry(&shared->current, index, row));
    if (extends && (simple_segment || (no_range && ordinary->current.first >= shared->current.first &&
        (uint32_t)shared->current.parts_per_sequence <= 1))) {
        // A suffix of consecutive, range-free rows inherits the shared geometry.
        // A fresh part run learns a period of one when its second row arrives.
        if (duration_changed) {
            ++ordinary->count;
            ordinary->current.first = index;
            ordinary->current.sequence = row->sequence;
            ordinary->current.duration = row->duration;
            ordinary->current.parts_per_sequence = row->part_index < 0 ? 0 : -1;
        } else {
            ordinary->current.parts_per_sequence = shared->current.parts_per_sequence;
        }
        return;
    }

    bool extends_ordinary = false;
    if (matches && !duration_changed) {
        if (ordinary->current.first == shared->current.first) {
            extends_ordinary = extends;
            ordinary->current.parts_per_sequence = shared->current.parts_per_sequence;
            ordinary->current.range_step = shared->current.range_step;
        } else {
            mpd_profile_work("geometry.repeat", 0);
            extends_ordinary = hls_compact_extend_geometry(&ordinary->current, index, row);
        }
    }
    if (!extends || !extends_ordinary) {
        const mpd_hls_compact_run run = hls_compact_start_run(row, index);
        if (!extends)
            measure_start_bound(shared, &run);
        if (!extends_ordinary)
            measure_start_bound(ordinary, &run);
    }
}

static void measure_run(media_run_measure *lane, mpd_hls_live_segment *row, int32_t index,
    mpd_hls_live_text uri, bool transient, int64_t implicit_size, bool retained_segment)
{
    bool unknown = false;
    const bool part = row->part_index >= 0;
    if (implicit_size && (!part || row->part_index > 0)) {
        if (index == 0) {
            unknown = retained_segment;
        } else if (lane->unknown_range) {
            unknown = true;
        } else if (lane->ordinary.current.flags & MPD_HLS_LIVE_HAS_RANGE) {
            // The current ordinary run contains the previous row's metadata.
            if (transient || (part && lane->ordinary.current.discontinuity != row->discontinuity) ||
                !same_text(lane->range_uri, uri)) {
                unknown = true;
            } else {
                int64_t end;
                if (mpd_add_offset(lane->range_end, (uint64_t)implicit_size, &end)) {
                    row->range = (mpd_hls_byte_range){lane->range_end, end};
                    row->flags |= MPD_HLS_LIVE_RANGE_VALID | MPD_HLS_LIVE_HAS_RANGE;
                }
            }
        }
    }

    const bool split = index == 0 || unknown || lane->unknown_range;
#if defined(MPD_CORPUS_WORK)
    const int32_t previous_runs = lane->ordinary.count;
    const bool variable = lane->variable_duration;
    mpd_profile_work("compact.measure", 0);
    if (split)
        mpd_profile_work(index == 0 ? "compact.first" : "compact.range", 0);
#endif
    const bool duration_changed = index != 0 &&
        hls_duration_bits(lane->ordinary.current.duration) != hls_duration_bits(row->duration);
    if (lane->variable_duration || duration_changed)
        measure_variable_duration(lane, row, index, split, duration_changed);
    else if (split || !hls_compact_extend_shape(&lane->ordinary.current, index, row)) {
        const mpd_hls_compact_run run = hls_compact_start_run(row, index);
        measure_start_bound(&lane->ordinary, &run);
    }
#if defined(MPD_CORPUS_WORK)
    mpd_profile_work(part ? "sizing.part" : "sizing.segment", uri.length);
    if (!part) {
        // The first applicable reason wins. Range-free segments use their
        // ordinal as the sequence, so only a metadata change starts a new
        // fixed-duration run after the first row and any unknown ranges.
        const char *reason = index == 0 ? "sizing.first" :
            implicit_size ? "sizing.implicit" :
            (row->flags & MPD_HLS_LIVE_HAS_RANGE) ? "sizing.ranged" :
            split ? "sizing.unknown" : variable ? "sizing.variable" :
            duration_changed ? "sizing.duration" :
            lane->ordinary.count != previous_runs ? "sizing.metadata" : "sizing.stable";
        mpd_profile_work(reason, uri.length);
    }
#endif
    lane->unknown_range = unknown;
    if (row->flags & MPD_HLS_LIVE_HAS_RANGE) {
        lane->range_end = row->range.end;
        lane->range_uri = transient ? ((mpd_hls_live_text){0}) : uri;
    }
}

static void measure_range_column(media_range_measure *column, const mpd_hls_live_segment *row, int32_t index)
{
    const mpd_hls_byte_range range = row->range;
    if (!(row->flags & MPD_HLS_LIVE_HAS_RANGE) || range.start < 0 || range.end <= range.start ||
        (index && range.start != column->last)) {
        column->enabled = false;
        return;
    }
    if (!index)
        column->base = range.start;
    // Keep an affine prefix of equal-length ranges on the established path.
    if (range.end - column->base > UINT32_MAX ||
        (index == 1 && range.end - range.start == column->last - column->base)) {
        column->enabled = false;
        return;
    }
    column->last = range.end;
    const uint64_t duration = hls_duration_bits(row->duration);
    // Segment sizing advances the sequence by one. Its epoch covers both MAP
    // and KEY changes, and this layout keeps range geometry out of the runs.
    if (!index || column->program_date_time != row->program_date_time || column->duration_bits != duration ||
        column->discontinuity != row->discontinuity || column->flags != row->flags ||
        column->bitrate_kbps != row->declared_bitrate_kbps) {
        ++column->runs;
        column->program_date_time = row->program_date_time;
        column->duration_bits = duration;
        column->discontinuity = row->discontinuity;
        column->flags = row->flags;
        column->bitrate_kbps = row->declared_bitrate_kbps;
    }
}

[[maybe_unused]] static void measure_segment_run(media_timing_measure *timing, const mpd_hls_media_capacity *counts,
    mpd_hls_live_text uri, bool transient)
{
    mpd_hls_live_segment row = {
        .sequence = counts->segments, .part_index = -1, .discontinuity = timing->epoch,
        .duration = timing->duration, .program_date_time = timing->program_date_time,
        .range = timing->segment_range, .flags = timing->range_flags,
        .declared_bitrate_kbps = timing->bitrate_kbps
    };
    if (!timing->invalid_duration)
        row.flags |= MPD_HLS_LIVE_DURATION_VALID;
    if (timing->gap)
        row.flags |= MPD_HLS_LIVE_GAP;
    if (timing->ranges.enabled) {
        if (timing->implicit_size)
            timing->ranges.enabled = false;
        else
            measure_range_column(&timing->ranges, &row, counts->segments);
    }
    measure_run(&timing->segments, &row, counts->segments, uri, transient, timing->implicit_size,
        timing->retained_segment);
    timing->part_start = counts->parts;
    timing->duration = 0;
    timing->program_date_time = -1;
    timing->implicit_size = 0;
    timing->segment_range = (mpd_hls_byte_range){0};
    timing->range_flags = MPD_HLS_LIVE_RANGE_VALID;
    timing->invalid_duration = timing->gap = false;
}

[[maybe_unused]] static int32_t measure_part_run(media_timing_measure *timing, const mpd_hls_media_capacity *counts,
    const uint8_t *attrs, const hls_snapshot_tag *tag, mpd_hls_live_text uri, bool transient)
{
    mpd_hls_live_segment row = {
        .sequence = counts->segments, .part_index = counts->parts - timing->part_start,
        .discontinuity = timing->epoch, .program_date_time = -1
    };
    int64_t implicit_size;
    const int32_t status = read_part_fields(attrs, tag, &row, &implicit_size,
        timing->parts.durations.decimal_encoding ? &timing->parts.decimal : NULL);
    if (status < 0)
        return status;
    measure_run(&timing->parts, &row, counts->parts, uri, transient, implicit_size, false);
    return 0;
}

static int32_t measure_run_capacity(const media_run_bound *runs, int32_t rows)
{
    const int64_t bound = (int64_t)runs->count + runs->partial_periods +
        (runs->current.first > 0 && runs->current.parts_per_sequence > 1);
    return bound < rows ? (int32_t)bound : rows;
}

static int32_t measure_row_layout(const media_run_measure *lane, int32_t rows, int32_t *text_bytes,
    mpd_hls_duration_storage *durations)
{
    const int32_t ordinary = measure_run_capacity(&lane->ordinary, rows);
    if (!lane->variable_duration)
        return ordinary;
    const int32_t shared = measure_run_capacity(&lane->shared, rows);
    const mpd_hls_duration_storage plan = hls_duration_measure_plan(&lane->durations, rows, ordinary, shared);
    if (!plan.bytes || plan.bytes > INT32_MAX - *text_bytes)
        return ordinary;
    *durations = plan;
    *text_bytes += plan.bytes;
    return shared;
}

static void measure_run_capacities(mpd_hls_media_storage *storage, const media_timing_measure *timing)
{
    storage->segment_runs = measure_row_layout(&timing->segments, storage->rows.segments, &storage->text_bytes,
        &storage->segment_durations);
    storage->part_runs = measure_row_layout(&timing->parts, storage->rows.parts, &storage->text_bytes,
        &storage->part_durations);
    if (!timing->ranges.enabled || storage->rows.segments < 2)
        return;
    const int32_t runs = timing->ranges.runs;
    const int64_t size = hls_range_storage_bytes(storage->rows.segments);
    const int32_t without_sidecar = storage->text_bytes - storage->segment_durations.bytes;
    const int64_t budget = (int64_t)(storage->segment_runs - runs) * (int64_t)sizeof(mpd_hls_compact_run) +
        storage->segment_durations.bytes;
    if (size >= budget || size > INT32_MAX - without_sidecar)
        return;
    storage->segment_runs = runs;
    storage->segment_durations = (mpd_hls_duration_storage){.bytes = (int32_t)size, .values = hls_range_plan_values};
    storage->text_bytes = without_sidecar + (int32_t)size;
}

typedef struct {
    const uint8_t *bytes;
    int32_t length;
    uint32_t uri;
} media_tag_measure;

static inline uint32_t measure_uri_span(mpd_hls_line uri)
{
    // Keep the sizing state the same size as the raw tag span. Larger
    // attributes can always be parsed again.
    return (uint32_t)uri.start < UINT16_MAX && (uint32_t)uri.length <= UINT16_MAX
        ? (uint32_t)uri.start << 16 | (uint32_t)uri.length : UINT32_MAX;
}

static inline mpd_hls_line measure_read_uri_span(uint32_t span)
{
    return (mpd_hls_line){(int32_t)(span >> 16), (uint16_t)span};
}

typedef struct {
    mpd_url_base base;
    mpd_url_span shared;
    mpd_hls_live_text first_segment, first_part;
    media_tag_measure last_key, last_map;
    hls_url_reference_cache references;
    int32_t bytes, metadata_bytes;
    bool stored_prefix, distinct_segments, distinct_parts, date_conservative;

    date_range_measure date_ranges[4];
    media_timing_measure timing;
    int32_t date_range_count, date_update_count;
    int32_t date_count, date_bytes;
} media_storage_measure;

enum { date_maximum_only = -1, date_id_filter_only = -2 };

static bool start_date_id_filter(media_storage_measure *measure, mpd_hls_live_text id, uint64_t *filter)
{
    if (!filter)
        return false;
    const date_range_measure *ranges = measure->date_ranges;
    bool increasing = true;
    for (int32_t i = 1; i < measure->date_range_count; ++i)
        increasing &= date_id_after(ranges[i].id, ranges[i - 1].id);
    if (increasing && date_id_after(id, ranges[measure->date_range_count - 1].id))
        return false;

    __builtin_memset(filter, 0, date_id_filter_words * sizeof *filter);
    for (int32_t i = 0; i < measure->date_range_count; ++i)
        remember_date_text(filter, date_id_filter_words, date_id_filter_shift, ranges[i].id);
    remember_date_text(filter, date_id_filter_words, date_id_filter_shift, id);
    measure->date_range_count = date_id_filter_only;
    return true;
}

[[maybe_unused]] static int32_t measure_date_range(media_storage_measure *measure, mpd_hls_live_text attributes, bool transient,
    uint64_t *date_id_filter)
{
    // Keep a bound on all possible updates in case ID order or transient
    // input prevents continued exact tracking.
    if (ckd_add(&measure->date_count, measure->date_count, 1) ||
        ckd_add(&measure->date_bytes, measure->date_bytes, (int64_t)attributes.length + 1))
        return MPD_HLS_CAPACITY;
    if (transient)
        measure->date_conservative = true;
    if (measure->date_conservative)
        return 0;
    date_range_measure *first = measure->date_ranges;
    // Read the first ID only if another declaration could merge with it.
    if (measure->date_range_count == 0) {
        *first = (date_range_measure){.attributes = attributes};
        measure->date_range_count = 1;
        return 0;
    }
    if (!first->id.bytes) {
        first->id = date_range_id(first->attributes);
        if (!first->id.length)
            measure->date_range_count = 0;
    }

    const mpd_hls_live_text id = date_range_id(attributes);
    if (!id.length)
        return 0;

    if (measure->date_range_count < 0) {
        const bool may_update = measure->date_range_count == date_id_filter_only
            ? remember_date_text(date_id_filter, date_id_filter_words, date_id_filter_shift, id)
            : !date_id_after(id, first->id);
        if (!may_update) {
            if (measure->date_range_count == date_maximum_only)
                first->id = id;
        } else {
            ++measure->date_update_count;
        }
        return 0;
    }

    for (int32_t i = 0; i < measure->date_range_count; ++i) {
        date_range_measure *range = measure->date_ranges + i;
        if (!same_text(range->id, id))
            continue;
        if (!same_text(range->attributes, attributes)) {
            range->attributes = attributes;
            ++measure->date_update_count;
        }
        return 1;
    }

    if ((size_t)measure->date_range_count == sizeof measure->date_ranges / sizeof *measure->date_ranges) {
        if (start_date_id_filter(measure, id, date_id_filter))
            return 0;
        // This ID was checked against every prior ID. Later rows only
        // need the maximum to prove that they cannot replace any earlier row.
        mpd_hls_live_text maximum = id;
        for (int32_t i = 0; i < measure->date_range_count; ++i)
            if (date_id_after(measure->date_ranges[i].id, maximum))
                maximum = measure->date_ranges[i].id;
        first->id = maximum;
        measure->date_range_count = date_maximum_only;
        return 0;
    }
    measure->date_ranges[measure->date_range_count++] = (date_range_measure){.id = id, .attributes = attributes};
    return 0;
}

static int32_t add_date_range_storage(const media_storage_measure *measure, int32_t *bytes)
{
    const int32_t updates = measure->date_conservative ? measure->date_count : measure->date_update_count;
    const int64_t spilled = updates > date_updates_inline ? updates - date_updates_inline : 0;
    return ckd_add(bytes, *bytes, (int64_t)measure->date_bytes + measure->metadata_bytes +
        spilled * (int64_t)sizeof(date_update)) ? MPD_HLS_CAPACITY : 0;
}

static int32_t measure_metadata_text(media_storage_measure *measure, int32_t size)
{
    return ckd_add(&measure->metadata_bytes, measure->metadata_bytes, size) ? MPD_HLS_CAPACITY : 0;
}

static void measure_distinct_uri(mpd_hls_live_text *first, bool *distinct, mpd_hls_live_text uri)
{
    if (!first->bytes)
        *first = uri;
    else if (!*distinct && !same_text(*first, uri))
        *distinct = true;
}

static int32_t measure_new_media_uri(media_storage_measure *measure, mpd_hls_live_text uri)
{
    const mpd_url_span shared = hls_url_prefix_after_first(measure->shared, measure->references.next != 0);
    bool split;
    int32_t length = hls_resolve_stored_url(&measure->base, shared, uri, NULL, 0, &split);
    if (length < 0)
        return length;
    if (split && !measure->stored_prefix) {
        const hls_url_split_sizes sizes = hls_split_url_sizes(length, shared, false);
        if (sizes.stored > INT32_MAX)
            return MPD_HLS_CAPACITY;
        length = (int32_t)sizes.stored;
        measure->stored_prefix = true;
    }
    if (ckd_add(&measure->bytes, measure->bytes, length))
        return MPD_HLS_CAPACITY;
    remember_url_reference(&measure->references, uri);
    return 0;
}

static int32_t measure_media_uri(media_storage_measure *measure, mpd_hls_live_text uri)
{
    if (find_url_reference(&measure->references, uri) >= 0 || is_space_text(uri))
        return 0;
    return measure_new_media_uri(measure, uri);
}

[[maybe_unused]] static int32_t measure_segment_uri(media_storage_measure *measure, mpd_hls_live_text uri)
{
    const int32_t cached = find_url_reference(&measure->references, uri);
    if (!measure->distinct_segments) {
        // A matching cache entry can already be the first URI.
        const mpd_hls_live_text known = cached >= 0 && measure->first_segment.bytes
            ? measure->references.entries[cached] : uri;
        measure_distinct_uri(&measure->first_segment, &measure->distinct_segments, known);
    }
    // A media URI event has already passed the line trim.
    return cached >= 0 ? 0 : measure_new_media_uri(measure, uri);
}

[[maybe_unused]] static mpd_hls_live_text measure_uri_attribute(mpd_hls_live_text attrs)
{
    return slice(attrs.bytes, hls_uri_attribute(attrs.bytes, 0, attrs.length));
}

typedef struct packed_media_measure packed_media_measure;
static int32_t measure_packed_meta_url(media_storage_measure *measure, packed_media_measure *packed, mpd_hls_live_text uri);

[[maybe_unused]] static int32_t measure_key(media_storage_measure *measure, packed_media_measure *packed, mpd_hls_live_text value,
    bool new_key, int32_t *key_count)
{
    if (!new_key && measure->last_key.uri != UINT32_MAX) {
        const mpd_hls_line field = measure_read_uri_span(measure->last_key.uri);
        if (field.length == 0)
            return 0;
        const mpd_hls_live_text uri = slice(value.bytes, field);
        return packed ? measure_packed_meta_url(measure, packed, uri) : measure_media_uri(measure, uri);
    }
    mpd_hls_line fields[MPD_HLS_LIVE_KEY_FIELD_COUNT];
    const int32_t status = hls_scan_key_fields(value.bytes, value.length, fields, MPD_HLS_LIVE_KEY_FIELD_COUNT);
    if (status < 0)
        return status;
    const mpd_hls_live_text method = slice(value.bytes, fields[MPD_HLS_LIVE_KEY_METHOD]);
    if (method.length == 0 || (method.length == 4 && mpd_match_ascii_prefix(method.bytes, 4, "none", 4, true))) {
        measure->last_key.uri = 0;
        return 0;
    }
    measure->last_key.uri = measure_uri_span(fields[MPD_HLS_LIVE_KEY_URI]);
    const mpd_hls_live_text uri = slice(value.bytes, fields[MPD_HLS_LIVE_KEY_URI]);
    if (new_key) {
        ++*key_count;
        const bool resolve_uri = !is_space_text(uri);
        for (int32_t field = 0; field < MPD_HLS_LIVE_KEY_FIELD_COUNT; ++field) {
            if (field == MPD_HLS_LIVE_KEY_URI && resolve_uri)
                continue;
            if (measure_metadata_text(measure, fields[field].length) < 0)
                return MPD_HLS_CAPACITY;
        }
    }
    return packed ? measure_packed_meta_url(measure, packed, uri) : measure_media_uri(measure, uri);
}


enum { ordinary_url_segment = 1u, ordinary_url_part = 2u };

struct packed_media_measure {
    hls_packed_probe *segments, *parts;
    int32_t metadata_bytes;
    bool conservative_urls, keep_ordinary;
    struct {
        hls_url_reference_cache references;
        int32_t sizes[compact_url_cache];
        bool flat[compact_url_cache];
        uint8_t observed[compact_url_cache];
        int32_t bytes;
        bool available, stored_prefix;
    } ordinary;
};

// The ordinary writer keeps the first unique URL whole and may store the
// directory before subsequent tails. Its cache includes both lanes and
// metadata, in event order, even while the packed probes treat them separately.
static void measure_ordinary_url(const media_storage_measure *measure, packed_media_measure *packed,
    mpd_hls_live_text uri, int32_t size, mpd_url_span flat, uint8_t lane)
{
    const mpd_url_span shared = hls_url_prefix_after_first(measure->shared, packed->ordinary.references.next != 0);
    int32_t stored = size;
    if (shared.length) {
        bool split = flat.bytes != NULL;
        if (split) {
            stored = (int32_t)flat.length;
        } else {
            stored = hls_resolve_stored_url(&measure->base, shared, uri, NULL, 0, &split);
        }
        if (stored >= 0 && split && !packed->ordinary.stored_prefix) {
            const hls_url_split_sizes sizes = hls_split_url_sizes(stored, shared, false);
            stored = sizes.stored > INT32_MAX ? MPD_HLS_CAPACITY : (int32_t)sizes.stored;
            packed->ordinary.stored_prefix = true;
        }
    }
    if (stored < 0 || ckd_add(&packed->ordinary.bytes, packed->ordinary.bytes, stored)) {
        packed->ordinary.available = false;
        return;
    }
    const unsigned slot = remember_url_reference(&packed->ordinary.references, uri);
    packed->ordinary.sizes[slot] = size;
    packed->ordinary.flat[slot] = flat.bytes != NULL;
    packed->ordinary.observed[slot] = lane;
}

static int32_t measure_packed_metadata(packed_media_measure *measure, int32_t size)
{
    return ckd_add(&measure->metadata_bytes, measure->metadata_bytes, size) ? MPD_HLS_CAPACITY : 0;
}

// Drop the extra ordinary accounting when a lane already looks worth packing.
// The final probe can still reject its layout, in which case sizing will replay.
[[gnu::noinline]] static bool ordinary_trial_needed(const hls_packed_probe *probe)
{
    hls_packed_header layout = {0};
    int64_t bytes = probe->bytes;
    hls_packed_choose_affixes(probe, 0, 0, &layout, &bytes);
    if (hls_packed_saves_space(probe->bytes, bytes))
        return false;
    const int32_t token_bytes = hls_packed_token_bytes(probe);
    if (token_bytes)
        hls_packed_choose_affixes(probe, token_bytes, hls_packed_token_flags(probe), &layout, &bytes);
    return !hls_packed_saves_space(probe->bytes, bytes);
}

[[maybe_unused]] static int32_t measure_row_url(const media_storage_measure *measure, packed_media_measure *packed,
    hls_packed_probe *probe, mpd_hls_live_text uri, bool transient)
{
    const size_t maximum = probe->allow_wide ? hls_packed_affix_bytes : mpd_url_numeric_bytes;
    if (packed->ordinary.available && !probe->disabled &&
        (probe->count == compact_url_cache || probe->count == 4 * compact_url_cache) &&
        !packed->segments->saw_wide && !packed->parts->saw_wide && !packed->keep_ordinary)
        packed->ordinary.available = ordinary_trial_needed(probe);
    const int32_t cached = packed->ordinary.available ? find_url_reference(&packed->ordinary.references, uri) : -1;
    if (probe->disabled && cached >= 0) {
        probe->shared_rows += packed->ordinary.flat[cached];
        return hls_packed_observe(probe, NULL, packed->ordinary.sizes[cached], uri, (mpd_url_span){0}, 0);
    }
    const bool trimmed = probe == packed->segments;
    const uint8_t lane = trimmed ? ordinary_url_segment : ordinary_url_part;
    if (probe->saw_wide && cached >= 0 && !transient) {
        // A stable reference already observed in this affix-only lane
        // cannot change the measured prefix, suffix or width.
        if (packed->ordinary.observed[cached] & lane)
            return hls_packed_account_url(probe, packed->ordinary.sizes[cached]) ? 0 : MPD_HLS_CAPACITY;
        packed->ordinary.observed[cached] |= lane;
    }
    if (!transient && !probe->disabled && probe->count >= 2 &&
        (cached >= 0 || !packed->ordinary.available) && probe->fixed && probe->head == probe->first_size &&
        probe->token_width == 0 && same_text(probe->first_reference, uri)) {
        // The same source bytes resolve to the already observed first URL.
        if (!hls_packed_account_url(probe, probe->first_size))
            return MPD_HLS_CAPACITY;
        if (probe->numeric_valid)
            ++probe->numeric.rows;
        return 0;
    }
    if (!trimmed && cached < 0 && is_space_text(uri))
        return MPD_HLS_INVALID;
    if (!transient && probe->count == 0)
        probe->first_reference = uri;
#if defined(MPD_CORPUS_WORK)
    bool same_head = false;
#endif
    if (probe->count >= 2 && !probe->numeric_valid && !probe->disabled) {
        // Once the numeric recipe is ruled out, affix and token probing can read
        // an unchanged reference directly while sizing the owning arena.
        const mpd_url_span text = row_reference_text(uri, trimmed);
        const size_t shared = measure->shared.length;
        if (shared && shared <= (size_t)probe->head && hls_equal_bytes(probe->first, measure->shared.bytes, (int32_t)shared)) {
#if defined(MPD_CORPUS_WORK)
            same_head = true;
#endif
            const mpd_url_span tail = mpd_url_flat_relative_tail(text);
            const int32_t token_extent = probe->token_width ? probe->token_width + probe->token_suffix + probe->token_prefix : 0;
            if (tail.bytes && tail.length <= maximum - shared && tail.length >= (size_t)probe->tail &&
                tail.length >= (size_t)token_extent) {
                const int32_t size = (int32_t)(shared + tail.length);
                if (packed->ordinary.available && cached < 0)
                    measure_ordinary_url(measure, packed, uri, size, tail, lane);
                return hls_packed_observe(probe, NULL, size, uri, tail, (int32_t)shared);
            }
        }
        if (text.length <= maximum && mpd_url_has_scheme(text)) {
            if (packed->ordinary.available && cached < 0)
                measure_ordinary_url(measure, packed, uri, (int32_t)text.length, (mpd_url_span){0}, lane);
            return hls_packed_observe(probe, NULL, (int32_t)text.length, uri, text, 0);
        }
    }
    uint8_t bytes[hls_packed_affix_bytes];
    mpd_url_span verbatim_tail = {0};
    int32_t size = resolve_row_full(&measure->base, measure->shared, uri, trimmed,
        probe->disabled ? NULL : bytes, probe->disabled ? 0 : (int32_t)maximum, &verbatim_tail, NULL);
    if (size == MPD_HLS_CAPACITY)
        size = verbatim_tail.bytes ? (int32_t)(measure->shared.length + verbatim_tail.length)
            : resolve_row_full(&measure->base, measure->shared, uri, trimmed, NULL, 0, NULL, NULL);
    if (size <= 0)
        return size < 0 ? size : MPD_HLS_INVALID;
#if defined(MPD_CORPUS_WORK)
    if (verbatim_tail.bytes && !probe->disabled && (size_t)size <= maximum) {
        // resolve_row_full joined both spans in the temporary buffer.
        // Record the first reason the caller could not use a borrowed row.
        const size_t shared = measure->shared.length;
        const int32_t extent = probe->token_width ? probe->token_width + probe->token_suffix + probe->token_prefix : 0;
        const char *reason = probe->count < 2 ? "joined.initial" :
            probe->numeric_valid ? (probe->token_width ? "joined.numeric_token" : "joined.numeric") :
            shared > (size_t)probe->head ? "joined.short_head" :
            !same_head ? "joined.different" :
            verbatim_tail.length < (size_t)probe->tail ? "joined.short_tail" :
            verbatim_tail.length < (size_t)extent ? "joined.short_token" : "joined.unknown";
        mpd_profile_work(reason, size);
        mpd_profile_work("joined.directory", shared);
        mpd_profile_work("joined.tail", verbatim_tail.length);
        mpd_profile_work(probe->variable_first ? "joined.variable" : probe->prefix_periods ? "joined.periodic" :
            probe->token_width ? "joined.token" : "joined.plain", size);
    }
#endif
    if (packed->ordinary.available && cached < 0)
        measure_ordinary_url(measure, packed, uri, size, verbatim_tail, lane);
    if (verbatim_tail.bytes && (probe->disabled || (size_t)size > maximum))
        ++probe->shared_rows;
    return hls_packed_observe(probe, bytes, size, uri, verbatim_tail, 0);
}

static int32_t measure_packed_meta_url(media_storage_measure *measure, packed_media_measure *packed, mpd_hls_live_text uri)
{
    if (is_space_text(uri))
        return 0;
    if (!packed->conservative_urls) {
        const int32_t status = measure_media_uri(measure, uri);
        if (status < 0)
            return status;
    }
    mpd_url_span flat = {0};
    const int32_t size = resolve_row_full(&measure->base, measure->shared, uri, false, NULL, 0, &flat, NULL);
    if (size >= 0 && packed->ordinary.available && find_url_reference(&packed->ordinary.references, uri) < 0)
        measure_ordinary_url(measure, packed, uri, size, flat, 0);
    return size < 0 ? size : measure_packed_metadata(packed, size);
}

static inline bool count_media_tag(media_tag_measure *previous, mpd_hls_live_text value, bool transient)
{
    const mpd_hls_live_text prior = {previous->bytes, previous->length};
    if (!transient && prior.bytes && same_text(prior, value))
        return false;
    previous->bytes = transient ? NULL : value.bytes;
    previous->length = value.length;
    return true;
}

// Align the hot event dispatch for packed sizing on x64.
#ifndef MPD_HLS_PREPARED_TU
[[gnu::aligned(32)]] static int32_t measure_media_events(const uint8_t *source, const hls_media_event *events, int32_t count,
    mpd_hls_media_capacity *counts, media_storage_measure *measure, packed_media_measure *packed, bool transient,
    uint64_t *date_id_filter)
{
    for (int32_t i = 0; i < count; ++i) {
        const hls_media_event *event = events + i;
        const mpd_hls_live_text value = {source + event->start, event->length};
        mpd_hls_live_text uri = {0};
        hls_packed_probe *probe = NULL;
        int32_t status;
        switch (event->kind) {
        case MPD_HLS_EVENT_MEDIA_URI:
            measure_segment_run(&measure->timing, counts, value, transient);
            ++counts->segments;
            if (!packed) {
                status = measure_segment_uri(measure, value);
                if (status < 0)
                    return status;
                continue;
            }
            uri = value;
            probe = packed->segments;
            if (packed->ordinary.available)
                measure_distinct_uri(&measure->first_segment, &measure->distinct_segments, uri);
            break;
        case MPD_HLS_EVENT_MAP: {
            const bool new_map = count_media_tag(&measure->last_map, value, transient);
            if (new_map) {
                ++counts->maps;
                ++measure->timing.epoch;
            }
            if (new_map || measure->last_map.uri == UINT32_MAX) {
                const mpd_hls_line field = hls_uri_attribute(value.bytes, 0, value.length);
                measure->last_map.uri = measure_uri_span(field);
                uri = slice(value.bytes, field);
            } else {
                uri = slice(value.bytes, measure_read_uri_span(measure->last_map.uri));
            }
            break;
        }
        case MPD_HLS_EVENT_KEY: {
            const bool new_key = count_media_tag(&measure->last_key, value, transient);
            if (new_key) {
                ++measure->timing.epoch;
                // The same MAP can produce a new record after the active key changes.
                measure->last_map.bytes = NULL;
            }
            status = measure_key(measure, packed, value, new_key, &counts->keys);
            if (status < 0)
                return status;
            break;
        }
        case MPD_HLS_EVENT_EXTINF: {
            hls_decimal *decimal = measure->timing.segments.durations.decimal_encoding
                ? &measure->timing.segments.decimal : NULL;
            measure->timing.invalid_duration = !read_extinf(value, &measure->timing.duration, decimal);
            break;
        }
        case MPD_HLS_EVENT_DISCONTINUITY:
            ++measure->timing.epoch;
            measure->timing.part_start = counts->parts;
            break;
        case MPD_HLS_EVENT_PROGRAM_DATE_TIME: {
            const int64_t date = read_date(value);
            if (date >= 0)
                measure->timing.program_date_time = date;
            break;
        }
        case MPD_HLS_EVENT_BITRATE:
            measure->timing.bitrate_kbps = read_bitrate(value);
            break;
        case MPD_HLS_EVENT_BYTERANGE: {
            // An empty expanded range is treated as absent during playback.
            const mpd_hls_live_text range = transient && value.length == 0 ? ((mpd_hls_live_text){0}) : value;
            const hls_range_result result = read_range(&measure->timing.segment_range, range);
            measure->timing.implicit_size = result.implicit_size;
            measure->timing.range_flags = result.flags;
            break;
        }
        case MPD_HLS_EVENT_PLAYLIST_TYPE:
            if (!is_space_text(value) && (status = measure_metadata_text(measure, value.length)) < 0)
                return status;
            break;
        case MPD_HLS_EVENT_OTHER: {
            hls_snapshot_tag tag;
            const uint8_t *line = value.bytes;
            if (LIVE_LIT(value, "#EXT-X-GAP")) {
                measure->timing.gap = true;
                break;
            }
            hls_decimal *fields = measure->timing.parts.durations.decimal_encoding ? &measure->timing.parts.decimal : NULL;
            int32_t kind = hls_read_snapshot_with_decimal(line, value.length, true, &tag, fields);
            if (kind > MPD_HLS_TAG_NONE && kind != MPD_HLS_TAG_SKIP && kind != MPD_HLS_TAG_PART)
                ++counts->declarations;
            if (kind == MPD_HLS_TAG_SKIP) {
                if (!packed)
                    return MPD_HLS_MEDIA_UNSUPPORTED;
                packed->ordinary.available = false;
                measure->timing.retained_segment = tag.skipped > 0;
                measure->timing.ranges.enabled = false;
                status = measure_metadata_text(measure, tag.removed_ranges.length);
                if (status < 0)
                    return status;
            }
            if (kind < 0)
                return kind;
            if (kind == MPD_HLS_TAG_DATE_RANGE) {
                const mpd_hls_live_text attributes = {line + tag.attributes_start,
                    value.length - tag.attributes_start};
                status = measure_date_range(measure, attributes, transient, date_id_filter);
                if (status < 0)
                    return status;
                counts->declarations -= status;
            }
            if (kind == MPD_HLS_TAG_PART) {
                const uint8_t *attrs = line + tag.attributes_start;
                uri = slice(attrs, tag.uri);
                status = measure_part_run(&measure->timing, counts, attrs, &tag, uri, transient);
                if (status < 0)
                    return status;
                ++counts->parts;
                if (packed)
                    probe = packed->parts;
                if (!packed || packed->ordinary.available)
                    measure_distinct_uri(&measure->first_part, &measure->distinct_parts, uri);
            } else if (kind == MPD_HLS_TAG_PRELOAD_HINT || kind == MPD_HLS_TAG_RENDITION_REPORT) {
                uri = measure_uri_attribute((mpd_hls_live_text){line + tag.attributes_start,
                    value.length - tag.attributes_start});
            }
            const bool copy_attributes = kind > MPD_HLS_TAG_NONE && kind != MPD_HLS_TAG_PART &&
                kind != MPD_HLS_TAG_SKIP && (kind != MPD_HLS_TAG_DATE_RANGE || transient);
            if (copy_attributes &&
                (status = measure_metadata_text(measure, value.length - tag.attributes_start)) < 0)
                return status;
            break;
        }
        default: break;
        }
        if (uri.bytes) {
            if (probe)
                status = measure_row_url(measure, packed, probe, uri, transient);
            else if (packed)
                status = measure_packed_meta_url(measure, packed, uri);
            else
                status = measure_media_uri(measure, uri);
            if (status < 0)
                return status;
        }
    }
    return 0;
}
#endif

typedef struct {
    int32_t (*read_events)(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count);
    int32_t (*read_header)(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count);
    int32_t (*prepare_media)(live_state *state, const uint8_t *effective_url, int32_t url_length);
    int32_t (*measure_media_events)(const uint8_t *source, const hls_media_event *events, int32_t count,
    mpd_hls_media_capacity *counts, media_storage_measure *measure, packed_media_measure *packed, bool transient,
    uint64_t *date_id_filter);
} hls_source_kernel_table;

#ifdef MPD_HLS_PREPARED_TU
extern const hls_source_kernel_table hls_source_kernels;

static int32_t read_events(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count)
{
    return hls_source_kernels.read_events(state, source, events, start, count);
}

static int32_t read_header(live_state *state, const uint8_t *source, const hls_media_event *events,
    int32_t start, int32_t count)
{
    return hls_source_kernels.read_header(state, source, events, start, count);
}

static int32_t prepare_media(live_state *state, const uint8_t *effective_url, int32_t url_length)
{
    return hls_source_kernels.prepare_media(state, effective_url, url_length);
}

#else
const hls_source_kernel_table hls_source_kernels = {
    .read_events = read_events,
    .read_header = read_header,
    .prepare_media = prepare_media,
    .measure_media_events = measure_media_events,
};
#endif

#ifndef MPD_HLS_PREPARED_TU
static int32_t measure_media_storage(const uint8_t *source, int32_t length, mpd_hls_media_capacity *result,
    media_storage_measure *measure, packed_media_measure *packed, bool validated_utf8)
{
    int32_t status = classify_media(source, length);
    if (status < 0)
        return status;

    const uint8_t *cursor = mpd_skip_utf8_bom(source, length), *end = source + length;
    if (!validated_utf8 && !media_utf8_valid(cursor, end))
        return MPD_HLS_INVALID;

    mpd_hls_media_capacity counts = {0};
    hls_media_event events[media_event_batch_capacity];
    uint64_t date_id_filter[date_id_filter_words];
    bool pending_uri = false;
    while (cursor != end) {
        int32_t count = mpd_hls_read_media_event_batch(source, end, &cursor, &pending_uri, events,
            media_event_batch_capacity);
        status = measure_media_events(source, events, count, &counts, measure, packed, false, date_id_filter);
        if (status < 0)
            return status;
    }
    *result = counts;
    return 0;
}

static int32_t measure_expanded_storage(const mpd_hls_compact_workspace *work, mpd_hls_expansion_lines lines,
    media_storage_measure *measure, packed_media_measure *packed, mpd_hls_media_capacity *output)
{
    const int32_t classification = classify_expansion(work, lines);
    if (classification != 0)
        return classification;
    expanded_event_reader reader = {.lines = lines};
    for (;;) {
        expanded_event item;
        int32_t status = next_expanded_event(work, &reader, &item);
        if (status <= 0)
            return status;
        status = measure_media_events(item.source, &item.event, 1, output, measure, packed, item.scratch_backed, NULL);
        if (status < 0)
            return status;
    }
}

#endif

static int32_t finish_ordinary_storage(const media_storage_measure *measure, int32_t bytes,
    mpd_hls_media_storage *storage)
{
    storage->text_bytes = bytes;
    const int32_t status = add_date_range_storage(measure, &storage->text_bytes);
    if (status < 0)
        return status;
    storage->segment_urls = measure->distinct_segments ? storage->rows.segments : 0;
    storage->part_urls = measure->distinct_parts ? storage->rows.parts : 0;
    return 0;
}

// Callers validate the URL buffer and clear the output before sizing.
#ifndef MPD_HLS_PREPARED_TU
static int32_t measure_ordinary_storage(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_media_storage *result, bool validated_utf8)
{
    media_storage_measure measure = {
        .timing = {.program_date_time = -1, .range_flags = MPD_HLS_LIVE_RANGE_VALID}
    };
    mpd_url_prepare_base(&measure.base, effective_url, (size_t)url_length);
    measure.shared = mpd_url_shared_directory(&measure.base);
    mpd_hls_media_storage storage = {0};
    int32_t status = measure_media_storage(source, length, &storage.rows, &measure, NULL, validated_utf8);
    if (status < 0)
        return status;
    status = finish_ordinary_storage(&measure, measure.bytes, &storage);
    if (status < 0)
        return status;
    measure_run_capacities(&storage, &measure.timing);
    *result = storage;
    return 0;
}

static int32_t measure_media_playlist(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_media_storage *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_media_storage){0};
    if (!valid_buffer(effective_url, url_length))
        return MPD_HLS_INVALID;
    return measure_ordinary_storage(source, length, effective_url, url_length, result, false);
}

int32_t mpd_hls_measure_media_storage_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, mpd_hls_media_storage *result)
{
    const int32_t status = measure_media_playlist(source, length, effective_url, url_length, result);
    return mpd_log_result(MPD_LOG_HLS, status, MPD_LOG_TRACE, "hls.media", "HLS media playlist sizing");
}

#endif

static int32_t prepare_compact_expansion(const uint8_t *source, int32_t length,
    const uint8_t *url, int32_t url_length, const mpd_hls_compact_workspace *work, mpd_hls_expansion_lines *lines)
{
    if (!work || !work->expansion)
        return 0;
    if (!valid_buffer(work->line, work->line_capacity))
        return MPD_HLS_INVALID;
    mpd_hls_variable_options options = work->variables ? *work->variables : (mpd_hls_variable_options){0};
    options.effective_url = url;
    options.effective_url_length = url_length;
    return mpd_hls_prepare_expansion_replay_utf8(source, length, &options, work->expansion, lines);
}

typedef struct {
    mpd_hls_media_storage ordinary;
    int64_t narrow_floor;
    bool saw_wide, ordinary_exact;
} wide_media_storage_choice;

static int64_t narrow_mixed_url_floor(const hls_packed_probe *wide, int32_t short_storage, size_t shared)
{
    // A wide lane cannot use the narrow packed layout. Even if every row
    // borrows the directory, the narrow mixed plan keeps the row offsets.
    int64_t text = wide->bytes;
    if (wide->count > 2)
        text -= (int64_t)(wide->count - 2) * (int64_t)shared;
    const int64_t offsets = wide->count > 1 ? (int64_t)wide->count * (int64_t)sizeof(mpd_hls_line) : 0;
    return short_storage + offsets + (text > 0 ? text : 0);
}

static inline int32_t finish_packed_storage(media_storage_measure *measure, packed_media_measure *packed,
    bool can_use_ordinary, wide_media_storage_choice *choice, mpd_hls_packed_media_storage *output)
{
    hls_packed_probe *segments = packed->segments, *parts = packed->parts;
    if (!hls_packed_finish_probe(segments, &output->segments))
        output->media.segment_urls = segments->count > 1 ? segments->count : 0;
    if (!hls_packed_finish_probe(parts, &output->parts))
        output->media.part_urls = parts->count > 1 ? parts->count : 0;
    if (can_use_ordinary && !output->segments.bytes && !output->parts.bytes) {
        // There is no packed layout to compare with the ordinary plan.
        if (choice)
            choice->saw_wide = false;
        if (packed->ordinary.available)
            return finish_ordinary_storage(measure, packed->ordinary.bytes, &output->media);
        // The ordinary estimator still handles any case not covered here.
        return MPD_HLS_CAPACITY;
    }
    if (choice && choice->saw_wide) {
        const bool narrow_segments = !segments->saw_wide && output->segments.bytes != 0;
        const bool narrow_parts = !parts->saw_wide && output->parts.bytes != 0;
        if (narrow_segments)
            choice->narrow_floor = narrow_mixed_url_floor(parts, output->segments.bytes, measure->shared.length);
        else if (narrow_parts)
            choice->narrow_floor = narrow_mixed_url_floor(segments, output->parts.bytes, measure->shared.length);
        else if (packed->ordinary.available) {
            // Neither lane packs under the narrow limit. Its ordinary tally
            // has already been measured in this pass.
            choice->ordinary.rows = output->media.rows;
            choice->ordinary_exact = finish_ordinary_storage(measure, packed->ordinary.bytes, &choice->ordinary) == 0;
        }
    }
    // When every row URL is packed, playback's normalized URL cache sees
    // only metadata. Use its exact text budget when there is no prior prefix.
    if (!packed->conservative_urls && (output->segments.bytes || !segments->count) && (output->parts.bytes || !parts->count))
        packed->metadata_bytes = measure->bytes;
    int64_t segment_bytes = output->segments.bytes ? output->segments.bytes : segments->bytes;
    int64_t part_bytes = output->parts.bytes ? output->parts.bytes : parts->bytes;
    if (!packed->conservative_urls) {
        // Stable input keeps the first URL complete and stores a shared
        // directory once. Count both before deducting known relative tails.
        if (!output->segments.bytes && output->parts.bytes && segments->shared_rows > 2)
            segment_bytes -= (int64_t)(segments->shared_rows - 2) * (int64_t)measure->shared.length;
        if (!output->parts.bytes && output->segments.bytes && parts->shared_rows > 2)
            part_bytes -= (int64_t)(parts->shared_rows - 2) * (int64_t)measure->shared.length;
    }
    if (ckd_add(&output->media.text_bytes, packed->metadata_bytes, segment_bytes) ||
        ckd_add(&output->media.text_bytes, output->media.text_bytes, part_bytes))
        return MPD_HLS_CAPACITY;
    return add_date_range_storage(measure, &output->media.text_bytes);
}

static int64_t measured_media_workspace(const mpd_hls_media_storage *size)
{
    return (int64_t)size->text_bytes +
        ((int64_t)size->segment_urls + size->part_urls) * (int64_t)sizeof(mpd_hls_line) +
        ((int64_t)size->segment_runs + size->part_runs) * (int64_t)sizeof(mpd_hls_compact_run) +
        (int64_t)size->rows.maps * (int64_t)sizeof(mpd_hls_live_map) +
        (int64_t)size->rows.keys * (int64_t)sizeof(mpd_hls_live_key) +
        (int64_t)size->rows.declarations * (int64_t)sizeof(mpd_hls_live_declaration) +
        (int64_t)size->history_spans * (int64_t)sizeof(mpd_hls_compact_span);
}

#ifndef MPD_HLS_PREPARED_TU
// Keep the two URL probes in separate stack frames for the freestanding build.
__attribute__((noinline))
static int32_t measure_packed_parts(const uint8_t *source, int32_t length, media_storage_measure *measure,
    const mpd_hls_compact_workspace *work, mpd_hls_expansion_lines lines, bool retained_metadata, bool can_use_ordinary,
    hls_packed_probe *segments, wide_media_storage_choice *choice, mpd_hls_packed_media_storage *output)
{
    hls_packed_probe parts = {.allow_wide = choice != NULL};
    packed_media_measure packed = {.segments = segments, .parts = &parts,
        .conservative_urls = lines.edit_count != 0 || retained_metadata, .ordinary.available = can_use_ordinary};
    // A prepared replay has already validated the original bytes, even without edits.
    int32_t status = lines.edit_count ? measure_expanded_storage(work, lines, measure, &packed, &output->media.rows)
        : measure_media_storage(source, length, &output->media.rows, measure, &packed, lines.source != NULL);
    if (choice)
        choice->saw_wide = segments->saw_wide || parts.saw_wide;
    if (status < 0)
        return status;
    return finish_packed_storage(measure, &packed, can_use_ordinary, choice, output);
}

// Keep URL probe storage separate from the timing and metadata estimators.
__attribute__((noinline))
static int32_t measure_packed_segments(const uint8_t *source, int32_t length, media_storage_measure *measure,
    const mpd_hls_compact_workspace *work, mpd_hls_expansion_lines lines, bool retained_metadata, bool can_use_ordinary,
    wide_media_storage_choice *choice, mpd_hls_packed_media_storage *output)
{
    hls_packed_probe segments = {.allow_wide = choice != NULL};
    return measure_packed_parts(source, length, measure, work, lines, retained_metadata, can_use_ordinary,
        &segments, choice, output);
}

// Small, ordinary playlists do not need the URL probes or history estimator.
__attribute__((noinline))
static int32_t measure_full_packed_media(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *expansion, bool range_columns,
    wide_media_storage_choice *choice, mpd_hls_packed_media_storage *result)
{
    mpd_hls_expansion_lines lines = {0};
    int32_t status = prepare_compact_expansion(source, length, effective_url, url_length, expansion, &lines);
    if (status < 0)
        return status;
    mpd_hls_media_storage retained = {0};
    uint32_t bitrate_kbps = 0;
    if (previous) {
        status = measure_retained_history(source, length, effective_url, url_length, previous, expansion, lines,
            &retained, &bitrate_kbps);
        if (status < 0)
            return status;
    }

    const bool can_use_ordinary = !lines.edit_count && !previous;
    media_storage_measure measure = {.date_conservative = retained.rows.declarations != 0,
        .timing = {.program_date_time = -1, .range_flags = MPD_HLS_LIVE_RANGE_VALID, .bitrate_kbps = bitrate_kbps,
            .ranges.enabled = range_columns && can_use_ordinary}};
    mpd_url_prepare_base(&measure.base, effective_url, (size_t)url_length);
    measure.shared = mpd_url_shared_directory(&measure.base);
    status = measure_packed_segments(source, length, &measure, expansion, lines, retained.text_bytes != 0,
        can_use_ordinary, choice, result);
    if (choice && choice->ordinary_exact)
        measure_run_capacities(&choice->ordinary, &measure.timing);
    if (status == MPD_HLS_CAPACITY && can_use_ordinary && !result->segments.bytes && !result->parts.bytes) {
        result->media = (mpd_hls_media_storage){0};
        return measure_ordinary_storage(source, length, effective_url, url_length, &result->media, true);
    }
    if (status < 0)
        return status;

    mpd_hls_media_storage *media = &result->media;
    if (ckd_add(&media->rows.maps, media->rows.maps, retained.rows.maps) ||
        ckd_add(&media->rows.keys, media->rows.keys, retained.rows.keys) ||
        ckd_add(&media->rows.declarations, media->rows.declarations, retained.rows.declarations) ||
        ckd_add(&media->text_bytes, media->text_bytes, retained.text_bytes))
        return MPD_HLS_CAPACITY;
    media->history_spans = retained.history_spans;
    measure_run_capacities(media, &measure.timing);
    return 0;
}

// The old plan accounts for already shared ordinary URLs as well as other
// packed lanes. Compare the total before paying for a new large affix layout.
__attribute__((noinline))
static int32_t prefer_smaller_wide_plan(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, int32_t wide_status, bool range_columns,
    mpd_hls_packed_media_storage *result)
{
    mpd_hls_packed_media_storage narrow = {0};
    const int32_t narrow_status = measure_full_packed_media(source, length, effective_url, url_length,
        NULL, NULL, range_columns, NULL, &narrow);
    if (narrow_status < 0)
        return narrow_status == MPD_HLS_CAPACITY ? wide_status : narrow_status;
    if (wide_status < 0 || measured_media_workspace(&narrow.media) <= measured_media_workspace(&result->media))
        *result = narrow;
    return 0;
}

static int32_t measure_packed_media(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *expansion, bool range_columns, mpd_hls_packed_media_storage *result)
{
    if (!result)
        return MPD_HLS_INVALID;
    result->media = (mpd_hls_media_storage){0};
    result->segments.bytes = result->segments.header_bytes = result->parts.bytes = result->parts.header_bytes = 0;
    if (!source || length <= 0 || !valid_buffer(effective_url, url_length))
        return MPD_HLS_INVALID;
    if (length < 4096 && !previous && (!expansion || !expansion->expansion))
        return measure_ordinary_storage(source, length, effective_url, url_length, &result->media, false);
    wide_media_storage_choice choice = {0};
    const int32_t status = measure_full_packed_media(source, length, effective_url, url_length, previous,
        expansion, range_columns, previous || expansion ? NULL : &choice, result);
    if (!choice.saw_wide)
        return status;
    if (!choice.ordinary_exact) {
        if (status == 0 && measured_media_workspace(&result->media) <= choice.narrow_floor)
            return 0;
        return prefer_smaller_wide_plan(source, length, effective_url, url_length, status, range_columns, result);
    }
    if (status < 0 || measured_media_workspace(&choice.ordinary) <= measured_media_workspace(&result->media)) {
        result->media = choice.ordinary;
        result->segments.bytes = result->segments.header_bytes = result->parts.bytes = result->parts.header_bytes = 0;
    }
    return 0;
}

int32_t mpd_hls_measure_packed_media_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *expansion, mpd_hls_packed_media_storage *result)
{
    return measure_packed_media(source, length, effective_url, url_length, previous, expansion, false, result);
}

int32_t mpd_hls_measure_packed_media_with_ranges_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *expansion, mpd_hls_packed_media_storage *result)
{
    return measure_packed_media(source, length, effective_url, url_length, previous, expansion, true, result);
}

#endif

#ifdef MPD_HLS_PREPARED_TU
static int32_t read_seekable_media_events(live_state *state, const mpd_hls_seekable_source *source,
    hls_source_expansion *expansion, const uint8_t *effective_url, int32_t url_length);
#endif

static int32_t prepare_packed_writer(const mpd_hls_compact_rows *rows, hls_packed_view *writer)
{
    writer->relative_literal = (mpd_hls_live_text){0};
    writer->shared_head = writer->end = writer->anchor = 0;
    if (!hls_rows_packed(rows) || !hls_packed_open(rows, &writer->header, &writer->layout, &writer->body))
        return 0;
    writer->index_bytes = writer->header.unit < 0
        ? hls_packed_index_bytes(writer->header.unit, writer->header.count) : 0;
    if (writer->header.mode == hls_packed_token && (writer->header.token_flags & hls_packed_token_raw_tail))
        return hls_packed_token_reference;
    return writer->header.mode;
}
static int32_t read_media(const uint8_t *source, int32_t length, const uint8_t *effective_url, int32_t url_length,
#ifdef MPD_HLS_PREPARED_TU
    const mpd_hls_seekable_source *seekable, hls_source_expansion *expansion, bool own_source_declarations,
    const mpd_hls_compact_workspace *compact_work, const mpd_hls_compact_snapshot *compact_previous,
    live_media_visit *visit,
#else
    const mpd_hls_compact_workspace *compact_work, const mpd_hls_compact_snapshot *compact_previous,
#endif
    mpd_hls_compact_snapshot *compact, mpd_hls_live_text *prefix, uint8_t *row_url, int32_t reserved,
    hls_row_writer *row_storage)
{
    const mpd_hls_live_workspace *work = &compact_work->media;
#ifdef MPD_HLS_PREPARED_TU
    if ((!seekable && (!source || length <= 0)) || !valid_buffer(effective_url, url_length) || !valid_work(work) ||
#else
    if (!source || length <= 0 || !valid_buffer(effective_url, url_length) || !valid_work(work) ||
#endif
        (compact_previous && !valid_previous(compact_previous)))
        return MPD_HLS_INVALID;
    int32_t status;
    mpd_hls_expansion_lines lines = {0};
#ifdef MPD_HLS_PREPARED_TU
    if (!seekable) {
        status = prepare_compact_expansion(source, length, effective_url, url_length, compact_work, &lines);
        if (status < 0)
            return status;
        status = lines.edit_count ? classify_expansion(compact_work, lines) : classify_media(source, length);
        if (status < 0)
            return status;
    }
#else
    status = prepare_compact_expansion(source, length, effective_url, url_length, compact_work, &lines);
    if (status < 0)
        return status;
    status = lines.edit_count ? classify_expansion(compact_work, lines) : classify_media(source, length);
    if (status < 0)
        return status;
#endif

    date_update updates[date_updates_inline];
    date_range_index date_index;
    // Both lane layouts stay intact while rows are appended.
    hls_packed_view row_writers[2];
    live_state state = {
        .work = work, .date_updates = updates, .date_index = &date_index,
        .max_date_index = -1, .text_limit = work->byte_capacity,
        .url_prefix = prefix,
        .previous_prefix = compact_previous ? compact_previous->segments.prefix : (mpd_hls_live_text){0},
        .compact = compact, .compact_previous = compact_previous, .compact_work = compact_work, .row_url = row_url,
        .row_storage = row_storage, .row_writers = row_writers,
#ifdef MPD_HLS_PREPARED_TU
        .visit = visit,
#endif
        .output = {
            .maps = work->maps,
            .keys = work->keys, .declarations = work->declarations, .bytes_used = reserved,
            .target_duration = -1, .part_target = -1, .hold_back = -1, .part_hold_back = -1, .can_skip_until = -1
        },
        .segment_url_mode = prepare_packed_writer(&compact->segments, row_writers),
        .part_url_mode = prepare_packed_writer(&compact->parts, row_writers + 1),
        .capture_segment_decimal = compact->segments.duration_offset_plus_one > 0 &&
            row_storage[0].duration.format.values >= hls_duration_decimal_first,
        .capture_part_decimal = compact->parts.duration_offset_plus_one > 0 &&
            row_storage[1].duration.format.values >= hls_duration_decimal_first,
        .program_date_time = -1, .map = -1, .key = -1, .duration_valid = true,
        .pending_range_result = {.flags = MPD_HLS_LIVE_RANGE_VALID},
        .media_sequence_event = -1, .discontinuity_event = -1, .skip_event = -1, .old_key = -1, .old_map = -1
    };
#ifdef MPD_HLS_PREPARED_TU
    if (seekable) {
        state.own_source_declarations = own_source_declarations;
        status = read_seekable_media_events(&state, seekable, expansion, effective_url, url_length);
    } else
        status = lines.edit_count ? read_expanded_lines(&state, lines, effective_url, url_length)
            : read_streamed_events(&state, source, length, effective_url, url_length, lines.source != NULL);
#else
    status = lines.edit_count ? read_expanded_lines(&state, lines, effective_url, url_length)
        : read_streamed_events(&state, source, length, effective_url, url_length, lines.source != NULL);
#endif
    if (status < 0)
        return status;
    if (state.visit)
        flush_live_parts(&state);
    if (state.visit && state.visit->metadata) {
        state.output.maps = NULL;
        state.output.keys = NULL;
    }
    if (state.output.playlist_type.bytes && !owns_text(&state, state.output.playlist_type)) {
        status = own_text(&state, &state.output.playlist_type);
        if (status < 0)
            return status;
    }
    if (state.output.removed_date_ranges.bytes && !owns_text(&state, state.output.removed_date_ranges)) {
        status = own_text(&state, &state.output.removed_date_ranges);
        if (status < 0)
            return status;
    }
    if (state.output.hold_back < 0 && state.output.target_duration > 0)
        state.output.hold_back = 3.0 * state.output.target_duration;
    // Validate the final part even if no report needs rendition coordinates.
    mpd_hls_live_segment scratch;
    mpd_hls_live_text last_prefix;
    int64_t last_msn = -1;
    int64_t last_part = -1;
    if (state.output.part_count > 0) {
        const mpd_hls_live_segment *part = media_row(&state, true, state.output.part_count - 1, &scratch, &last_prefix);
        if (!part)
            return MPD_HLS_INVALID;
        if (part->sequence >= last_msn) {
            last_msn = part->sequence;
            last_part = part->part_index;
        }
    }
    if (state.date_index_ready) {
        for (int32_t i = 0; i < state.output.declaration_count; ++i) {
            mpd_hls_live_declaration *row = work->declarations + i;
            if (row->kind == MPD_HLS_TAG_DATE_RANGE)
                row->last_part = -1;
        }
    }
    bool report_defaults_ready = false;
    for (int32_t i = 0; i < state.output.declaration_count; ++i) {
        mpd_hls_live_declaration *row = work->declarations + i;
        if (row->kind == MPD_HLS_TAG_DATE_RANGE && row->last_msn >= 0) {
            status = finish_date_range(&state, row);
            if (status < 0)
                return status;
        } else if (row->kind == MPD_HLS_TAG_RENDITION_REPORT && (row->last_msn < 0 || row->last_part < 0)) {
            if (!report_defaults_ready) {
                const mpd_hls_live_segment *last = state.output.segment_count > 0
                    ? media_row(&state, false, state.output.segment_count - 1, &scratch, &last_prefix) : NULL;
                if (last && last->sequence > last_msn) {
                    last_msn = last->sequence;
                    last_part = -1;
                }
                report_defaults_ready = true;
            }
            if (row->last_msn < 0)
                row->last_msn = last_msn;
            if (row->last_part < 0)
                row->last_part = last_part;
        }
        if (row->attributes.bytes && !owns_text(&state, row->attributes)) {
            status = own_declaration_attributes(&state, row);
            if (status < 0)
                return status;
        }
        if (row->id.length == 0)
            row->id = (mpd_hls_live_text){0};
    }

    compact->media = state.output;
    return 0;
}

static bool valid_compact_buffer(const mpd_hls_compact_rows_buffer *buffer)
{
    return buffer->capacity >= 0 && valid_buffer(buffer->urls, buffer->url_capacity) &&
        valid_buffer(buffer->runs, buffer->run_capacity);
}


static int32_t own_packed_url_storage(mpd_hls_compact_rows *rows, const mpd_hls_packed_url_storage *storage,
    uint8_t *bytes, int32_t capacity, int32_t *used)
{
    if (storage->bytes == 0)
        return storage->header_bytes == 0 ? 0 : MPD_HLS_INVALID;
    if (storage->header_bytes < (int32_t)sizeof(hls_packed_header) ||
        storage->header_bytes > (int32_t)sizeof storage->header)
        return MPD_HLS_INVALID;
    hls_packed_header header;
    __builtin_memcpy(&header, storage->header, sizeof header);
    if (storage->header_bytes != hls_packed_header_size(&header) ||
        storage->bytes != hls_packed_storage_size(&header, storage->header_bytes))
        return MPD_HLS_INVALID;
    if (storage->bytes > capacity - *used)
        return MPD_HLS_CAPACITY;
    __builtin_memcpy(bytes + *used, storage->header, (size_t)storage->header_bytes);
    rows->shared_url = (mpd_hls_line){hls_owned_url_marker, *used};
    *used += storage->bytes;
    return 0;
}

static bool packed_rows_complete(const mpd_hls_compact_rows *rows)
{
    if (!hls_rows_packed(rows))
        return true;
    hls_packed_header header;
    uint8_t *layout, *body;
    return hls_packed_open(rows, &header, &layout, &body) && rows->count == header.count;
}

#ifdef MPD_HLS_PREPARED_TU
static int32_t read_compact_media(const uint8_t *source, int32_t length, const mpd_hls_seekable_source *seekable,
    hls_source_expansion *expansion, bool own_source_declarations,
#else
static int32_t read_compact_media(const uint8_t *source, int32_t length,
#endif
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *workspace, const mpd_hls_packed_media_storage *storage,
    uint8_t *row_url, mpd_hls_compact_snapshot *result)
{
    if (!result || previous == result)
        return MPD_HLS_INVALID;
    *result = (mpd_hls_compact_snapshot){0};
    if (!workspace || !valid_compact_buffer(&workspace->segments) ||
        !valid_compact_buffer(&workspace->parts) ||
        !valid_buffer(workspace->history, workspace->history_capacity) ||
        !valid_buffer(workspace->line, workspace->line_capacity) ||
        !valid_buffer(workspace->media.bytes, workspace->media.byte_capacity) ||
        (previous && workspace->history && previous->history == workspace->history))
        return MPD_HLS_INVALID;

    const mpd_hls_live_workspace *media = &workspace->media;
    mpd_hls_compact_snapshot view = {
        .segments = {.runs = workspace->segments.runs, .text = media->bytes, .text_length = media->byte_capacity},
        .parts = {.runs = workspace->parts.runs, .text = media->bytes, .text_length = media->byte_capacity}
    };
    int32_t reserved = 0;
    hls_row_writer rows[2];
    const mpd_hls_media_storage *plan = storage ? &storage->media : workspace->storage;
    if (plan) {
        if (plan->text_bytes < 0)
            return MPD_HLS_INVALID;
        if (plan->text_bytes > media->byte_capacity)
            return MPD_HLS_CAPACITY;
    }
    if (storage) {
        int32_t status = own_packed_url_storage(&view.segments, &storage->segments,
            media->bytes, media->byte_capacity, &reserved);
        if (status < 0)
            return status;
        status = own_packed_url_storage(&view.parts, &storage->parts,
            media->bytes, media->byte_capacity, &reserved);
        if (status < 0)
            return status;
    }
    if (plan && plan->segment_durations.bytes) {
        const int32_t status = plan->segment_durations.values == hls_range_plan_values
            ? hls_range_prepare(&rows[0].range, &view.segments, &plan->segment_durations,
                plan->rows.segments, media->bytes, plan->text_bytes, &reserved)
            : hls_duration_prepare(&rows[0].duration, &view.segments, &plan->segment_durations,
                plan->rows.segments, media->bytes, plan->text_bytes, &reserved);
        if (status < 0)
            return status;
    }
    if (plan && plan->part_durations.bytes) {
        const int32_t status = hls_duration_prepare(&rows[1].duration, &view.parts, &plan->part_durations,
            plan->rows.parts, media->bytes, plan->text_bytes, &reserved);
        if (status < 0)
            return status;
    }

    mpd_hls_live_text prefix = {0};
#ifdef MPD_HLS_PREPARED_TU
    const int32_t status = read_media(source, length, effective_url, url_length, seekable, expansion, own_source_declarations,
        workspace, previous, NULL, &view,
#else
    const int32_t status = read_media(source, length, effective_url, url_length, workspace, previous, &view,
#endif
        &prefix, row_url, reserved, rows);
    if (status < 0)
        return status;
    if (!packed_rows_complete(&view.segments) || !packed_rows_complete(&view.parts) ||
        (view.segments.duration_offset_plus_one < 0 && rows[0].range.count != view.segments.count) ||
        (view.segments.duration_offset_plus_one > 0 && !hls_duration_complete(&rows[0].duration, view.segments.count)) ||
        (view.parts.duration_offset_plus_one > 0 && !hls_duration_complete(&rows[1].duration, view.parts.count)))
        return MPD_HLS_INVALID;
    view.segments.prefix = view.parts.prefix = prefix;
    view.segments.text_length = view.parts.text_length = view.media.bytes_used;
    *result = view;
    return 0;
}

static int32_t log_media(int32_t status, const char *source, const mpd_hls_live_snapshot *result)
{
    if (status != 0 || !result)
        return mpd_log_result(MPD_LOG_HLS, status, MPD_LOG_DEBUG, "hls.media", source);
    mpd_log_values(MPD_LOG_DEBUG, "hls.media", source, "segments", result->segment_count, "parts", result->part_count);
    if (result->flags & MPD_HLS_LIVE_DELTA)
        mpd_log_values(MPD_LOG_VERBOSE, "hls.media", "Applied HLS delta update",
            "media_sequence", result->media_sequence, "skipped_segments", result->skipped_segments);
    return status;
}

#ifndef MPD_HLS_PREPARED_TU
int32_t mpd_hls_read_compact_media_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *workspace, mpd_hls_compact_snapshot *result)
{
    const int32_t status = read_compact_media(source, length, effective_url, url_length, previous, workspace, NULL, NULL, result);
    return log_media(status, "HLS media playlist", status == 0 ? &result->media : NULL);
}

int32_t mpd_hls_read_packed_media_utf8(const uint8_t *source, int32_t length,
    const uint8_t *effective_url, int32_t url_length, const mpd_hls_compact_snapshot *previous,
    const mpd_hls_compact_workspace *workspace, const mpd_hls_packed_media_storage *storage,
    mpd_hls_compact_snapshot *result)
{
    uint8_t row_url[hls_packed_affix_bytes];
    const int32_t status = storage ? read_compact_media(source, length, effective_url, url_length,
        previous, workspace, storage, row_url, result) : MPD_HLS_INVALID;
    return log_media(status, "Packed HLS media playlist", status == 0 ? &result->media : NULL);
}
#else
#include "hls-prepared-impl.h"
#endif
