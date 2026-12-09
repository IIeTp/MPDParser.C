#ifndef MPD_HLS_URL_PACKED_H
#define MPD_HLS_URL_PACKED_H

#include "hls-url-recipe.h"
#include "hls-url-storage.h"
#include "hls-url-base64url.h"
#include "../mpd-hls-compact.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-utf8.h"

enum {
    hls_packed_affixes = 1, hls_packed_numeric, hls_packed_token, hls_packed_token_reference
};
enum { hls_packed_hex_lower = 1, hls_packed_token_raw_tail = 2, hls_packed_base64url = 4 };
enum { hls_packed_end8 = -1, hls_packed_end16 = -2, hls_packed_end32 = -4, hls_packed_block_rows = 32 };
enum { hls_owned_url_marker = -1, hls_packed_affix_bytes = 1280 };

typedef struct {
    int32_t mode, count, head, tail, unit, body;
    uint16_t token_suffix, token_flags, affix_token_bytes, affix_token_prefix, minimum_width;
} hls_packed_header;

typedef struct {
    hls_packed_header header;
    uint8_t *layout, *body;
    mpd_hls_live_text relative_literal;
    int32_t shared_head, index_bytes, end, anchor;
} hls_packed_view;

typedef struct {
    mpd_url_numeric_recipe numeric;
    uint8_t first[hls_packed_affix_bytes];
    mpd_hls_live_text first_reference;
    int64_t bytes;
    int32_t count, first_size, shortest, head, tail, token_width, token_suffix, hex_case;
    int32_t longest, first_raw_suffix;
    int32_t token_prefix;
    int32_t shared_rows;
    bool fixed, disabled, numeric_valid, token_raw, base64url, allow_wide, saw_wide;
} hls_packed_probe;

static_assert(MPD_HLS_PACKED_URL_HEADER_BYTES >= sizeof(hls_packed_header) +
    mpd_url_numeric_fields * sizeof(mpd_url_numeric_rule) +
    (mpd_url_numeric_fields + 1) * sizeof(uint16_t) + mpd_url_numeric_bytes, "packed URL storage header");
static_assert(sizeof(hls_packed_header) + hls_packed_affix_bytes <= MPD_HLS_PACKED_URL_HEADER_BYTES,
    "packed affix URL storage header");

static inline int32_t hls_packed_hex_value(uint8_t byte, int32_t *letter_case)
{
    if (mpd_url_numeric_digit(byte))
        return byte - '0';
    if ((unsigned)(byte - 'A') <= 5 && *letter_case != 'a') {
        *letter_case = 'A';
        return byte - 'A' + 10;
    }
    if ((unsigned)(byte - 'a') <= 5 && *letter_case != 'A') {
        *letter_case = 'a';
        return byte - 'a' + 10;
    }
    return -1;
}

static inline bool hls_packed_hex_read(const uint8_t *text, int32_t size, int32_t *letter_case, uint8_t *output)
{
    int32_t i = 0;
#if defined(__SSE2__)
    const int32_t known_case = *letter_case;
    const __m128i decimal_base = _mm_set1_epi8('0'), fold = _mm_set1_epi8(known_case ? 0 : 0x20);
    const __m128i alpha_base = _mm_set1_epi8((char)(known_case ? known_case : 'a'));
    const __m128i nine = _mm_set1_epi8(9), five = _mm_set1_epi8(5);
    const int32_t full_blocks_end = size & ~15;
    for (; i < full_blocks_end; i += 16) {
        const __m128i input = _mm_loadu_si128((const __m128i_u *)(text + i));
        const __m128i digit = _mm_sub_epi8(input, decimal_base);
        const __m128i alpha = _mm_sub_epi8(_mm_or_si128(input, fold), alpha_base);
        const __m128i digits = _mm_cmpeq_epi8(digit, _mm_min_epu8(digit, nine));
        const __m128i letters = _mm_cmpeq_epi8(alpha, _mm_min_epu8(alpha, five));
        if ((unsigned)_mm_movemask_epi8(_mm_or_si128(digits, letters)) != 0xffffu)
            return false;

        const unsigned letter_mask = known_case ? 0 : (unsigned)_mm_movemask_epi8(letters);
        if (letter_mask != 0) {
            // Moving bit 5 to bit 7 recovers the case of each ASCII letter.
            const unsigned lower = (unsigned)_mm_movemask_epi8(_mm_slli_epi16(input, 2)) & letter_mask;
            if (lower && lower != letter_mask)
                return false;
            const int32_t found = lower ? 'a' : 'A';
            if (*letter_case && *letter_case != found)
                return false;
            *letter_case = found;
        }

        if (output) {
            const __m128i values = _mm_or_si128(_mm_and_si128(digit, digits),
                _mm_and_si128(_mm_add_epi8(alpha, _mm_set1_epi8(10)), letters));
            const __m128i high = _mm_slli_epi16(_mm_and_si128(values, _mm_set1_epi16(15)), 4);
            const __m128i low = _mm_srli_epi16(values, 8);
            const __m128i bytes = _mm_packus_epi16(_mm_or_si128(high, low), _mm_setzero_si128());
            _mm_storel_epi64((__m128i_u *)(output + i / 2), bytes);
        }
    }
#endif
    // Callers supply complete pairs, including for the last short block.
    for (; i < size; i += 2) {
        const int32_t high = hls_packed_hex_value(text[i], letter_case);
        const int32_t low = hls_packed_hex_value(text[i + 1], letter_case);
        if (high < 0 || low < 0)
            return false;
        if (output)
            output[i / 2] = (uint8_t)(16 * high + low);
    }
    return true;
}

