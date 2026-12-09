#include "dash-file.h"
#include "dash-list-anchors.h"
#include "dash-timeline-row.h"
#include "dash-x86-vector.h"
#include "../mpd-bytes.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-dash-compact.h"
#include "../mpd-utf8.h"
#include "../mpd-url-internal.h"

#include <stdckdint.h>

static int32_t fill_input(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t capacity, int32_t end)
{
    const int32_t offset = cursor->position - cursor->buffer_offset;
    int32_t retained = offset >= 0 && offset <= cursor->buffered ? cursor->buffered - offset : 0;
    if (retained && offset >= retained) {
        __builtin_memcpy(input, input + offset, (size_t)retained);
    } else if (offset > 0) {
        for (int32_t i = 0; i < retained; ++i)
            input[i] = input[offset + i];
    }
    cursor->buffer_offset = cursor->position;
    cursor->buffered = retained;
    const int32_t left = end - cursor->position;
    const int32_t limit = left < capacity ? left : capacity;
    while (retained < limit) {
        const int32_t got = source->read_at(source->context, cursor->position + retained, input + retained,
            limit - retained);
        if (got <= 0 || got > limit - retained)
            return MPD_DASH_INVALID;
        retained += got;
    }
    cursor->buffered = retained;
    return retained;
}

static int32_t available_input_until(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t capacity, int32_t needed, int32_t end)
{
    const int32_t offset = cursor->position - cursor->buffer_offset;
    if (offset >= 0 && offset <= cursor->buffered) {
        const int32_t available = cursor->buffered - offset;
        if (available >= needed || available == end - cursor->position)
            return available;
    }
    return fill_input(cursor, source, input, capacity, end);
}

static inline int32_t available_input(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t capacity, int32_t needed)
{
    return available_input_until(cursor, source, input, capacity, needed, source->length);
}

static int32_t skip_space(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t capacity, int32_t end)
{
    const int32_t cached = cursor->position - cursor->buffer_offset;
    if (cursor->position < end && (uint32_t)cached < (uint32_t)cursor->buffered && input[cached] == '<')
        return 0;
    while (cursor->position < end) {
        const int32_t available = available_input_until(cursor, source, input, capacity, 1, end);
        if (available < 0)
            return available;
        const int32_t offset = cursor->position - cursor->buffer_offset;
        const int32_t left = end - cursor->position;
        const int32_t length = available < left ? available : left;
        const uint8_t *text = input + offset;
        int32_t skip = 0;
        while (skip < length && mpd_xml_space(text[skip]))
            ++skip;
        cursor->position += skip;
        if (skip < length)
            break;
    }
    return 0;
}

static bool matching_at(const uint8_t *text, int32_t available, const char *literal, int32_t length)
{
    return available >= length &&
        mpd_matching_prefix(text, (const uint8_t *)literal, (size_t)length) == (size_t)length;
}

int32_t dash_stream_timing_row(dash_source_timing_reader *reader, mpd_dash_timeline_run *row)
{
    dash_stream_cursor *cursor = &reader->cursor;
    const int32_t skipped = skip_space(cursor, reader->source, reader->input, reader->capacity, reader->end);
    if (skipped < 0 || cursor->position == reader->end)
        return skipped;
    int32_t available = available_input_until(cursor, reader->source, reader->input, reader->capacity, 4, reader->end);
    if (available < 0)
        return available;
    const uint8_t *text = reader->input + (cursor->position - cursor->buffer_offset);
    if (available < 4 || text[0] != '<' || text[1] != 'S')
        return 0;
    const uint8_t *end = dash_read_plain_timeline_row(text, text + available, row);
    if (!end && available < reader->capacity && available < reader->end - cursor->position) {
        available = fill_input(cursor, reader->source, reader->input, reader->capacity, reader->end);
        if (available < 0)
            return available;
        text = reader->input;
        end = dash_read_plain_timeline_row(text, text + available, row);
    }
    if (!end)
        return 0;
    cursor->position += (int32_t)(end - text);
    return 1;
}

static void reuse_resident_media_prefix(const dash_stream_cursor *cursor, const uint8_t *input,
    int32_t offset, int32_t available, dash_projected_row_prefix *prefix)
{
    static const char opener[] = "<SegmentURL media=\"";
    enum { opener_bytes = sizeof opener - 1 };
    const int32_t prior = prefix->previous_media - cursor->buffer_offset;
    if (prior <= 0 || offset - prior < dash_replay_common_prefix_bytes ||
        available - opener_bytes < dash_replay_common_prefix_bytes ||
        !matching_at(input + offset, available, opener, opener_bytes))
        return;

    // Both spans are resident. The previous row already validated these
    // bytes as literal content under the same quote.
    const uint8_t *previous = input + prior;
    const uint8_t *current = input + offset + opener_bytes;
    int32_t matched = 0;
    static_assert(dash_replay_common_prefix_bytes % dash_list_anchor_key_bytes == 0);
    while (matched < dash_replay_common_prefix_bytes &&
        dash_list_anchor_key_equal(previous + matched, current + matched))
        matched += dash_list_anchor_key_bytes;
    prefix->media = opener_bytes + matched;
    prefix->common_media_prefix = matched == dash_replay_common_prefix_bytes;
}

[[clang::always_inline]]
static inline int32_t scan_file_row(const uint8_t *input, int32_t end, int32_t offset,
    int32_t name_prefix, mpd_xml_token *media, mpd_xml_token *range, dash_projected_row_prefix *prefix,
    dash_projected_row_prefix *scanned)
{
    if (name_prefix != 0)
        return dash_scan_prefixed_stream_list_row(input, end, offset, name_prefix, media, range,
            prefix ? prefix : scanned, prefix != NULL);
    return prefix ? dash_scan_projected_list_row(input, end, offset, media, range, prefix) :
        dash_scan_stream_list_row(input, end, offset, media, range, scanned);
}

// Zero means the complete row was not eligible for collapse. When a row
// crosses the cache boundary, resume its literal attribute scan after retaining the row.
[[clang::always_inline]]
static inline int32_t try_row(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t capacity, int32_t end, mpd_xml_token *media, mpd_xml_token *range,
    dash_projected_row_prefix *prefix, const uint8_t *name_prefix, int32_t prefix_bytes, int32_t *literal)
{
    if (prefix_bytes > capacity - 11)
        return 0;
    const int32_t opener_bytes = 11 + prefix_bytes;
    int32_t available = available_input_until(cursor, source, input, capacity, opener_bytes, end);
    if (available < 0)
        return available;
    const int32_t left = end - cursor->position;
    if (available > left)
        available = left;
    int32_t offset = cursor->position - cursor->buffer_offset;
    if (available < opener_bytes || input[offset] != '<' || input[offset + 1 + prefix_bytes] != 'S' ||
        (prefix_bytes != 0 && mpd_matching_prefix(input + offset + 1, name_prefix, (size_t)prefix_bytes) !=
         (size_t)prefix_bytes))
        return 0;
    if (prefix && prefix->previous_media)
        reuse_resident_media_prefix(cursor, input, offset, available, prefix);
    dash_projected_row_prefix scanned = {.literal = literal ? dash_replay_literal_pending : -1};
    int32_t after = scan_file_row(input, offset + available, offset, prefix_bytes, media, range, prefix, &scanned);
    if (prefix && after == dash_projected_row_invalid)
        return 0;
    if (after <= offset && available < left && offset != 0) {
        available = fill_input(cursor, source, input, capacity, end);
        if (available < 0)
            return available;
        if (available > left)
            available = left;
        offset = 0;
        after = scan_file_row(input, available, offset, prefix_bytes, media, range, prefix, &scanned);
    }
    if (literal && after > offset && scanned.literal >= 0)
        *literal = scanned.literal;
    return after > offset ? after - offset : after == dash_projected_row_incomplete ? after : 0;
}

int32_t dash_stream_list_row(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t input_capacity, int32_t run_end, const uint8_t *name_prefix, int32_t prefix_bytes,
    mpd_xml_token *media, mpd_xml_token *range, int32_t *literal)
{
    if (input_capacity < MPD_DASH_STREAM_MIN_INPUT)
        return MPD_DASH_CAPACITY;
    if (cursor->position < 0 || cursor->position > run_end || run_end > source->length)
        return MPD_DASH_INVALID;
    const int32_t skipped = skip_space(cursor, source, input, input_capacity, run_end);
    if (skipped < 0 || cursor->position == run_end)
        return skipped;
    const int32_t bytes = try_row(cursor, source, input, input_capacity, run_end, media, range,
        NULL, name_prefix, prefix_bytes, literal);
    if (bytes <= 0)
        return bytes == 0 ? MPD_DASH_COMPACT_UNSUPPORTED : bytes;
    cursor->position += bytes;
    return bytes;
}