static inline int32_t hls_packed_token_width(int32_t bytes, unsigned flags)
{
    return flags & hls_packed_base64url ? bytes / 3 * 4 : bytes * 2;
}

static inline int32_t hls_packed_token_bytes(const hls_packed_probe *probe)
{
    return probe->base64url ? probe->token_width / 4 * 3 : probe->token_width / 2;
}

static inline bool hls_packed_valid_token(int32_t bytes, unsigned flags)
{
    if (flags & hls_packed_base64url)
        return bytes >= 12 && bytes <= 192 && bytes % 3 == 0;
    return bytes >= 8 && bytes <= 128;
}

static inline bool hls_packed_token_read(const uint8_t *text, int32_t size, int32_t *letter_case,
    uint8_t *output, bool base64url)
{
    return base64url ? hls_url_base64url_read(text, size, output)
        : hls_packed_hex_read(text, size, letter_case, output);
}

static inline bool hls_packed_token_field(const uint8_t *url, int32_t size,
    int32_t *offset, int32_t *width, int32_t *letter_case, bool *base64url)
{
    int32_t cursor = 0;
    int32_t saving = 0;
    while (cursor < size && url[cursor] != '#') {
        if (url[cursor++] == '?')
            break;
    }
    while (cursor < size && url[cursor] != '#') {
        int32_t first = -1;
        while (cursor < size && url[cursor] != '&' && url[cursor] != '#') {
            if (url[cursor] == '=' && first < 0)
                first = cursor + 1;
            ++cursor;
        }
        if (first >= 0 && cursor - first >= 16) {
            int32_t digits = 0, symbols = 0;
            const int32_t maximum = cursor - first < 256 ? cursor - first : 256;
            while (digits < maximum && mpd_ascii_hex_value(url[first + digits]) >= 0)
                ++digits;
            symbols = digits;
            while (symbols < maximum && hls_url_base64url_char(url[first + symbols]))
                ++symbols;
            symbols &= ~3;
            digits &= ~1;
            if (symbols >= 16 && symbols / 4 > saving) {
                *offset = first;
                *width = symbols;
                *letter_case = 0;
                *base64url = true;
                saving = symbols / 4;
            }
            int32_t found_case = 0;
            if (digits >= 16 && (digits / 2 > saving || (digits / 2 == saving && *base64url)) &&
                hls_packed_hex_read(url + first, digits, &found_case, NULL)) {
                *offset = first;
                *width = digits;
                *letter_case = found_case;
                *base64url = false;
                saving = digits / 2;
            }
        }
        if (cursor < size && url[cursor] == '&')
            ++cursor;
    }
    return saving != 0;
}

__attribute__((noinline))
static void hls_packed_start_recipe(hls_packed_probe *probe)
{
    const uint8_t *first = probe->first;
    const int32_t size = probe->first_size;
    int32_t offset, width, letter_case;
    if (!hls_packed_token_field(first, size, &offset, &width, &letter_case, &probe->base64url)) {
        probe->numeric_valid = mpd_url_numeric_first(&probe->numeric, first, (size_t)size);
        return;
    }

    probe->token_width = width;
    probe->token_suffix = size - offset - width;
    probe->hex_case = letter_case;
    probe->token_prefix = offset;
    probe->token_raw = width + probe->token_suffix <= probe->first_raw_suffix;
    uint8_t without_token[mpd_url_numeric_bytes];
    __builtin_memcpy(without_token, first, (size_t)offset);
    __builtin_memcpy(without_token + offset, first + offset + width, (size_t)probe->token_suffix);
    probe->numeric_valid = mpd_url_numeric_first(&probe->numeric, without_token, (size_t)(size - width));
}

static inline bool hls_packed_account_url(hls_packed_probe *probe, int32_t size)
{
    if (ckd_add(&probe->bytes, probe->bytes, size))
        return false;
    ++probe->count;
    return true;
}