int32_t dash_read_stream_list_row_at(const mpd_dash_source *source, int32_t offset,
    uint8_t *input, int32_t input_capacity, mpd_xml_token *media, mpd_xml_token *range)
{
    if ((uint32_t)offset >= (uint32_t)source->length || input_capacity <= 0)
        return MPD_DASH_INVALID;
    dash_stream_cursor cursor = {.position = offset};
    const int32_t read = fill_input(&cursor, source, input, input_capacity, source->length);
    if (read < 0)
        return read;
    return dash_scan_buffered_list_row(input, read, 0, NULL, 0, media, range) > 0 ? 0 : MPD_DASH_CAPACITY;
}

int32_t dash_stream_noted_list_row(dash_stream_cursor *cursor, const mpd_dash_source *source,
    uint8_t *input, int32_t input_capacity, int32_t run_end, const uint8_t *record, bool media_owned,
    mpd_xml_token *media, mpd_xml_token *range, int32_t *literal_prefix)
{
    int32_t fields[dash_replay_record_fields];
    for (size_t field = 0; field < sizeof fields / sizeof fields[0]; ++field) {
        const int32_t value = dash_replay_record_int32(record + field * dash_replay_field_bytes);
        if (value < 0)
            return 0;
        fields[field] = value;
    }
    const int32_t first = fields[0], end = fields[1];
    if (first < cursor->position || first >= end || end > run_end || run_end > source->length ||
        end - first > input_capacity || fields[2] <= first || fields[2] >= end ||
        fields[3] >= end - fields[2] || (fields[4] && (fields[4] <= first || fields[4] >= end)) ||
        (fields[4] ? fields[5] >= end - fields[4] : fields[5] != 0) || fields[6] > fields[3])
        return 0;

    if (media_owned) {
        int32_t range_at = 0;
        if (fields[5]) {
            cursor->position = fields[4];
            const int32_t available = available_input_until(cursor, source, input, input_capacity,
                fields[5], fields[4] + fields[5]);
            if (available < 0)
                return available;
            if (available < fields[5])
                return MPD_DASH_INVALID;
            range_at = fields[4] - cursor->buffer_offset;
        }
        *media = (mpd_xml_token){0};
        *range = (mpd_xml_token){.kind = fields[4] ? MPD_XML_ATTRIBUTE : 0, .offset = range_at, .length = fields[5]};
        *literal_prefix = -1;
        cursor->position = end;
        return end - first;
    }

    cursor->position = first;
    const int32_t size = available_input_until(cursor, source, input, input_capacity, end - first, run_end);
    if (size < 0)
        return size;
    if (size < end - first)
        return MPD_DASH_INVALID;
    const int32_t media_at = fields[2] - cursor->buffer_offset;
    const int32_t range_at = fields[4] ? fields[4] - cursor->buffer_offset : 0;
    *media = (mpd_xml_token){.kind = MPD_XML_ATTRIBUTE, .offset = media_at, .length = fields[3]};
    *range = (mpd_xml_token){.kind = fields[4] ? MPD_XML_ATTRIBUTE : 0, .offset = range_at, .length = fields[5]};
    *literal_prefix = fields[6];
    cursor->position = end;
    return end - first;
}

typedef struct {
    const mpd_dash_source *source;
    mpd_dash_stream_workspace *work;
    mpd_dash_grow_input_fn grow_input;
    void *grow_context;
    dash_stream_cursor cursor;
    int32_t written, run_count, timeline_runs;
    bool check_order, ordered;
#if defined(__clang__) && defined(__x86_64__)
    enum dash_x86_vector_level comment_vectors;
#endif
} projection;

static int32_t timeline_trailer_bytes(int32_t runs)
{
    return runs ? (int32_t)sizeof runs + runs * (int32_t)sizeof(dash_projected_timeline_run) : 0;
}

static int32_t append(projection *p, const uint8_t *text, int32_t length)
{
    if (length > p->work->xml_capacity - p->written - timeline_trailer_bytes(p->timeline_runs))
        return MPD_DASH_CAPACITY;
    __builtin_memcpy(p->work->xml + p->written, text, (size_t)length);
    p->written += length;
    return 0;
}

enum { element, cdata, instruction };

static const uint8_t *markup_boundary(const uint8_t *text, const uint8_t *end)
{
#if defined(__SSE2__)
    const __m128i gt = _mm_set1_epi8('>');
    const __m128i single = _mm_set1_epi8('\'');
    const __m128i double_quote = _mm_set1_epi8('"');
    while (end - text >= 16) {
        const __m128i block = _mm_loadu_si128((const __m128i_u *)text);
        const unsigned mask = (unsigned)_mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi8(block, gt),
            _mm_or_si128(_mm_cmpeq_epi8(block, single), _mm_cmpeq_epi8(block, double_quote))));
        if (mask)
            return text + __builtin_ctz(mask);
        text += 16;
    }
#endif
    while (text < end && *text != '>' && *text != '\'' && *text != '"')
        ++text;
    return text;
}

// Preserve markup verbatim so name resolution, entity rules and XML
// diagnostics stay in the document reader. Only locate the boundary here.
static int32_t copy_markup(projection *p, const uint8_t *text, int32_t available,
    int mode, int32_t prefix, bool *empty)
{
    uint8_t quote = 0, prior = 0, second = 0;
    const uint8_t *input = p->work->input;
    for (;;) {
        const int32_t start = prefix < available ? prefix : available;
        const uint8_t *begin = text + start, *end = text + available, *found = NULL;
        prefix -= start;
        if (mode == element) {
            for (const uint8_t *read = begin; read < end;) {
                if (quote) {
                    read = mpd_find_either_byte(read, end, quote, quote);
                    if (read == end)
                        break;
                    quote = 0;
                    ++read;
                } else {
                    read = markup_boundary(read, end);
                    if (read == end)
                        break;
                    if (*read == '>') {
                        found = read;
                        *empty = (read > begin ? read[-1] : prior) == '/';
                        break;
                    }
                    quote = *read++;
                }
            }
        } else {
            const uint8_t stop = mode == cdata ? ']' : '?';
            for (const uint8_t *read = begin; read < end; ++read) {
                read = mpd_find_either_byte(read, end, '>', '>');
                if (read == end)
                    break;
                if ((read > begin ? read[-1] : prior) == stop &&
                    (mode == instruction ||
                     (read - begin > 1 ? read[-2] : read > begin ? prior : second) == stop)) {
                    found = read;
                    break;
                }
            }
        }
        if (found) {
            const int32_t count = (int32_t)(found - text) + 1;
            p->cursor.position += count;
            return append(p, text, count);
        }
        if (end > begin) {
            second = end - begin > 1 ? end[-2] : prior;
            prior = end[-1];
        }
        const int32_t status = append(p, text, available);
        if (status < 0)
            return status;
        p->cursor.position += available;
        if (p->cursor.position == p->source->length)
            return MPD_DASH_INVALID;
        available = available_input(&p->cursor, p->source, p->work->input, p->work->input_capacity, 1);
        if (available < 0)
            return available;
        text = input + (p->cursor.position - p->cursor.buffer_offset);
    }
}

static const uint8_t *complete_utf8_prefix(const uint8_t *start, const uint8_t *end)
{
    const uint8_t *lead = end - 1;
    while (lead > start && end - lead < 4 && (*lead & 0xc0) == 0x80)
        --lead;
    const uint8_t first = *lead;
    if (first < 0xc2 || first > 0xf4)
        return end;
    const int32_t width = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
    return end - lead < width ? lead : end;
}

static int32_t validate_comment_bytes(const uint8_t *text, int32_t length)
{
    if (mpd_dash_validate_xml_chars(text, length))
        return 0;
    if (mpd_find_dash_xml_control_utf8(text, length) < length && mpd_validate_utf8(text, length) >= 0)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    return MPD_DASH_INVALID;
}

#if defined(__SSE2__)
static inline __m128i comment_exceptions(const uint8_t *text, __m128i minimum, __m128i hyphens)
{
    const __m128i block = _mm_loadu_si128((const __m128i_u *)text);
    return _mm_or_si128(_mm_cmplt_epi8(block, minimum), _mm_cmpeq_epi8(block, hyphens));
}
#endif