static inline int32_t hls_packed_observe(hls_packed_probe *probe, uint8_t *resolved, int32_t size,
    mpd_hls_live_text reference, mpd_url_span raw_tail, int32_t omitted_head)
{
    if (!hls_packed_account_url(probe, size))
        return MPD_HLS_CAPACITY;
    const bool first = probe->count == 1;
    if (size > mpd_url_numeric_bytes) {
        probe->saw_wide = probe->allow_wide;
        if (!probe->allow_wide || size > hls_packed_affix_bytes) {
            probe->disabled = true;
            return 0;
        }
    }
    if (probe->disabled)
        return 0;
    const uint8_t *url = resolved ? resolved : raw_tail.bytes;
    const int32_t available = size - omitted_head;
    if (first) {
        probe->first_size = size;
        probe->shortest = size;
        probe->longest = size;
        probe->head = size;
        probe->tail = size;
        probe->fixed = true;
        __builtin_memcpy(probe->first, url, (size_t)size);
        if (size > mpd_url_numeric_bytes)
            return 0;
        if (raw_tail.length) {
            probe->first_raw_suffix = (int32_t)raw_tail.length - 1;
        } else {
            const uint8_t *raw = reference.bytes, *end = raw + reference.length;
            mpd_trim_utf8(&raw, &end);
            const ptrdiff_t limit = end - raw - 1;
            if (limit > 0) {
                probe->first_raw_suffix = (int32_t)mpd_matching_suffix(url + size, end,
                    (size_t)(limit < size ? limit : size));
            }
        }
        // A lane with just one new row has no URL recipe to store.
        return 0;
    }
    if (size > mpd_url_numeric_bytes) {
        probe->numeric_valid = false;
        probe->token_width = 0;
    } else if (probe->count == 2 && probe->first_size <= mpd_url_numeric_bytes) {
        hls_packed_start_recipe(probe);
    }
    if (size < probe->shortest)
        probe->shortest = size;
    if (size > probe->longest)
        probe->longest = size;
    const int32_t smaller = size < probe->first_size ? size : probe->first_size;
    if (probe->head > smaller)
        probe->head = smaller;
    probe->head = omitted_head + (int32_t)mpd_matching_prefix(probe->first + omitted_head, url,
        (size_t)(probe->head - omitted_head));
    probe->fixed &= size == probe->first_size;
    if (probe->fixed && probe->head == size && probe->token_width == 0) {
        // All URLs still match the first, so the suffix and numeric rules stand.
        if (probe->numeric_valid)
            ++probe->numeric.rows;
        return 0;
    }
    if (probe->tail > smaller)
        probe->tail = smaller;
    probe->tail = (int32_t)mpd_matching_suffix(probe->first + probe->first_size, url + available, (size_t)probe->tail);
    // Large affixes may extend the shared literal, while the per-row core
    // stays within its original limit. The common affixes can only shrink.
    const int32_t common = probe->head + probe->tail;
    const int32_t affixes = common < probe->shortest ? common : probe->shortest;
    if (probe->saw_wide && probe->longest - affixes > mpd_url_numeric_bytes) {
        probe->disabled = true;
        return 0;
    }

    if (probe->token_width != 0) {
        const int32_t width = probe->token_width, suffix = width + probe->token_suffix;
        const int32_t offset = available - suffix;
        if (offset <= 0 || !hls_packed_token_read(url + offset, width, &probe->hex_case, NULL, probe->base64url)) {
            probe->token_width = 0;
            probe->numeric_valid = false;
            return 0;
        }
        if (probe->token_prefix) {
            const int32_t limit = probe->token_prefix < offset ? probe->token_prefix : offset;
            probe->token_prefix = (int32_t)mpd_matching_suffix(probe->first + probe->first_size - suffix,
                url + offset, (size_t)limit);
        }
        if (probe->numeric_valid && probe->token_raw && raw_tail.length <= (size_t)suffix) {
            const uint8_t *raw = reference.bytes, *end = raw + reference.length;
            mpd_trim_utf8(&raw, &end);
            probe->token_raw = end - raw > suffix && hls_equal_bytes(end - suffix, url + offset, suffix);
        }
        if (probe->numeric_valid) {
            for (int32_t i = 0; i < probe->token_suffix; ++i)
                resolved[offset + i] = resolved[offset + width + i];
            size -= width;
        }
    }
    if (probe->numeric_valid)
        probe->numeric_valid = mpd_url_numeric_next(&probe->numeric, url, (size_t)size);
    return 0;
}