// A printable ASCII span without dashes needs neither delimiter search nor UTF-8 validation.
static const uint8_t *comment_literal_prefix(const uint8_t *text, const uint8_t *end)
{
#if defined(__SSE2__)
    const __m128i minimum = _mm_set1_epi8(32);
    const __m128i hyphens = _mm_set1_epi8('-');
    while (end - text >= 64) {
        const __m128i low = _mm_or_si128(comment_exceptions(text, minimum, hyphens),
            comment_exceptions(text + 16, minimum, hyphens));
        const __m128i high = _mm_or_si128(comment_exceptions(text + 32, minimum, hyphens),
            comment_exceptions(text + 48, minimum, hyphens));
        if (_mm_movemask_epi8(_mm_or_si128(low, high)))
            break;
        text += 64;
    }
    while (end - text >= 16) {
        const unsigned exceptions = (unsigned)_mm_movemask_epi8(comment_exceptions(text, minimum, hyphens));
        if (exceptions)
            return text + __builtin_ctz(exceptions);
        text += 16;
    }
#endif
    while (text < end && *text >= 32 && *text < 0x80 && *text != '-')
        ++text;
    return text;
}

#if defined(__clang__) && defined(__x86_64__)
[[gnu::target("avx2")]] static const uint8_t *comment_literal_prefix_avx2(const uint8_t *text, const uint8_t *end)
{
    const __m256i minimum = _mm256_set1_epi8(32);
    const __m256i hyphen = _mm256_set1_epi8('-');
    for (; end - text >= 64; text += 64) {
        const __m256i low = _mm256_loadu_si256((const __m256i_u *)text);
        const __m256i high = _mm256_loadu_si256((const __m256i_u *)(text + 32));
        const __m256i low_bad = _mm256_or_si256(_mm256_cmpgt_epi8(minimum, low), _mm256_cmpeq_epi8(low, hyphen));
        const __m256i high_bad = _mm256_or_si256(_mm256_cmpgt_epi8(minimum, high), _mm256_cmpeq_epi8(high, hyphen));
        if (_mm256_movemask_epi8(_mm256_or_si256(low_bad, high_bad))) {
            const unsigned first = (unsigned)_mm256_movemask_epi8(low_bad);
            return first ? text + __builtin_ctz(first) :
                text + 32 + __builtin_ctz((unsigned)_mm256_movemask_epi8(high_bad));
        }
    }
    return comment_literal_prefix(text, end);
}
#endif

// After a lone dash or XML whitespace, validate ASCII and locate a double dash together.
static const uint8_t *comment_literal_with_dashes(const uint8_t *text, const uint8_t *end)
{
#if defined(__SSE2__)
    const __m128i minimum = _mm_set1_epi8(32);
    const __m128i hyphens = _mm_set1_epi8('-');
    while (end - text >= 18) {
        const __m128i bytes = _mm_loadu_si128((const __m128i_u *)text);
        const unsigned dashes = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, hyphens));
        const unsigned pairs = dashes & ((dashes >> 1) | ((unsigned)(text[16] == '-') << 15));
        unsigned invalid = (unsigned)_mm_movemask_epi8(_mm_cmplt_epi8(bytes, minimum));
        if (invalid) {
            const __m128i whitespace = _mm_or_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(9)),
                _mm_or_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(10)), _mm_cmpeq_epi8(bytes, _mm_set1_epi8(13))));
            invalid &= ~(unsigned)_mm_movemask_epi8(whitespace);
        }
        const unsigned exceptions = pairs | invalid;
        if (exceptions)
            return text + __builtin_ctz(exceptions);
        text += 16;
    }
#endif
    while (text < end && ((*text >= 32 && *text < 0x80) || mpd_xml_space(*text)) &&
        (*text != '-' || (end - text >= 3 && text[1] != '-')))
        ++text;
    return text;
}

#if defined(__clang__) && defined(__x86_64__)
[[gnu::target("avx2")]] static const uint8_t *comment_literal_with_dashes_avx2(const uint8_t *text, const uint8_t *end)
{
    const __m256i minimum = _mm256_set1_epi8(32);
    const __m256i hyphens = _mm256_set1_epi8('-');
    while (end - text >= 34) {
        const __m256i bytes = _mm256_loadu_si256((const __m256i_u *)text);
        const unsigned dashes = (unsigned)_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, hyphens));
        const unsigned pairs = dashes & ((dashes >> 1) | ((unsigned)(text[32] == '-') << 31));
        unsigned invalid = (unsigned)_mm256_movemask_epi8(_mm256_cmpgt_epi8(minimum, bytes));
        if (invalid) {
            const __m256i whitespace = _mm256_or_si256(_mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(9)),
                _mm256_or_si256(_mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(10)),
                    _mm256_cmpeq_epi8(bytes, _mm256_set1_epi8(13))));
            invalid &= ~(unsigned)_mm256_movemask_epi8(whitespace);
        }
        const unsigned exceptions = pairs | invalid;
        if (exceptions)
            return text + __builtin_ctz(exceptions);
        text += 32;
    }
    return comment_literal_with_dashes(text, end);
}
#endif

static int32_t project_comment(projection *p)
{
    static const char empty_comment[] = "<!---->";
    uint8_t *input = p->work->input;
#if defined(__clang__) && defined(__x86_64__)
    enum dash_x86_vector_level vectors = p->comment_vectors;
#endif
    p->cursor.position += 4;
    while (p->cursor.position < p->source->length) {
        const int32_t available = available_input(&p->cursor, p->source, input, p->work->input_capacity, 4);
        if (available < 0)
            return available;
        const uint8_t *text = input + (p->cursor.position - p->cursor.buffer_offset);
        const uint8_t *end = text + available;
        const uint8_t *unchecked =
#if defined(__clang__) && defined(__x86_64__)
            vectors == dash_x86_vector_avx2 ? comment_literal_prefix_avx2(text, end) :
#endif
            comment_literal_prefix(text, end);
        if (unchecked != end && (mpd_xml_space(*unchecked) ||
            (end - unchecked >= 3 && *unchecked == '-' && unchecked[1] != '-')))
            unchecked =
#if defined(__clang__) && defined(__x86_64__)
                vectors == dash_x86_vector_avx2 ? comment_literal_with_dashes_avx2(unchecked + 1, end) :
#endif
                comment_literal_with_dashes(unchecked + 1, end);
        const bool at_eof = available == p->source->length - p->cursor.position;
        if (unchecked == end) {
            if (at_eof)
                return MPD_DASH_INVALID;
#if defined(__clang__) && defined(__x86_64__)
            // Detect once per projection, after observing a long literal block that needs another read.
            if (!vectors && available >= 1024) {
                vectors = dash_x86_vectors();
                p->comment_vectors = vectors;
            }
#endif
            p->cursor.position += available;
            continue;
        }
        const uint8_t *dash = *unchecked == '-' ? unchecked : mpd_find_either_byte(unchecked, end, '-', '-');
        while (end - dash >= 3) {
            if (dash[1] == '-') {
                if (dash[2] != '>')
                    return MPD_DASH_INVALID;
                if (dash != unchecked) {
                    const int32_t status = validate_comment_bytes(unchecked, (int32_t)(dash - unchecked));
                    if (status < 0)
                        return status;
                }
                p->cursor.position += (int32_t)(dash - text) + 3;
                return append(p, (const uint8_t *)empty_comment, sizeof empty_comment - 1);
            }
            dash = mpd_find_either_byte(dash + 2, end, '-', '-');
        }
        if (at_eof)
            return MPD_DASH_INVALID;

        // Retain a possible terminator or an incomplete UTF-8 scalar for
        // the next read. Earlier bytes can be validated and discarded.
        const uint8_t *complete = dash != end ? dash : complete_utf8_prefix(unchecked, end);
        if (complete != unchecked) {
            const int32_t status = validate_comment_bytes(unchecked, (int32_t)(complete - unchecked));
            if (status < 0)
                return status;
        }
        p->cursor.position += (int32_t)(complete - text);
    }
    return MPD_DASH_INVALID;
}

static uint8_t count_long_prefix(uint8_t keys[dash_list_anchor_count + 1][dash_list_anchor_key_bytes],
    uint8_t count, uint8_t *recent, const uint8_t *media)
{
    if (count && dash_list_anchor_key_equal(keys[*recent], media))
        return count;
    for (uint8_t i = 0; i < count; ++i) {
        if (i != *recent && dash_list_anchor_key_equal(keys[i], media)) {
            *recent = i;
            return count;
        }
    }
    if (count < dash_list_anchor_count + 1) {
        __builtin_memcpy(keys[count], media, dash_list_anchor_key_bytes);
        *recent = count;
    }
    return count + 1;
}

static int32_t grow_for_list_row(projection *p)
{
    const int32_t capacity = p->work->input_capacity;
    uint8_t *input = p->work->input;
    if (!p->grow_input || p->cursor.position != p->cursor.buffer_offset || p->cursor.buffered != capacity ||
        capacity >= p->source->length - p->cursor.position)
        return 0;
    if (capacity == MPD_DASH_STREAM_MAX_INPUT)
        return MPD_DASH_COMPACT_UNSUPPORTED;

    input = p->grow_input(p->grow_context, input, MPD_DASH_STREAM_MAX_INPUT);
    if (!input)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    p->work->input = input;
    p->work->input_capacity = MPD_DASH_STREAM_MAX_INPUT;
    return fill_input(&p->cursor, p->source, input, p->work->input_capacity, p->source->length);
}

static const uint8_t replay_hex_digits[] = "0123456789abcdef";

static void write_replay_record(uint8_t *record, const int32_t fields[dash_replay_record_fields])
{
    for (int32_t field = 0; field < dash_replay_record_fields; ++field) {
        const uint32_t value = (uint32_t)fields[field];
        for (int32_t shift = 28; shift >= 0; shift -= 4)
            *record++ = replay_hex_digits[(value >> shift) & 15u];
    }
}

typedef struct {
    int32_t component_length;
    bool dots, suffix;
} literal_path_state;

static bool check_literal_path_block(literal_path_state *state, const uint8_t *text, const uint8_t *end)
{
    if (state->suffix)
        return true;
    while (text < end) {
        const uint8_t *marker = text;
#if defined(__SSE2__)
        if (end - marker >= 64)
            marker = mpd_url_first_path_marker_block(marker, end);
#endif
        while (marker < end && *marker != '/' && *marker != ':' && *marker != '%' && *marker != '?' && *marker != '#')
            ++marker;
        const ptrdiff_t length = marker - text;
        if (length > 2 || state->component_length + length > 2) {
            state->component_length = 3;
            state->dots = false;
        } else {
            for (; text < marker; ++text)
                state->dots &= *text == '.';
            state->component_length += (int32_t)length;
        }
        if (marker == end)
            return true;
        if (*marker == ':' || *marker == '%' || (state->component_length && state->dots))
            return false;
        if (*marker == '?' || *marker == '#') {
            state->suffix = true;
            return true;
        }
        *state = (literal_path_state){.dots = true};
        text = marker + 1;
    }
    return true;
}

static uint64_t list_tail_key(const uint8_t *tail, int32_t length)
{
    uint64_t words[2];
    __builtin_memcpy(words, tail, sizeof words);
    return words[0] ^ __builtin_rotateleft64(words[1], 13) ^ (uint32_t)length;
}

// Relative filenames made of preserved URL bytes keep their leading number
// after resolution. A strictly increasing number proves distinct URLs.
bool dash_stream_list_number(const uint8_t *text, int32_t length, uint64_t *number)
{
    if (length <= 0)
        return false;
    const uint8_t *end = text + length;
    mpd_trim_utf8(&text, &end);
    if (text == end || (end - text >= 2 && text[0] == '/' && text[1] == '/') ||
        mpd_url_has_scheme((mpd_url_span){text, (size_t)(end - text)}))
        return false;
    const uint8_t *name = text;
    const uint8_t *limit = name;
    for (; limit < end && *limit != '?' && *limit != '#'; ++limit) {
        const uint8_t c = *limit;
        if (c == '&' || c == '\\' || c <= 32)
            return false;
        if (c == '/')
            name = limit + 1;
    }
    if (name == limit || (unsigned)(*name - '0') > 9)
        return false;
    uint64_t value = 0;
    do {
        if (ckd_mul(&value, value, UINT64_C(10)) || ckd_add(&value, value, (unsigned)(*name - '0')))
            return false;
        ++name;
    } while (name < limit && (unsigned)(*name - '0') <= 9);
    for (; name < limit; ++name) {
        const unsigned c = *name;
        const unsigned lowercase = c | 32u;
        if (c != '.' && c != '-' && c != '_' &&
            (c < '0' || c > '9') && (lowercase < 'a' || lowercase > 'z'))
            return false;
    }
    *number = value;
    return true;
}

static bool record_distinct_tail(uint64_t *keys, int32_t count, uint64_t key)
{
    for (int32_t i = 0; i < count; ++i)
        if (keys[i] == key)
            return false;
    keys[count] = key;
    return true;
}

static void retain_literal_path_tail(uint8_t tail[16], const uint8_t *text, const uint8_t *end)
{
    const ptrdiff_t length = end - text;
    if (length >= 16) {
        __builtin_memcpy(tail, end - 16, 16);
    } else if (length > 0) {
        const int32_t bytes = (int32_t)length;
        for (int32_t i = 0; i < 16 - bytes; ++i)
            tail[i] = tail[i + bytes];
        __builtin_memcpy(tail + 16 - bytes, text, (size_t)bytes);
    }
}

// The initial window ends inside an ASCII media attribute. Retain the XML
// framing and validate its tail with the same lexer used for resident rows.
static int32_t project_literal_path_row(projection *p, const dash_projected_row_prefix *prefix,
    int32_t fields[dash_replay_record_fields], uint64_t *key)
{
    enum { value_start = sizeof "<SegmentURL media=\"" - 1 };
    dash_stream_cursor cursor = p->cursor;
    const int32_t start = cursor.position;
    const int32_t end = p->source->length;
    uint8_t *const input = p->work->input;
    const int32_t capacity = p->work->input_capacity;
    if (cursor.buffer_offset != start || cursor.buffered <= value_start || prefix->media != cursor.buffered ||
        !matching_at(input, cursor.buffered, "<SegmentURL media=", value_start - 1))
        return 0;
    const uint8_t quote = input[value_start - 1], first = input[value_start];
    if ((quote != '\'' && quote != '"') || first == '/' || first == '?' || first == '#' || first <= ' ')
        return 0;
    uint8_t markup[256];
    __builtin_memcpy(markup, input, value_start);
    markup[value_start] = 'a';
    literal_path_state path = {.dots = true};
    if (!check_literal_path_block(&path, input + value_start, input + cursor.buffered))
        return 0;
    uint8_t tail[16];
    if (key)
        __builtin_memcpy(tail, input + cursor.buffered - sizeof tail, sizeof tail);
    uint8_t last = input[cursor.buffered - 1];
    cursor.position += cursor.buffered;
    while (cursor.position < end) {
        const int32_t count = fill_input(&cursor, p->source, input, capacity, end);
        if (count < 0)
            return count;
        // The probe replaces the shared cache even when its row is rejected.
        p->cursor.buffered = 0;
        const uint8_t *close = dash_scan_ascii_attribute_prefix(input, input + count, quote);
        if (!check_literal_path_block(&path, input, close))
            return 0;
        if (key)
            retain_literal_path_tail(tail, input, close);
        if (close != input)
            last = close[-1];
        cursor.position += (int32_t)(close - input);
        if (close == input + count)
            continue;
        if (*close != quote || last <= ' ' || (path.component_length && path.dots))
            return 0;

        const int32_t closing = cursor.position;
        const int32_t tail_start = value_start + 1;
        const int32_t room = sizeof markup - tail_start;
        const int32_t available = available_input(&cursor, p->source, input, capacity, room);
        if (available < 0)
            return available;
        const int32_t copied = available < room ? available : room;
        __builtin_memcpy(markup + tail_start, input + (closing - cursor.buffer_offset), (size_t)copied);
        mpd_xml_token media, range;
        dash_projected_row_prefix scanned = {0};
        const int32_t after = dash_scan_projected_list_row(markup, tail_start + copied, 0, &media, &range, &scanned);
        if (after <= tail_start || media.offset != value_start || media.length != 1)
            return 0;
        cursor.position += after - tail_start;
        p->cursor = cursor;
        fields[0] = start;
        fields[1] = cursor.position;
        fields[2] = start + value_start;
        fields[3] = closing - fields[2];
        fields[4] = range.kind == MPD_XML_ATTRIBUTE ? closing + (range.offset - tail_start) : 0;
        fields[5] = range.kind == MPD_XML_ATTRIBUTE ? range.length : 0;
        fields[6] = fields[3];
        if (key)
            *key = list_tail_key(tail, fields[3]);
        return 1;
    }
    return 0;
}