static inline int32_t hls_packed_header_size(const hls_packed_header *header)
{
    if (header->count <= 0 || header->head < 0 || header->tail < 0 || header->body < 0)
        return -1;
    if (header->mode == hls_packed_affixes) {
        const int32_t maximum = header->affix_token_bytes ? mpd_url_numeric_bytes : hls_packed_affix_bytes;
        if (header->head > maximum || header->tail > maximum - header->head ||
            header->affix_token_prefix > maximum - header->head - header->tail ||
            (header->affix_token_bytes == 0 && header->affix_token_prefix != 0) ||
            header->unit > mpd_url_numeric_bytes ||
            header->unit > maximum - header->head - header->tail - header->affix_token_prefix ||
            (header->token_flags & ~(hls_packed_hex_lower | hls_packed_base64url)) ||
            (header->affix_token_bytes != 0 && (!hls_packed_valid_token(header->affix_token_bytes, header->token_flags) ||
                header->token_suffix < header->tail || header->token_suffix > mpd_url_numeric_bytes)) ||
            (header->unit < hls_packed_end16 && header->unit != hls_packed_end32) ||
            (header->unit == hls_packed_end8 ? header->minimum_width > mpd_url_numeric_bytes : header->minimum_width != 0))
            return -1;
        return (int32_t)sizeof *header + header->head + header->tail + header->affix_token_prefix;
    }
    if ((header->mode != hls_packed_numeric && header->mode != hls_packed_token) ||
        header->head > mpd_url_numeric_fields || header->tail > mpd_url_numeric_bytes ||
        header->token_suffix > mpd_url_numeric_bytes || header->minimum_width != 0 ||
        header->affix_token_bytes != 0 || header->affix_token_prefix != 0 ||
        (header->token_flags & ~(hls_packed_hex_lower | hls_packed_token_raw_tail | hls_packed_base64url)) ||
        (header->mode == hls_packed_numeric ? header->unit != 0 : !hls_packed_valid_token(header->unit, header->token_flags)))
        return -1;
    return (int32_t)sizeof *header + header->head * (int32_t)sizeof(mpd_url_numeric_rule) +
        (header->head + 1) * (int32_t)sizeof(uint16_t) + header->tail;
}

static inline int32_t hls_packed_anchor_bytes(int32_t count)
{
    const int32_t blocks = count / hls_packed_block_rows + (count % hls_packed_block_rows != 0);
    return blocks * (int32_t)sizeof(int32_t);
}

static inline int32_t hls_packed_index_bytes(int32_t unit, int32_t count)
{
    int32_t bytes;
    if (ckd_mul(&bytes, -unit, count) ||
        (unit == hls_packed_end8 && ckd_add(&bytes, bytes, hls_packed_anchor_bytes(count))))
        return -1;
    return bytes;
}

static inline int32_t hls_packed_storage_size(const hls_packed_header *header, int32_t layout)
{
    if (layout < 0)
        return -1;
    int32_t minimum, total;
    if (header->unit < 0) {
        minimum = hls_packed_index_bytes(header->unit, header->count);
        if (minimum < 0)
            return -1;
    } else if (ckd_mul(&minimum, header->unit, header->count)) {
        return -1;
    }
    if ((header->unit < 0 ? minimum > header->body : minimum != header->body) ||
        (header->unit == hls_packed_end16 && header->body - minimum > (int32_t)UINT16_MAX) ||
        ckd_add(&total, layout, header->body))
        return -1;
    return total;
}

static inline int32_t hls_packed_min_size(const hls_packed_header *header)
{
    return hls_packed_storage_size(header, hls_packed_header_size(header));
}

static inline void hls_packed_choose_affixes(const hls_packed_probe *probe, int32_t token_bytes, unsigned token_flags,
    hls_packed_header *best, int64_t *best_size)
{
    // Keep an encoded token entirely between the shared prefix and suffix.
    const int32_t token_width = hls_packed_token_width(token_bytes, token_flags);
    const int32_t head_limit = token_bytes ? probe->shortest - probe->token_suffix - token_width : probe->shortest;
    const int32_t head = probe->head < head_limit ? probe->head : head_limit;
    const int32_t tail_limit = token_bytes ? probe->token_suffix : probe->shortest - head;
    const int32_t tail = probe->tail < tail_limit ? probe->tail : tail_limit;
    const int32_t prefix_limit = head_limit - head;
    const int32_t token_prefix = token_bytes ? (probe->token_prefix < prefix_limit ? probe->token_prefix : prefix_limit) : 0;
    const int32_t saved = head + tail + token_prefix + token_width - token_bytes;
    int32_t core;
    if (ckd_sub(&core, probe->bytes, (int64_t)saved * probe->count))
        return;
    // At most seven extra bytes per row fit cumulative corrections in a byte.
    const int32_t unit = probe->fixed ? probe->first_size - saved
        : probe->longest - probe->shortest <= (int32_t)UINT8_MAX / hls_packed_block_rows ? hls_packed_end8
        : core <= (int32_t)UINT16_MAX ? hls_packed_end16 : hls_packed_end32;
    const int32_t index_bytes = unit < 0 ? hls_packed_index_bytes(unit, probe->count) : 0;
    int32_t body;
    if (index_bytes < 0 || ckd_add(&body, core, index_bytes))
        return;
    const hls_packed_header affixes = {
        .mode = hls_packed_affixes, .count = probe->count, .head = head, .tail = tail, .unit = unit, .body = body,
        .token_suffix = token_bytes ? probe->token_suffix : 0,
        .token_flags = token_flags,
        .affix_token_bytes = token_bytes, .affix_token_prefix = token_prefix,
        .minimum_width = unit == hls_packed_end8 ? probe->shortest - saved : 0
    };
    const int32_t bytes = hls_packed_min_size(&affixes);
    if (bytes >= 0 && bytes < *best_size) {
        *best = affixes;
        *best_size = bytes;
    }
}