static int32_t project_run(projection *p, const uint8_t *name_prefix, int32_t prefix_bytes)
{
    static const char placeholder[] = "<SegmentURL/>";
    static const char note_prefix[] = "<SegmentURL " DASH_REPLAY_ATTRIBUTE "=\"";
    static const char note_suffix[] = "\"/>";
    enum { wide_value = MPD_DASH_STREAM_INITIAL_INPUT, max_notes = 128, certificate_max = 4096 };
    const int32_t start = p->cursor.position;
    const int32_t end = p->source->length;
    uint8_t *input = p->work->input;
    int32_t capacity = p->work->input_capacity;
    mpd_dash_stream_list_run value = {.xml_offset = p->written, .source_first = start};
    uint8_t long_keys[dash_list_anchor_count + 1][dash_list_anchor_key_bytes];
    uint8_t recent_prefix = 0;
    dash_projected_row_prefix prefix = {0};
    const int32_t note_space = p->work->xml_capacity - p->written - timeline_trailer_bytes(p->timeline_runs) -
        ((int32_t)sizeof note_prefix + (int32_t)sizeof note_suffix - 1);
    bool note_rows = prefix_bytes == 0 && note_space >= dash_replay_record_bytes;
    bool relative_paths = note_rows && !p->grow_input;
    bool split_row = false;
    bool ordered = p->check_order && p->run_count == 0;
    uint64_t previous_number = 0;
    bool distinct_tails = true;
    bool common_media_prefix = note_rows;
    // Keep an exact first suffix beyond all possible notes, outside the resulting XML.
    const int32_t proof_space = note_space - max_notes * dash_replay_record_bytes;
    uint8_t *const proof = proof_space >= 0 ?
        p->work->xml + p->written + sizeof note_prefix + max_notes * dash_replay_record_bytes : NULL;
    bool equal_media = proof != NULL;
    int32_t proof_length = 0;
    uint64_t tail_keys[max_notes];
    for (;;) {
        mpd_xml_token media, range;
        const int32_t bytes = try_row(&p->cursor, p->source, input, capacity, end, &media, &range,
            &prefix, name_prefix, prefix_bytes, NULL);
        if (bytes == dash_projected_row_incomplete) {
            if (relative_paths && value.rows < max_notes && value.rows < note_space / dash_replay_record_bytes) {
                int32_t fields[dash_replay_record_fields];
                uint64_t key = 0;
                const int32_t status = project_literal_path_row(p, &prefix, fields, distinct_tails ? &key : NULL);
                if (status < 0)
                    return status;
                if (status > 0) {
                    split_row = true;
                    ordered = false;
                    common_media_prefix = equal_media = false;
                    if (distinct_tails)
                        distinct_tails = record_distinct_tail(tail_keys, value.rows, key);
                    write_replay_record(p->work->xml + p->written + sizeof note_prefix +
                        value.rows * dash_replay_record_bytes, fields);
                    ++value.rows;
                    value.source_last = fields[1];
                    value.has_range |= fields[4] != 0;
                    const int32_t longest = fields[3] > fields[5] ? fields[3] : fields[5];
                    if (longest > value.longest_value_bytes)
                        value.longest_value_bytes = longest > (int32_t)UINT16_MAX ? UINT16_MAX : (uint16_t)longest;
                    value.long_prefixes = dash_list_anchor_count + 2;
                    prefix = (dash_projected_row_prefix){0};
                    const int32_t skipped = skip_space(&p->cursor, p->source, input, capacity, end);
                    if (skipped < 0)
                        return skipped;
                    continue;
                }
            }
            const int32_t available = grow_for_list_row(p);
            if (available < 0)
                return available;
            if (available == 0)
                break;
            input = p->work->input;
            capacity = p->work->input_capacity;
            continue;
        }
        if (bytes < 0)
            return bytes;
        if (bytes == 0)
            break;

        const int32_t row_start = p->cursor.position;
        if (ordered) {
            uint64_t number;
            ordered = media.length < dash_list_anchor_threshold &&
                dash_stream_list_number(input + media.offset, media.length, &number) &&
                (value.rows == 0 || number > previous_number);
            if (ordered)
                previous_number = number;
        }
        p->cursor.position += bytes;
        value.source_last = p->cursor.position;
        const bool ranged = range.kind == MPD_XML_ATTRIBUTE;
        int32_t previous_media = 0;
        if (note_rows) {
            const int32_t media_at = p->cursor.buffer_offset + media.offset;
            const int32_t literal = prefix.media - (media_at - row_start);
            note_rows = media.length >= wide_value && literal >= 0 && literal <= media.length &&
                value.rows < max_notes && value.rows < note_space / dash_replay_record_bytes;
            if (note_rows) {
                if (relative_paths) {
                    const uint8_t *text = input + media.offset;
                    relative_paths = literal == media.length && media.length != 0 && text[0] > ' ' &&
                        text[media.length - 1] > ' ' && mpd_url_relative_path_unchanged((mpd_url_span){text, (size_t)media.length});
                }
                common_media_prefix = common_media_prefix && (value.rows == 0 || prefix.common_media_prefix) &&
                    literal >= dash_replay_common_prefix_bytes && media.offset > 0 && input[media.offset - 1] == '"';
                if (common_media_prefix)
                    previous_media = media_at;
                if (equal_media) {
                    const int32_t suffix_length = media.length - dash_replay_common_prefix_bytes;
                    if (!common_media_prefix || suffix_length > certificate_max || suffix_length > proof_space) {
                        equal_media = false;
                    } else {
                        const uint8_t *suffix = input + media.offset + dash_replay_common_prefix_bytes;
                        if (value.rows == 0) {
                            proof_length = suffix_length;
                            if (proof_length)
                                __builtin_memcpy(proof, suffix, (size_t)proof_length);
                        } else {
                            equal_media = suffix_length == proof_length &&
                                mpd_matching_prefix(proof, suffix, (size_t)proof_length) == (size_t)proof_length;
                        }
                    }
                }
                const int32_t fields[dash_replay_record_fields] = {row_start, value.source_last, media_at, media.length,
                    ranged ? p->cursor.buffer_offset + range.offset : 0, ranged ? range.length : 0, literal};
                write_replay_record(p->work->xml + p->written + sizeof note_prefix +
                    value.rows * dash_replay_record_bytes, fields);
                if (distinct_tails) {
                    const uint64_t key = list_tail_key(input + media.offset + media.length - 16, media.length);
                    distinct_tails = record_distinct_tail(tail_keys, value.rows, key);
                }
            }
        }
        prefix = (dash_projected_row_prefix){.previous_media = previous_media};
        ++value.rows;
        value.has_range |= ranged;
        const int32_t longest = ranged && range.length > media.length ? range.length : media.length;
        if (longest > value.longest_value_bytes)
            value.longest_value_bytes = longest > (int32_t)UINT16_MAX ? UINT16_MAX : (uint16_t)longest;
        if (media.length >= dash_list_anchor_threshold && value.long_prefixes <= dash_list_anchor_count + 1)
            value.long_prefixes = count_long_prefix(long_keys, value.long_prefixes, &recent_prefix, input + media.offset);
        const int32_t skipped = skip_space(&p->cursor, p->source, input, capacity, end);
        if (skipped < 0)
            return skipped;
    }
    if (value.rows == 0)
        return 0;
    if (split_row && (!note_rows || !relative_paths))
        return MPD_DASH_COMPACT_UNSUPPORTED;
    if (p->run_count == p->work->run_capacity)
        return MPD_DASH_CAPACITY;
    p->ordered = ordered;
    if (note_rows) {
        __builtin_memcpy(p->work->xml + p->written, note_prefix, sizeof note_prefix - 1);
        const unsigned flags = (distinct_tails ? dash_replay_distinct_tails : 0u) |
            (common_media_prefix && value.rows > 1 ? dash_replay_common_media_prefix : 0u) |
            (equal_media && value.rows > 1 ? dash_replay_equal_media : 0u) |
            (relative_paths ? dash_replay_relative_paths : 0u);
        p->work->xml[p->written + sizeof note_prefix - 1] = replay_hex_digits[flags];
        p->written += (int32_t)sizeof note_prefix + value.rows * dash_replay_record_bytes;
        __builtin_memcpy(p->work->xml + p->written, note_suffix, sizeof note_suffix - 1);
        p->written += (int32_t)sizeof note_suffix - 1;
        p->work->runs[p->run_count++] = value;
        return 1;
    }
    int32_t status;
    if (prefix_bytes == 0) {
        status = append(p, (const uint8_t *)placeholder, sizeof placeholder - 1);
    } else {
        status = append(p, (const uint8_t *)placeholder, 1);
        if (status >= 0)
            status = append(p, name_prefix, prefix_bytes);
        if (status >= 0)
            status = append(p, (const uint8_t *)placeholder + 1, sizeof placeholder - 2);
    }
    if (status < 0)
        return status;
    p->work->runs[p->run_count++] = value;
    return 1;
}

static int32_t emit_timeline_run(projection *p, const uint8_t *row, int32_t bytes, int32_t count)
{
    const int32_t offset = p->written;
    if (count > 1 || count < -1) {
        if (p->work->xml_capacity - p->written - bytes < (int32_t)sizeof(int32_t) ||
            p->timeline_runs >= (p->work->xml_capacity - p->written - bytes - (int32_t)sizeof(int32_t)) /
                (int32_t)sizeof(dash_projected_timeline_run))
            return MPD_DASH_CAPACITY;
        const dash_projected_timeline_run run = {offset, count};
        const int32_t record = p->work->xml_capacity - (++p->timeline_runs * (int32_t)sizeof run);
        __builtin_memcpy(p->work->xml + record, &run, sizeof run);
    }
    const int32_t status = append(p, row, bytes);
    return status < 0 ? status : 1;
}

static inline const uint8_t *explicit_timeline_time(const uint8_t *text, const uint8_t *end, int64_t *time)
{
    const ptrdiff_t available = end - text;
    if (available < 7 || !matching_at(text, (int32_t)available, "<S t=", 5) ||
        (text[5] != '"' && text[5] != '\'') || text[6] == '0')
        return NULL;
    const uint8_t *digits = text + 6;
    const uint8_t *tail = mpd_read_short_decimal_prefix(digits, end - digits > 18 ? digits + 18 : end, time);
    return tail != digits && tail != end && *tail == text[5] ? tail : NULL;
}

enum { timeline_namespace_depth = 8 };

typedef struct {
    int32_t begin, end;
} markup_span;

typedef struct {
    int32_t blocked_at;
    bool singleton;
} explicit_timeline_probe;

[[gnu::noinline]] static bool explicit_timeline_namespace(const uint8_t *xml, const markup_span *ancestors,
    int32_t depth)
{
    static const uint8_t dash_namespace[] = "urn:mpeg:dash:schema:mpd:2011";
    if (depth > timeline_namespace_depth)
        return false;
    const markup_span root = ancestors[0];
    const uint8_t *open = xml + root.begin;
    const uint8_t *end = xml + root.end;
    if (!matching_at(open, (int32_t)(end - open), "<MPD", 4) || end - open <= 4 ||
        (!mpd_xml_space(open[4]) && open[4] != '>'))
        return false;
    open += 4;
    while (open != end && mpd_xml_space(*open))
        ++open;
    if (end - open >= 7 + (int32_t)sizeof dash_namespace &&
        matching_at(open, (int32_t)(end - open), "xmlns=", 6) &&
        (open[6] == '\'' || open[6] == '"') &&
        mpd_bytes_equal(open + 7, dash_namespace, sizeof dash_namespace - 1) &&
        open[6 + sizeof dash_namespace] == open[6])
        open += 7 + sizeof dash_namespace;

    // The resolver supplies DASH for an unqualified MPD. Keep default namespace
    // overrides on the ordinary path, including any later root declaration.
    for (int32_t i = 0; i < depth; ++i) {
        const uint8_t *position = i == 0 ? open : xml + ancestors[i].begin;
        end = xml + ancestors[i].end;
        while (position != end) {
            position = mpd_find_either_byte(position, end, 'x', 'x');
            if (position == end)
                break;
            if (end - position > 5 && matching_at(position, (int32_t)(end - position), "xmlns", 5) &&
                (position[5] == '=' || mpd_xml_space(position[5])))
                return false;
            ++position;
        }
    }
    return true;
}

[[gnu::noinline]] static int32_t project_explicit_timeline_run(projection *p, const uint8_t *text, int32_t available,
    explicit_timeline_probe *probe)
{
    enum { max_row_bytes = 6 + 18 + 5 + 18 + 3 };
    const uint8_t *block = text;
    const uint8_t *end = text + available;
    int64_t time;
    const uint8_t *suffix = explicit_timeline_time(text, end, &time);
    if (!suffix || end - suffix < 9 || !matching_at(suffix + 1, (int32_t)(end - suffix - 1), " d=", 3) ||
        (suffix[4] != '"' && suffix[4] != '\''))
        return 0;
    const uint8_t *digits = suffix + 5;
    int64_t duration;
    const uint8_t *tail = mpd_read_short_decimal_prefix(digits, end - digits > 18 ? digits + 18 : end, &duration);
    if (duration <= 0 || end - tail < 3 || *tail != suffix[4] || tail[1] != '/' || tail[2] != '>')
        return 0;

    const uint8_t *first_end = tail + 3;
    const int32_t first_bytes = (int32_t)(first_end - text);
    const size_t suffix_bytes = (size_t)(first_end - suffix);
    uint8_t first_row[max_row_bytes];
    bool saved = false;
    const uint8_t *next = first_end;
    int32_t count = 1;
    // Both numeric fields have at most 18 digits. Their sum fits in int64_t.
    while (count < (INT32_MAX >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT)) {
        const uint8_t *row = next;
        while (row != end && mpd_xml_space(*row))
            ++row;
        int64_t following;
        const uint8_t *row_suffix = explicit_timeline_time(row, end, &following);
        if (row_suffix && following == time + duration && (size_t)(end - row_suffix) >= suffix_bytes &&
            mpd_bytes_equal(row_suffix, suffix, suffix_bytes)) {
            next = row_suffix + suffix_bytes;
            time = following;
            ++count;
            continue;
        }
        const int32_t left = (int32_t)(end - row);
        if (count == 1 || left >= max_row_bytes || end - block == p->source->length - p->cursor.position ||
            (left >= 5 && !matching_at(row, left, "<S t=", 5)))
            break;
        // A certified run can continue through the refill. Keep its first
        // row and its suffix while the input window moves.
        if (!saved) {
            __builtin_memcpy(first_row, text, (size_t)first_bytes);
            suffix = first_row + (suffix - text);
            saved = true;
        }
        p->cursor.position += (int32_t)(row - block);
        uint8_t *const input = p->work->input;
        const int32_t capacity = p->work->input_capacity;
        const int32_t skipped = skip_space(&p->cursor, p->source, input, capacity, p->source->length);
        if (skipped < 0)
            return skipped;
        available = available_input(&p->cursor, p->source, input, capacity, max_row_bytes);
        if (available < 0)
            return available;
        block = input + (p->cursor.position - p->cursor.buffer_offset);
        next = block;
        end = block + available;
    }
    // Two singletons defer the next probe to the next input block.
    if (count == 1 && probe->singleton) {
        probe->blocked_at = p->cursor.buffer_offset;
        probe->singleton = false;
    } else {
        probe->singleton = count == 1;
    }
    p->cursor.position += (int32_t)(next - block);
    return emit_timeline_run(p, saved ? first_row : text, first_bytes, -count);
}

#if defined(__SSE2__)
enum { timeline_repeat_row_bytes = 13, timeline_repeat_rows = 4,
       timeline_repeat_group_bytes = timeline_repeat_rows * timeline_repeat_row_bytes };

[[gnu::noinline]] static void scan_contiguous_timeline_groups(const __m128i pattern[4], const uint8_t *end,
    const uint8_t **position, int32_t *count, int32_t max_count)
{
    const uint8_t *next = *position;
    const int32_t size_limit = (int32_t)(end - next) / timeline_repeat_group_bytes;
    const int32_t rows_limit = (max_count - *count) / timeline_repeat_rows;
    const int32_t limit = size_limit < rows_limit ? size_limit : rows_limit;
    int32_t groups = 0;
    for (; groups < limit; ++groups) {
        const __m128i a = _mm_cmpeq_epi8(pattern[0], _mm_loadu_si128((const __m128i_u *)next));
        const __m128i b = _mm_cmpeq_epi8(pattern[1], _mm_loadu_si128((const __m128i_u *)(next + 16)));
        const __m128i c = _mm_cmpeq_epi8(pattern[2], _mm_loadu_si128((const __m128i_u *)(next + 32)));
        const __m128i d = _mm_cmpeq_epi8(pattern[3],
            _mm_loadu_si128((const __m128i_u *)(next + timeline_repeat_group_bytes - 16)));
        if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(a, b), _mm_and_si128(c, d))) != 0xffff)
            break;
        next += timeline_repeat_group_bytes;
    }
    *position = next;
    *count += groups * timeline_repeat_rows;
}
#endif

// Exact duplicated, duration-only S rows can share one copy of their bytes.
// The count is carried separately from r so planner limits and overflow order
// still see the same declarations, including before and after the window.
static inline bool scan_timeline_repetitions(const uint8_t *row, int32_t bytes, const uint8_t *end,
    const uint8_t **position, int32_t *count, int32_t max_count)
{
    const uint8_t *next = *position;
    bool differs = false;
    while (*count < max_count) {
        while (next < end && mpd_xml_space(*next))
            ++next;
        if (end - next < bytes)
            break;
        if (!mpd_bytes_equal(next, row, (size_t)bytes)) {
            differs = true;
            break;
        }
        next += bytes;
        ++*count;
    }
    *position = next;
    return differs;
}

enum { timeline_repeat_max_row_bytes = 29, timeline_repeat_max_prefix_bytes = 64 };