static inline bool hls_packed_saves_space(int64_t original, int64_t packed)
{
    return original - packed >= 64;
}

static inline unsigned hls_packed_token_flags(const hls_packed_probe *probe)
{
    return probe->base64url ? hls_packed_base64url : probe->hex_case == 'a' ? hls_packed_hex_lower : 0;
}

static inline bool hls_packed_finish_probe(hls_packed_probe *probe, mpd_hls_packed_url_storage *result)
{
    if (probe->count < 2 || probe->disabled)
        return false;
    hls_packed_header best = {0};
    int64_t best_size = probe->bytes;
    const int32_t token_bytes = hls_packed_token_bytes(probe);
    const unsigned token_flags = hls_packed_token_flags(probe);
    hls_packed_choose_affixes(probe, 0, 0, &best, &best_size);
    if (token_bytes)
        hls_packed_choose_affixes(probe, token_bytes, token_flags, &best, &best_size);
    if (probe->numeric_valid) {
        mpd_url_numeric_fold_constants(&probe->numeric);
        const int32_t unit = token_bytes;
        hls_packed_header numeric = {
            .mode = unit ? hls_packed_token : hls_packed_numeric, .count = probe->count,
            .head = probe->numeric.field_count, .tail = probe->numeric.literal_bytes, .unit = unit,
            .token_suffix = probe->token_suffix,
            .token_flags = token_flags | (probe->token_raw ? hls_packed_token_raw_tail : 0)
        };
        if (!ckd_mul(&numeric.body, unit, probe->count)) {
            const int32_t bytes = hls_packed_min_size(&numeric);
            if (bytes >= 0 && bytes < best_size) {
                best = numeric;
                best_size = bytes;
            }
        }
    }

    if (best.mode == 0 || !hls_packed_saves_space(probe->bytes, best_size))
        return false;
    result->header_bytes = hls_packed_header_size(&best);
    result->bytes = (int32_t)best_size;
    __builtin_memcpy(result->header, &best, sizeof best);
    uint8_t *layout = result->header + sizeof best;
    if (best.mode == hls_packed_affixes) {
        __builtin_memcpy(layout, probe->first, (size_t)best.head);
        __builtin_memcpy(layout + best.head, probe->first + probe->first_size - best.tail, (size_t)best.tail);
        if (best.affix_token_prefix)
            __builtin_memcpy(layout + best.head + best.tail,
                probe->first + probe->first_size - best.token_suffix -
                    hls_packed_token_width(best.affix_token_bytes, best.token_flags) - best.affix_token_prefix,
                (size_t)best.affix_token_prefix);
    } else {
        const size_t rules = (size_t)best.head * sizeof(mpd_url_numeric_rule);
        const size_t lengths = (size_t)(best.head + 1) * sizeof(uint16_t);
        __builtin_memcpy(layout, probe->numeric.rules, rules);
        __builtin_memcpy(layout + rules, probe->numeric.literal_lengths, lengths);
        __builtin_memcpy(layout + rules + lengths, probe->numeric.literals, (size_t)best.tail);
    }
    return true;
}

// A negative descriptor offset marks a packed owner. Its length field is
// then the header offset in the same caller-owned byte arena.
static inline bool hls_rows_packed(const mpd_hls_compact_rows *rows)
{
    return rows->shared_url.start == hls_owned_url_marker;
}

static inline bool hls_packed_open(const mpd_hls_compact_rows *rows, hls_packed_header *header,
    uint8_t **layout, uint8_t **body)
{
    const int32_t offset = rows->shared_url.length;
    if (!rows->text || offset < 0 || offset > rows->text_length ||
        sizeof *header > (size_t)(rows->text_length - offset))
        return false;
    uint8_t *start = (uint8_t *)rows->text + offset;
    __builtin_memcpy(header, start, sizeof *header);
    const int32_t header_bytes = hls_packed_header_size(header);
    const int32_t total = hls_packed_storage_size(header, header_bytes);
    if (total < 0 || total > rows->text_length - offset)
        return false;
    *layout = start + sizeof *header;
    *body = start + header_bytes;
    return true;
}

static inline int32_t hls_packed_get_end(const uint8_t *body, const hls_packed_header *header, int32_t index)
{
    if (index < 0)
        return 0;
    if (header->unit == hls_packed_end8) {
        int32_t anchor, end;
        __builtin_memcpy(&anchor, body + (size_t)(index / hls_packed_block_rows) * sizeof anchor, sizeof anchor);
        const int32_t extra = body[hls_packed_anchor_bytes(header->count) + index];
        const int32_t relative = (index % hls_packed_block_rows + 1) * header->minimum_width + extra;
        return anchor >= 0 && !ckd_add(&end, anchor, relative) ? end : -1;
    }
    if (header->unit == hls_packed_end16) {
        uint16_t offset;
        __builtin_memcpy(&offset, body + (size_t)index * sizeof offset, sizeof offset);
        return offset;
    }
    int32_t offset;
    __builtin_memcpy(&offset, body + (size_t)index * sizeof offset, sizeof offset);
    return offset;
}