static int32_t project_timeline_run(projection *p, const uint8_t *text, int32_t available,
    const uint8_t *name_prefix, int32_t prefix_bytes)
{
    if (prefix_bytes > timeline_repeat_max_prefix_bytes)
        return 0;
    const int32_t max_row_bytes = timeline_repeat_max_row_bytes + prefix_bytes;
    const mpd_dash_source *source = p->source;
    uint8_t *input = p->work->input;
    const int32_t capacity = p->work->input_capacity;
    if (available < max_row_bytes && available != source->length - p->cursor.position) {
        available = fill_input(&p->cursor, source, input, capacity, source->length);
        if (available < 0)
            return available;
        text = input;
    }
    if (available < 10 + prefix_bytes ||
        (prefix_bytes != 0 && mpd_matching_prefix(text + 1, name_prefix, (size_t)prefix_bytes) != (size_t)prefix_bytes) ||
        !matching_at(text + 1 + prefix_bytes, available - 1 - prefix_bytes, "S d=", 4))
        return 0;
    const int32_t quote = 5 + prefix_bytes;
    if (text[quote] != '\'' && text[quote] != '"')
        return 0;
    const int32_t limit = available < max_row_bytes ? available : max_row_bytes;
    int32_t close = quote + 1;
    while (close < limit && (unsigned)(text[close] - '0') <= 9)
        ++close;
    if (close == quote + 1 || close > quote + 19 || limit - close < 3 || text[close] != text[quote] ||
        text[close + 1] != '/' || text[close + 2] != '>')
        return 0;

    const int32_t bytes = close + 3;
    int32_t count = 1;
    const int32_t max_count = INT32_MAX >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT;
    const uint8_t *next = text + bytes;
#if defined(__SSE2__)
    __m128i pattern[4];
    bool compare_groups = prefix_bytes == 0 && bytes == timeline_repeat_row_bytes &&
        available - bytes >= timeline_repeat_group_bytes;
    if (compare_groups) {
        compare_groups = mpd_bytes_equal(next, text, timeline_repeat_row_bytes);
        // A nonspace mismatch ends the run. Only whitespace needs the scalar skip.
        if (!compare_groups && !mpd_xml_space(*next)) {
            p->cursor.position += bytes;
            return emit_timeline_run(p, text, bytes, 1);
        }
    }
    if (compare_groups) {
        next += bytes;
        ++count;
        uint8_t group[timeline_repeat_group_bytes];
        for (size_t i = 0; i < sizeof group; i += timeline_repeat_row_bytes)
            __builtin_memcpy_inline(group + i, text, timeline_repeat_row_bytes);
        pattern[0] = _mm_loadu_si128((const __m128i_u *)group);
        pattern[1] = _mm_loadu_si128((const __m128i_u *)(group + 16));
        pattern[2] = _mm_loadu_si128((const __m128i_u *)(group + 32));
        // The last vector ends at the group boundary.
        pattern[3] = _mm_loadu_si128((const __m128i_u *)(group + timeline_repeat_group_bytes - 16));
        scan_contiguous_timeline_groups(pattern, text + available, &next, &count, max_count);
    }
#endif
    const bool differs = scan_timeline_repetitions(text, bytes, text + available, &next, &count, max_count);
    p->cursor.position += (int32_t)(next - text);
    if (differs || count == max_count || p->cursor.position == source->length)
        return emit_timeline_run(p, text, bytes, count);

    // The following refill can move the input block. Copy the reference row only here.
    uint8_t row[timeline_repeat_max_row_bytes + timeline_repeat_max_prefix_bytes];
    __builtin_memcpy(row, text, (size_t)bytes);
    while (count < max_count) {
        const int32_t status = skip_space(&p->cursor, source, input, capacity, source->length);
        if (status < 0)
            return status;
        if (source->length - p->cursor.position < bytes)
            break;
        available = available_input(&p->cursor, source, input, capacity, bytes);
        if (available < 0)
            return available;
        const uint8_t *candidate = input + (p->cursor.position - p->cursor.buffer_offset);
        next = candidate;
#if defined(__SSE2__)
        if (compare_groups)
            scan_contiguous_timeline_groups(pattern, candidate + available, &next, &count, max_count);
#endif
        const bool changed = scan_timeline_repetitions(row, bytes, candidate + available, &next, &count, max_count);
        p->cursor.position += (int32_t)(next - candidate);
        if (changed)
            break;
    }

    return emit_timeline_run(p, row, bytes, count);
}

enum { minimum_cycle_bytes = 8192, max_cycle_bytes = dash_cycle_max_period * dash_cycle_row_bytes };

[[gnu::noinline]] static int32_t project_duration_cycle(projection *p, const uint8_t *text, int32_t available)
{
    for (int32_t period = 2; period <= dash_cycle_max_period; ++period) {
        const int32_t bytes = period * dash_cycle_row_bytes;
        if (!mpd_bytes_equal(text, text + bytes, (size_t)bytes))
            continue;
        for (int32_t i = 0; i < period; ++i) {
            const uint8_t *start = text + i * dash_cycle_row_bytes;
            const uint8_t *next = i + 1 == period ? text : start + dash_cycle_row_bytes;
            int64_t duration;
            if (mpd_bytes_equal(start, next, dash_cycle_row_bytes) ||
                !matching_at(start, dash_cycle_row_bytes, "<S d=", 5) ||
                (start[5] != '\'' && start[5] != '"') || start[10] != start[5] || start[11] != '/' || start[12] != '>' ||
                !mpd_read_short_decimal(start + 6, start + 10, &duration) || duration <= 0)
                return 0;
        }
        const uint8_t *block = text, *end = text + available;
        const uint8_t *pattern = text;
        uint8_t saved[max_cycle_bytes];
        const int32_t start = p->cursor.position;
        const int32_t max_cycles = (INT32_MAX >> MPD_XML_DASH_TIMELINE_REPEAT_SHIFT) / period;
        int32_t cycles = 2;
        const uint8_t *next = block + bytes * cycles;
        for (;;) {
            while (cycles < max_cycles && end - next >= bytes && mpd_bytes_equal(next, pattern, (size_t)bytes)) {
                next += bytes;
                ++cycles;
            }
            if (cycles == max_cycles || end - next >= bytes || end - block == p->source->length - p->cursor.position)
                break;
            if (pattern == text) {
                __builtin_memcpy(saved, pattern, (size_t)bytes);
                pattern = saved;
            }
            p->cursor.position += (int32_t)(next - block);
            uint8_t *const input = p->work->input;
            available = available_input(&p->cursor, p->source, input, p->work->input_capacity, bytes);
            if (available < 0)
                return available;
            block = input + (p->cursor.position - p->cursor.buffer_offset);
            end = block + available;
            next = block;
        }
        // This span would already be a sparse token, so sequence visitors
        // which need individual attributes keep the same eligibility.
        if ((int64_t)cycles * bytes < minimum_cycle_bytes) {
            if (p->cursor.position != start) {
                p->cursor.position = start;
                const int32_t restored = available_input(&p->cursor, p->source, p->work->input,
                    p->work->input_capacity, dash_cycle_row_bytes);
                if (restored < 0)
                    return restored;
            }
            return 0;
        }
        uint8_t marker[sizeof "<S q=\"0000000000000000\"/>" - 1];
        __builtin_memcpy_inline(marker, "<S q=\"", 6);
        for (int32_t i = 0; i < period; ++i)
            __builtin_memcpy_inline(marker + 6 + i * 4, pattern + i * dash_cycle_row_bytes + 6, 4);
        __builtin_memcpy_inline(marker + 6 + period * 4, "\"/>", 3);
        p->cursor.position += (int32_t)(next - block);
        return emit_timeline_run(p, marker, 9 + period * 4, dash_cycle_record_base + period * cycles);
    }
    return 0;
}

static int32_t projected_result(const projection *p, dash_stream_cursor *retained, int32_t status)
{
    if (retained)
        *retained = p->cursor;
    return status;
}

static int32_t project_source_timeline(projection *p, int32_t xml_offset)
{
    const int32_t start = p->cursor.position;
    dash_source_timing_reader reader = {.source = p->source, .input = p->work->input,
        .capacity = p->work->input_capacity, .end = p->source->length, .cursor = p->cursor};
    mpd_dash_timeline_run row;
    int32_t status;
    while ((status = dash_stream_timing_row(&reader, &row)) > 0)
        ++reader.rows;
    if (status < 0)
        return status;

    static const char closing[] = "</SegmentTimeline";
    const int32_t available = available_input(&reader.cursor, p->source, reader.input, reader.capacity, sizeof closing);
    if (available < 0)
        return available;
    const uint8_t *text = reader.input + (reader.cursor.position - reader.cursor.buffer_offset);
    p->cursor = reader.cursor;
    if (!reader.rows || available < (int32_t)sizeof closing ||
        !matching_at(text, available, closing, sizeof closing - 1) ||
        (text[sizeof closing - 1] != '>' && !mpd_xml_space(text[sizeof closing - 1]))) {
        // The ordinary XML path still owns mixed or qualified timelines.
        p->cursor.position = start;
        return 0;
    }
    if (p->run_count == p->work->run_capacity)
        return MPD_DASH_CAPACITY;
    p->work->runs[p->run_count++] = (mpd_dash_stream_list_run){.xml_offset = xml_offset, .source_first = start,
        .source_last = p->cursor.position, .rows = reader.rows, .long_prefixes = dash_source_timeline_span};
    return 1;
}