static inline bool hls_packed_set_end(hls_packed_view *view, int32_t index, int32_t value)
{
    uint8_t *body = view->body;
    if (view->header.unit == hls_packed_end8) {
        const int32_t row = index % hls_packed_block_rows;
        const int32_t anchor = row == 0 ? view->end : view->anchor;
        const int32_t extra = value - anchor - (row + 1) * view->header.minimum_width;
        if ((uint32_t)extra > UINT8_MAX)
            return false;
        if (row == 0) {
            __builtin_memcpy(body + (size_t)(index / hls_packed_block_rows) * sizeof anchor, &anchor, sizeof anchor);
            view->anchor = anchor;
        }
        body[hls_packed_anchor_bytes(view->header.count) + index] = (uint8_t)extra;
    } else if (view->header.unit == hls_packed_end16) {
        const uint16_t offset = (uint16_t)value;
        __builtin_memcpy(body + (size_t)index * sizeof offset, &offset, sizeof offset);
    } else {
        __builtin_memcpy(body + (size_t)index * sizeof value, &value, sizeof value);
    }
    view->end = value;
    return true;
}

static inline bool hls_packed_field(const hls_packed_header *header, const uint8_t *layout,
    int32_t field, int32_t ordinal, uint16_t *span, uint64_t *value, uint8_t *pad)
{
    const uint8_t *sizes = layout + (size_t)header->head * sizeof(mpd_url_numeric_rule);
    __builtin_memcpy(span, sizes + (size_t)field * sizeof *span, sizeof *span);
    if (field == header->head)
        return true;
    mpd_url_numeric_rule rule;
    __builtin_memcpy(&rule, layout + (size_t)field * sizeof rule, sizeof rule);
    *pad = rule.pad;
    return mpd_url_numeric_at(&rule, (uint32_t)ordinal, value);
}

static inline const uint8_t *hls_packed_literals(const hls_packed_header *header, const uint8_t *layout)
{
    return layout + (size_t)header->head * sizeof(mpd_url_numeric_rule) +
        (size_t)(header->head + 1) * sizeof(uint16_t);
}

static inline int32_t hls_packed_store(hls_packed_view *view, int32_t index, const uint8_t *url, int32_t size)
{
    const hls_packed_header header = view->header;
    uint8_t *body = view->body;
    if ((uint32_t)index >= (uint32_t)header.count)
        return MPD_HLS_INVALID;
    if (header.mode == hls_packed_affixes) {
        const uint8_t *layout = view->layout;
        // A certified relative literal already lives in this lane's header.
        if (size < 0 && url == view->relative_literal.bytes && size == view->relative_literal.length)
            return 0;
        const int32_t omitted_head = size < 0 ? view->shared_head : 0;
        const int32_t head = header.head - omitted_head;
        if (size < 0)
            size = ~size;
        if (size < head + header.tail || !hls_equal_bytes(url, layout + omitted_head, head) ||
            !hls_equal_bytes(url + size - header.tail, layout + header.head, header.tail))
            return MPD_HLS_INVALID;
        const int32_t token_bytes = header.affix_token_bytes;
        const int32_t token_width = hls_packed_token_width(token_bytes, header.token_flags);
        const int32_t token_prefix = header.affix_token_prefix;
        const int32_t core = size - head - header.tail - (token_width - token_bytes) - token_prefix;
        const int32_t token_offset = core - token_bytes - (header.token_suffix - header.tail);
        if (token_bytes && token_offset < 0)
            return MPD_HLS_INVALID;
        int32_t start;
        if (header.unit >= 0) {
            if (core != header.unit)
                return MPD_HLS_INVALID;
            start = index * header.unit;
        } else {
            const int32_t table = view->index_bytes;
            start = view->end;
            if (core > header.body - table - start)
                return MPD_HLS_INVALID;
            if (!hls_packed_set_end(view, index, start + core))
                return MPD_HLS_INVALID;
            body += table;
        }
        if (!token_bytes) {
            if (core != 0)
                __builtin_memcpy(body + start, url + head, (size_t)core);
            return 0;
        }
        uint8_t *destination = body + start;
        const uint8_t *source = url + head;
        int32_t letter_case = header.token_flags & hls_packed_hex_lower ? 'a' : 'A';
        const uint8_t *token = source + token_offset + token_prefix;
        if (!hls_equal_bytes(source + token_offset, layout + header.head + header.tail, token_prefix) ||
            !hls_packed_token_read(token, token_width, &letter_case, destination + token_offset,
                (header.token_flags & hls_packed_base64url) != 0))
            return MPD_HLS_INVALID;
        __builtin_memcpy(destination, source, (size_t)token_offset);
        __builtin_memcpy(destination + token_offset + token_bytes, token + token_width,
            (size_t)(header.token_suffix - header.tail));
        return 0;
    }

    if (header.mode == hls_packed_token) {
        const int32_t width = hls_packed_token_width(header.unit, header.token_flags), offset = size - header.token_suffix - width;
        if (offset <= 0)
            return MPD_HLS_INVALID;
        int32_t letter_case = header.token_flags & hls_packed_hex_lower ? 'a' : 'A';
        uint8_t *token = body + index * header.unit;
        return hls_packed_token_read(url + offset, width, &letter_case, token,
            (header.token_flags & hls_packed_base64url) != 0) ? 0 : MPD_HLS_INVALID;
    }
    return MPD_HLS_INVALID;
}

static inline void hls_packed_render_hex(uint8_t *output, const uint8_t *token, int32_t count, bool lowercase)
{
    const int32_t alphabet = lowercase ? 'a' : 'A';
    int32_t i = 0;
#if defined(__SSE2__)
    const __m128i nibble = _mm_set1_epi8(15);
    const __m128i digit = _mm_set1_epi8('0'), nine = _mm_set1_epi8(9);
    const __m128i letter_delta = _mm_set1_epi8((char)(alphabet - '0' - 10));
    for (; count - i >= 8; i += 8) {
        const __m128i bytes = _mm_loadl_epi64((const __m128i_u *)(token + i));
        const __m128i high = _mm_and_si128(_mm_srli_epi16(bytes, 4), nibble);
        const __m128i low = _mm_and_si128(bytes, nibble);
        const __m128i nibbles = _mm_unpacklo_epi8(high, low);
        const __m128i letters = _mm_and_si128(_mm_cmpgt_epi8(nibbles, nine), letter_delta);
        _mm_storeu_si128((__m128i_u *)(output + 2 * i), _mm_add_epi8(_mm_add_epi8(nibbles, digit), letters));
    }
#endif
    for (; i < count; ++i) {
        const int32_t high = token[i] >> 4, low = token[i] & 15;
        output[2 * i] = (uint8_t)(high < 10 ? '0' + high : alphabet + high - 10);
        output[2 * i + 1] = (uint8_t)(low < 10 ? '0' + low : alphabet + low - 10);
    }
}

static inline void hls_packed_render_token(uint8_t *output, const uint8_t *token, int32_t count, unsigned flags)
{
    if (flags & hls_packed_base64url)
        hls_url_base64url_write(output, token, count);
    else
        hls_packed_render_hex(output, token, count, (flags & hls_packed_hex_lower) != 0);
}

typedef struct {
    mpd_url_numeric_rule rules[mpd_url_numeric_fields];
    uint16_t spans[mpd_url_numeric_fields + 1];
} hls_packed_read_fields;

static inline void hls_packed_read_fields_init(const hls_packed_header *header, const uint8_t *layout,
    hls_packed_read_fields *fields)
{
    const size_t rules_bytes = (size_t)header->head * sizeof *fields->rules;
    __builtin_memcpy(fields->rules, layout, rules_bytes);
    __builtin_memcpy(fields->spans, layout + rules_bytes, (size_t)(header->head + 1) * sizeof *fields->spans);
}

[[gnu::noinline]] static int32_t hls_packed_visit_token(const hls_packed_header *header, const uint8_t *literal,
    const uint8_t *token, uint8_t *output, const uint64_t *values, const uint16_t *spans, const uint8_t *widths,
    int32_t size, int32_t digits)
{
    uint8_t *cursor = output;
    for (int32_t i = 0; i < header->head; ++i) {
        __builtin_memcpy(cursor, literal, spans[i]);
        cursor += spans[i] + widths[i];
        literal += spans[i];
        mpd_url_numeric_write_decimal(cursor, values[i], widths[i]);
    }
    const int32_t suffix = header->token_suffix;
    const int32_t leading = spans[header->head] - suffix;
    uint8_t *offset = cursor + leading;
    __builtin_memcpy(cursor, literal, (size_t)leading);
    __builtin_memcpy(offset + digits, literal + leading, (size_t)suffix);
    hls_packed_render_token(offset, token, header->unit, header->token_flags);
    return size + digits;
}