int32_t dash_project_stream(const mpd_dash_source *source, mpd_dash_stream_workspace *workspace,
    mpd_dash_grow_input_fn grow_input, void *grow_context, int32_t *run_count, bool *has_timeline,
    bool *has_repeated_timeline, bool *ordered_run, dash_stream_cursor *retained, bool source_timelines)
{
    if (!source || !source->read_at || source->length <= 0 || !workspace || !run_count ||
        !workspace->input || !workspace->xml || workspace->xml_capacity <= 0 ||
        workspace->run_capacity < 0 || (workspace->run_capacity != 0 && !workspace->runs))
        return MPD_DASH_INVALID;
    if (workspace->input_capacity < MPD_DASH_STREAM_MIN_INPUT)
        return MPD_DASH_CAPACITY;

    projection p = {.source = source, .work = workspace, .grow_input = grow_input, .grow_context = grow_context,
        .check_order = ordered_run != NULL};
    int32_t depth = 0, list_depth = 0, timeline_depth = 0;
    const uint8_t *list_prefix = NULL, *timeline_prefix = NULL;
    int32_t list_prefix_bytes = 0, timeline_prefix_bytes = 0;
    markup_span ancestors[timeline_namespace_depth];
    bool explicit_namespace_checked = false, explicit_namespace = false;
    explicit_timeline_probe explicit_probe = {.blocked_at = -1};
    int32_t cycle_blocked_at = -1;
    bool timeline = false;
    while (p.cursor.position < source->length) {
        int32_t available = available_input(&p.cursor, source, workspace->input, workspace->input_capacity, 13);
        if (available < 0)
            return available;
        const uint8_t *text = workspace->input + (p.cursor.position - p.cursor.buffer_offset);
        if (text[0] != '<') {
            const uint8_t *after = mpd_find_either_byte(text, text + available, '<', '<');
            const int32_t size = (int32_t)(after - text);
            const int32_t status = append(&p, text, size);
            if (status < 0)
                return projected_result(&p, retained, status);
            p.cursor.position += size;
            continue;
        }
        if (available < 2)
            return MPD_DASH_INVALID;
        if (timeline_depth != 0 && depth == timeline_depth &&
            text[1] == (timeline_prefix_bytes ? timeline_prefix[0] : 'S')) {
            int32_t projected = 0;
            if (available - timeline_prefix_bytes < timeline_repeat_max_row_bytes ||
                text[timeline_prefix_bytes + 3] == 'd') {
                // In eligible rows only the quoted duration attribute can differ.
                if (!timeline_prefix_bytes && cycle_blocked_at != p.cursor.buffer_offset &&
                    available >= 2 * max_cycle_bytes && source->length - p.cursor.position >= minimum_cycle_bytes &&
                    !mpd_bytes_equal(text + 3, text + dash_cycle_row_bytes + 3, 8)) {
                    if (!explicit_namespace_checked) {
                        explicit_namespace_checked = true;
                        explicit_namespace = explicit_timeline_namespace(workspace->xml, ancestors, depth);
                    }
                    if (explicit_namespace)
                        projected = project_duration_cycle(&p, text, available);
                    if (projected == 0)
                        cycle_blocked_at = p.cursor.buffer_offset;
                }
                if (projected == 0)
                    projected = project_timeline_run(&p, text, available, timeline_prefix, timeline_prefix_bytes);
            } else if (!timeline_prefix_bytes && text[3] == 't' && explicit_probe.blocked_at != p.cursor.buffer_offset) {
                if (!explicit_namespace_checked) {
                    explicit_namespace_checked = true;
                    explicit_namespace = explicit_timeline_namespace(workspace->xml, ancestors, depth);
                }
                if (explicit_namespace)
                    projected = project_explicit_timeline_run(&p, text, available, &explicit_probe);
            }
            if (projected < 0)
                return projected_result(&p, retained, projected);
            if (projected > 0)
                continue;
            available = p.cursor.buffer_offset + p.cursor.buffered - p.cursor.position;
            text = workspace->input + (p.cursor.position - p.cursor.buffer_offset);
        }
        if (list_depth != 0 && depth == list_depth &&
            text[1] == (list_prefix_bytes ? list_prefix[0] : 'S')) {
            const int32_t projected = project_run(&p, list_prefix, list_prefix_bytes);
            if (projected < 0)
                return projected_result(&p, retained, projected);
            if (projected > 0)
                continue;
            available = p.cursor.buffer_offset + p.cursor.buffered - p.cursor.position;
            text = workspace->input + (p.cursor.position - p.cursor.buffer_offset);
        }
        int mode = element;
        int32_t prefix = 1;
        if (text[1] == '!') {
            if (matching_at(text, available, "<!--", 4)) {
                const int32_t status = project_comment(&p);
                if (status < 0)
                    return projected_result(&p, retained, status);
                continue;
            } else if (matching_at(text, available, "<![CDATA[", 9)) {
                mode = cdata;
                prefix = 9;
            } else {
                return projected_result(&p, retained, MPD_DASH_COMPACT_UNSUPPORTED);
            }
        } else if (text[1] == '?') {
            mode = instruction;
            prefix = 2;
        }

        const bool closing = mode == element && text[1] == '/';
        bool empty = false;
        const int32_t before = p.written;
        const int32_t status = copy_markup(&p, text, available, mode, prefix, &empty);
        if (status < 0)
            return projected_result(&p, retained, status);
        if (mode == element && closing) {
            if (depth == list_depth)
                list_depth = 0;
            if (depth == timeline_depth)
                timeline_depth = 0;
            if (depth > 0)
                --depth;
        } else if (mode == element && !empty) {
            ++depth;
            if (depth <= timeline_namespace_depth)
                ancestors[depth - 1] = (markup_span){before, p.written};
            if (list_depth == 0 || timeline_depth == 0) {
                const uint8_t *name = workspace->xml + before + 1;
                const uint8_t *end = workspace->xml + p.written;
                const uint8_t *local = name;
                const uint8_t *read = name;
                for (; read != end && *read != '>' && *read != '/' && !mpd_xml_space(*read); ++read) {
                    if (*read == ':' && read != name)
                        local = read + 1;
                }
                const int32_t name_length = (int32_t)(read - local);
                if (list_depth == 0 && name_length == 11 && matching_at(local, name_length, "SegmentList", 11)) {
                    list_depth = depth;
                    list_prefix = name;
                    list_prefix_bytes = (int32_t)(local - name);
                } else if (timeline_depth == 0 && name_length == 15 &&
                    matching_at(local, name_length, "SegmentTimeline", 15)) {
                    timeline = true;
                    timeline_depth = depth;
                    timeline_prefix = name;
                    timeline_prefix_bytes = (int32_t)(local - name);
                    explicit_namespace_checked = false;
                    explicit_probe = (explicit_timeline_probe){.blocked_at = -1};
                    cycle_blocked_at = -1;
                    if (source_timelines && !timeline_prefix_bytes &&
                        explicit_timeline_namespace(workspace->xml, ancestors, depth)) {
                        const int32_t projected = project_source_timeline(&p, before);
                        if (projected < 0)
                            return projected_result(&p, retained, projected);
                    }
                }
            }
        }
    }
    *run_count = p.run_count;
    *has_timeline = timeline;
    *has_repeated_timeline = p.timeline_runs != 0;
    if (ordered_run)
        *ordered_run = p.run_count == 1 && p.ordered;
    if (p.timeline_runs) {
        const int32_t bytes = p.timeline_runs * (int32_t)sizeof(dash_projected_timeline_run);
        const uint8_t *start = workspace->xml + workspace->xml_capacity - bytes;
        uint8_t *destination = workspace->xml + p.written;
        __builtin_memcpy(destination, &p.timeline_runs, sizeof p.timeline_runs);
        destination += sizeof p.timeline_runs;
        for (int32_t i = 0; i < bytes; ++i)
            destination[i] = start[i];
    }
    return projected_result(&p, retained, p.written);
}