static inline int32_t hls_packed_write_open(hls_packed_header header, const uint8_t *layout, const uint8_t *body,
    int32_t table, const hls_packed_read_fields *fields, int32_t *previous_end, int32_t index,
    uint8_t *output, int32_t capacity)
{
    if (header.mode == hls_packed_affixes) {
        int32_t start = 0, core = header.unit;
        if (header.unit < 0) {
            start = previous_end ? *previous_end : hls_packed_get_end(body, &header, index - 1);
            const int32_t end = hls_packed_get_end(body, &header, index);
            if (start < 0 || end < start || end > header.body - table)
                return MPD_HLS_INVALID;
            core = end - start;
            if (previous_end)
                *previous_end = end;
            body += table;
        } else {
            start = index * header.unit;
        }
        const int32_t token_bytes = header.affix_token_bytes;
        const int32_t token_width = hls_packed_token_width(token_bytes, header.token_flags);
        const int32_t token_prefix = header.affix_token_prefix;
        const int32_t token_offset = core - token_bytes - (header.token_suffix - header.tail);
        const int32_t maximum = token_bytes ? mpd_url_numeric_bytes : hls_packed_affix_bytes;
        if (core > mpd_url_numeric_bytes ||
            core > maximum - header.head - header.tail - (token_width - token_bytes) - token_prefix ||
            (token_bytes && token_offset < 0))
            return MPD_HLS_INVALID;
        const int32_t size = header.head + core + header.tail + (token_width - token_bytes) + token_prefix;
        if (!output)
            return size;
        if (size > capacity)
            return MPD_HLS_CAPACITY;
        // A visitor cannot overlap the layout. Point reads keep the old copy
        // order if both affixes are present and might overlap the output.
        if (core == 0 && token_bytes == 0 && (previous_end || header.head == 0 || header.tail == 0)) {
            __builtin_memcpy(output, layout, (size_t)size);
            return size;
        }
        __builtin_memcpy(output, layout, (size_t)header.head);
        uint8_t *destination = output + header.head;
        const uint8_t *stored = body + start;
        if (token_bytes) {
            __builtin_memcpy(destination, stored, (size_t)token_offset);
            __builtin_memcpy(destination + token_offset, layout + header.head + header.tail, (size_t)token_prefix);
            uint8_t *token = destination + token_offset + token_prefix;
            hls_packed_render_token(token, stored + token_offset, token_bytes, header.token_flags);
            __builtin_memcpy(token + token_width, stored + token_offset + token_bytes,
                (size_t)(header.token_suffix - header.tail));
        } else {
            __builtin_memcpy(destination, stored, (size_t)core);
        }
        __builtin_memcpy(output + size - header.tail, layout + header.head, (size_t)header.tail);
        return size;
    }

    uint64_t values[mpd_url_numeric_fields];
    uint16_t spans[mpd_url_numeric_fields + 1];
    uint8_t widths[mpd_url_numeric_fields];
    int32_t literal_bytes = 0, size = 0;
    // The layout includes the final literal span even with no numeric fields.
    for (int32_t i = 0;; ++i) {
        uint8_t pad;
        uint64_t value;
        if (fields) {
            spans[i] = fields->spans[i];
            if (i != header.head) {
                const mpd_url_numeric_rule *rule = &fields->rules[i];
                pad = rule->pad;
                if (!mpd_url_numeric_at(rule, (uint32_t)index, &value))
                    return MPD_HLS_INVALID;
            }
        } else if (!hls_packed_field(&header, layout, i, index, spans + i, &value, &pad)) {
            return MPD_HLS_INVALID;
        }
        literal_bytes += spans[i];
        if (i == header.head)
            break;
        values[i] = value;
        const uint8_t natural = mpd_url_numeric_width(value);
        widths[i] = pad > natural ? pad : natural;
        size += widths[i];
    }
    const int32_t digits = header.mode == hls_packed_token ? hls_packed_token_width(header.unit, header.token_flags) : 0;
    size += literal_bytes;
    if (literal_bytes != header.tail || header.token_suffix > size || size > mpd_url_numeric_bytes - digits)
        return MPD_HLS_INVALID;
    if (!output)
        return size + digits;
    if (size + digits > capacity)
        return MPD_HLS_CAPACITY;
    const uint8_t *literal = hls_packed_literals(&header, layout);
    // Write a visitor's final literal around the token in one pass.
    if (digits && previous_end && header.token_suffix != 0 && header.token_suffix <= spans[header.head])
        return hls_packed_visit_token(&header, literal, body + index * header.unit,
            output, values, spans, widths, size, digits);
    uint8_t *cursor = output;
    for (int32_t i = 0;; ++i) {
        __builtin_memcpy(cursor, literal, spans[i]);
        cursor += spans[i];
        literal += spans[i];
        if (i == header.head)
            break;
        cursor += widths[i];
        mpd_url_numeric_write_decimal(cursor, values[i], widths[i]);
    }
    if (digits) {
        uint8_t *offset = output + size - header.token_suffix;
        for (int32_t i = header.token_suffix; i > 0; --i)
            offset[i + digits - 1] = offset[i - 1];
        const uint8_t *token = body + index * header.unit;
        hls_packed_render_token(offset, token, header.unit, header.token_flags);
    }
    return size + digits;
}

static inline int32_t hls_packed_write(const mpd_hls_compact_rows *rows, int32_t index, uint8_t *output, int32_t capacity)
{
    hls_packed_header header;
    uint8_t *layout, *body;
    if (!hls_packed_open(rows, &header, &layout, &body) || (uint32_t)index >= (uint32_t)header.count)
        return MPD_HLS_INVALID;
    const int32_t table = header.unit < 0 ? hls_packed_index_bytes(header.unit, header.count) : 0;
    return hls_packed_write_open(header, layout, body, table, NULL, NULL, index, output, capacity);
}

#endif
