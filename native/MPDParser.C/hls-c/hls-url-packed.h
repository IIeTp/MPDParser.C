#ifndef MPD_HLS_URL_PACKED_H
#define MPD_HLS_URL_PACKED_H

#include "hls-url-recipe.h"
#include "hls-url-storage.h"
#include "hls-url-base64url.h"
#include "../mpd-hls-compact.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-profile.h"
#include "../mpd-utf8.h"

enum {
    hls_packed_affixes = 1, hls_packed_numeric, hls_packed_token, hls_packed_token_reference
};
enum {
    hls_packed_hex_lower = 1, hls_packed_token_raw_tail = 2, hls_packed_base64url = 4,
    hls_packed_variable_token = 8, hls_packed_periodic_head = 16, hls_packed_split_left_literals = 32
};
enum { hls_packed_end8 = -1, hls_packed_end16 = -2, hls_packed_end32 = -4, hls_packed_block_rows = 32 };
enum { hls_owned_url_marker = -1, hls_packed_affix_bytes = 1280 };
enum {
    hls_packed_prefix_bytes = 128, hls_packed_prefix_slots = 3,
    hls_packed_prefix_size_bits = 9, hls_packed_prefix_size_mask = (1 << hls_packed_prefix_size_bits) - 1
};
enum {
    hls_packed_split_end_mask = (1 << 24) - 1, hls_packed_split_cycle_limit = 16,
    hls_packed_split_cycle_rejected = UINT8_MAX,
    hls_packed_split_cycle_last = hls_packed_end32 - hls_packed_split_cycle_limit
};
enum {
    hls_packed_split_left_slots = 4,
    hls_packed_split_left_sample = 48,
    hls_packed_split_left_table = hls_packed_split_left_slots + 1,
    hls_packed_split_left_mask = (1 << 6) - 1
};

typedef struct {
    int32_t mode, count, head, tail, unit, body;
    uint16_t token_suffix, token_flags, affix_token_bytes, affix_token_prefix, minimum_width;
    uint16_t periodic_prefix; // Period and alternate prefix layout size. Present only with the flag.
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
    uint16_t prefix_sizes[hls_packed_prefix_slots], prefix_remainder;
    unsigned prefix_periods;
    int32_t variable_first, variable_leftmost, variable_prefix;
    uint16_t variable_left_starts[hls_packed_split_left_slots];
    uint8_t variable_left_sizes[hls_packed_split_left_slots], variable_left_count;
    uint8_t variable_cycle, variable_phase;
    bool variable_seen;
    bool fixed, disabled, numeric_valid, token_raw, base64url, allow_wide, saw_wide;
} hls_packed_probe;

static_assert(mpd_url_numeric_bytes + hls_packed_split_cycle_limit * sizeof(uint32_t) +
    hls_packed_split_left_slots * hls_packed_split_left_sample <= hls_packed_affix_bytes,
    "Split cycles and prefixes use the short-URL probe's spare bytes");
static_assert(sizeof(hls_packed_header) == 36, "Packed URL record header");
static_assert(mpd_url_numeric_bytes + (hls_packed_prefix_slots - 1) * hls_packed_prefix_bytes <=
    hls_packed_affix_bytes, "Periodic prefixes use the short-URL probe's spare bytes");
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

#if defined(MPD_CORPUS_WORK)
[[gnu::noinline]]
#endif
static inline bool hls_packed_token_read(const uint8_t *text, int32_t size, int32_t *letter_case,
    uint8_t *output, bool base64url)
{
#if defined(MPD_CORPUS_WORK)
    if (output)
        mpd_profile_work(base64url ? "token.base64url.write" : "token.hex.write", size);
    else
        mpd_profile_work(base64url ? "token.base64url.probe" : "token.hex.probe", size);
    if (!base64url)
        mpd_profile_work(!*letter_case ? "token.hex.unknown" :
            *letter_case == 'a' ? "token.hex.lower" : "token.hex.upper", size);
#endif
    const bool accepted = base64url ? hls_url_base64url_read(text, size, output)
        : hls_packed_hex_read(text, size, letter_case, output);
#if defined(MPD_CORPUS_WORK)
    if (!accepted) {
        mpd_profile_work(base64url ? "token.base64url.rejected" : "token.hex.rejected", size);
    } else {
        mpd_profile_work(base64url ? "token.base64url.accepted" : "token.hex.accepted", size);
        mpd_profile_work(base64url ? "token.base64url.blocks" : "token.hex.blocks", size & ~15);
        mpd_profile_work(base64url ? "token.base64url.tail" : "token.hex.tail", size % 16);
        if (output)
            mpd_profile_work(base64url ? "token.base64url.stored" : "token.hex.stored",
                base64url ? size / 4 * 3 : size / 2);
    }
#endif
    return accepted;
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

static inline void hls_packed_learn_split_shape(hls_packed_probe *probe, int32_t row, uint32_t shape)
{
    const size_t slot = mpd_url_numeric_bytes + (size_t)row * sizeof shape;
    probe->first[slot] = (uint8_t)shape;
    probe->first[slot + 1] = (uint8_t)(shape >> 8);
    probe->first[slot + 2] = (uint8_t)(shape >> 16);
    probe->first[slot + 3] = (uint8_t)(shape >> 24);
}

static inline uint32_t hls_packed_split_shape(const hls_packed_probe *probe, int32_t row)
{
    const uint8_t *slot = probe->first + mpd_url_numeric_bytes + (size_t)row * sizeof(uint32_t);
    return (uint32_t)slot[0] | (uint32_t)slot[1] << 8 | (uint32_t)slot[2] << 16 | (uint32_t)slot[3] << 24;
}

static inline uint32_t hls_packed_make_split_shape(int32_t size, int32_t start)
{
    return (uint32_t)size << 16 | (uint32_t)start;
}

static inline size_t hls_packed_left_sample_offset(int32_t slot)
{
    return mpd_url_numeric_bytes + hls_packed_split_cycle_limit * sizeof(uint32_t) +
        (size_t)slot * hls_packed_split_left_sample;
}

static inline int32_t hls_packed_left_slot(const hls_packed_probe *probe, int32_t start)
{
    for (int32_t i = 0; i < probe->variable_left_count; ++i) {
        if (probe->variable_left_starts[i] == start)
            return i;
    }
    return probe->variable_left_count;
}

// Equal normalized split positions identify candidate left literals. Their
// common bytes are verified per slot, including rows before widths differed.
static inline void hls_packed_observe_left_literal(hls_packed_probe *probe, const uint8_t *url,
    int32_t omitted, int32_t start)
{
    if (probe->variable_left_count > hls_packed_split_left_slots)
        return;
    const int32_t slot = hls_packed_left_slot(probe, start);
    if (slot == probe->variable_left_count) {
        if (slot < hls_packed_split_left_slots) {
            uint8_t *sample = probe->first + hls_packed_left_sample_offset(slot);
            const int32_t size = start < hls_packed_split_left_sample ? start : hls_packed_split_left_sample;
            const int32_t common = omitted < size ? omitted : size;
            __builtin_memcpy(sample, probe->first, (size_t)common);
            if (size > omitted)
                __builtin_memcpy(sample + omitted, url, (size_t)(size - omitted));
            probe->variable_left_starts[slot] = (uint16_t)start;
            probe->variable_left_sizes[slot] = (uint8_t)size;
        }
        ++probe->variable_left_count;
        return;
    }
    const int32_t size = probe->variable_left_sizes[slot];
    const int32_t shared = probe->head;
    if (size > shared) {
        const uint8_t *sample = probe->first + hls_packed_left_sample_offset(slot);
        probe->variable_left_sizes[slot] = (uint8_t)(shared +
            mpd_matching_prefix(sample + shared, url + shared - omitted, (size_t)(size - shared)));
    }
}

// The first repeated shape proposes a period. Each later row must agree.
static inline void hls_packed_observe_split_shape(hls_packed_probe *probe, const uint8_t *url,
    int32_t omitted, int32_t size, int32_t start)
{
    const int32_t row = probe->count - 1;
    const uint32_t shape = hls_packed_make_split_shape(size, start);
    if (probe->variable_cycle == hls_packed_split_cycle_rejected)
        return;
    if (probe->variable_cycle) {
        const int32_t phase = probe->variable_phase;
        if (shape != hls_packed_split_shape(probe, phase)) {
            probe->variable_cycle = hls_packed_split_cycle_rejected;
        } else {
            probe->variable_phase = (uint8_t)(phase + 1 == probe->variable_cycle ? 0 : phase + 1);
        }
    } else if (probe->variable_seen && row <= hls_packed_split_cycle_limit && shape == hls_packed_split_shape(probe, 0)) {
        probe->variable_cycle = (uint8_t)row;
        probe->variable_phase = row == 1 ? 0 : 1;
    } else if (row < hls_packed_split_cycle_limit) {
        hls_packed_learn_split_shape(probe, row, shape);
    } else {
        probe->variable_cycle = hls_packed_split_cycle_rejected;
    }
    if (probe->variable_cycle != hls_packed_split_cycle_rejected)
        hls_packed_observe_left_literal(probe, url, omitted, start);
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
    const int32_t token_end = offset + width;
    if (probe->base64url && width >= 64 && offset > 0 && first[offset - 1] == '=' &&
        (token_end == size || first[token_end] == '&' || first[token_end] == '#')) {
        probe->variable_first = offset;
        hls_packed_learn_split_shape(probe, 0, hls_packed_make_split_shape(size, offset));
        hls_packed_observe_left_literal(probe, first, 0, offset);
    }
    probe->token_raw = width + probe->token_suffix <= probe->first_raw_suffix;
    uint8_t without_token[mpd_url_numeric_bytes];
    __builtin_memcpy(without_token, first, (size_t)offset);
    __builtin_memcpy(without_token + offset, first + offset + width, (size_t)probe->token_suffix);
    probe->numeric_valid = mpd_url_numeric_first(&probe->numeric, without_token, (size_t)(size - width));
}

static inline uint8_t *hls_packed_prefix_slot(hls_packed_probe *probe, int32_t phase)
{
    return phase ? probe->first + mpd_url_numeric_bytes + (phase - 1) * hls_packed_prefix_bytes : probe->first;
}

static uint16_t hls_packed_train_prefix(hls_packed_probe *probe, const uint8_t *url, int32_t size,
    int32_t omitted, int32_t phase)
{
    const int32_t maximum = hls_packed_prefix_bytes - omitted;
    if (maximum < 0)
        return 0;
    const int32_t limit = size - omitted <= maximum ? size - omitted : maximum + 1;
    int32_t prefix = 0;
    while (prefix < limit && !mpd_url_numeric_digit(url[prefix]))
        ++prefix;
    if (prefix == limit || size - omitted - prefix != probe->prefix_remainder)
        return 0;
    uint8_t *slot = hls_packed_prefix_slot(probe, phase);
    __builtin_memcpy(slot, probe->first, (size_t)omitted);
    __builtin_memcpy(slot + omitted, url, (size_t)prefix);
    return probe->prefix_sizes[phase] = (uint16_t)(omitted + prefix);
}

[[gnu::noinline]] static void hls_packed_start_periodic_prefix(hls_packed_probe *probe,
    const uint8_t *url, int32_t size, int32_t omitted)
{
    const uint16_t first = probe->numeric.literal_lengths[0];
    if (!probe->numeric_valid || !first || first > hls_packed_prefix_bytes || first < omitted ||
        (first <= size && hls_equal_bytes(probe->first + omitted, url, first - omitted)))
        return;
    probe->prefix_sizes[0] = first;
    probe->prefix_remainder = (uint16_t)(probe->first_size - first);
    if (hls_packed_train_prefix(probe, url, size, omitted, 1))
        probe->prefix_periods = (1u << 2) | (1u << 3);
}

static inline bool hls_packed_check_periodic_prefix(hls_packed_probe *probe, const uint8_t *url,
    int32_t prefix, int32_t omitted, int32_t phase)
{
    return prefix >= omitted && probe->prefix_sizes[phase] == prefix &&
        hls_equal_bytes(hls_packed_prefix_slot(probe, phase) + omitted, url, prefix - omitted);
}

static inline void hls_packed_observe_periodic_prefix(hls_packed_probe *probe, const uint8_t *url,
    int32_t size, int32_t omitted)
{
    const uint32_t row = (uint32_t)probe->count - 1;
    const int32_t prefix = size - probe->prefix_remainder;
    if (probe->prefix_periods & (1u << 2)) {
        const int32_t phase = (int32_t)(row & 1u);
        if (!hls_packed_check_periodic_prefix(probe, url, prefix, omitted, phase))
            probe->prefix_periods &= ~(1u << 2);
    }
    if (probe->prefix_periods & (1u << 3)) {
        const int32_t phase = (int32_t)(row % 3u);
        if (row == 2)
            hls_packed_train_prefix(probe, url, size, omitted, phase);
        if (!hls_packed_check_periodic_prefix(probe, url, prefix, omitted, phase))
            probe->prefix_periods &= ~(1u << 3);
    }
}

static inline int32_t hls_packed_periodic_prefix_bytes(const hls_packed_header *header)
{
    return header->token_flags & hls_packed_periodic_head ? header->periodic_prefix & hls_packed_prefix_size_mask : 0;
}

static inline int32_t hls_packed_periodic_prefix_period(const hls_packed_header *header)
{
    return header->periodic_prefix >> hls_packed_prefix_size_bits;
}

static inline int32_t hls_packed_variable_begin(const uint8_t *url, int32_t begin, int32_t end)
{
#if defined(__SSE2__)
    const __m128i delimiter = _mm_set1_epi8('=');
    for (; end - begin >= 16; end -= 16) {
        const __m128i block = _mm_loadu_si128((const __m128i_u *)(url + end - 16));
        const unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(block, delimiter));
        if (mask)
            return (end - 16) + (32 - __builtin_clz(mask));
    }
#else
    for (; end - begin >= 8; end -= 8) {
        uint64_t word;
        __builtin_memcpy(&word, url + end - 8, sizeof word);
        word ^= UINT64_C(0x3d3d3d3d3d3d3d3d);
        if ((word - UINT64_C(0x0101010101010101)) & ~word & UINT64_C(0x8080808080808080))
            break;
    }
#endif
    while (end > begin && url[end - 1] != '=')
        --end;
    return end;
}

[[gnu::noinline]] static void hls_packed_observe_variable(hls_packed_probe *probe, const uint8_t *url,
    int32_t end, int32_t omitted_head)
{
    const int32_t size = omitted_head + end + probe->token_width + probe->token_suffix;
    int32_t start = 0;
    if (probe->variable_cycle > 0 && probe->variable_cycle <= hls_packed_split_cycle_limit) {
        const uint32_t expected = hls_packed_split_shape(probe, probe->variable_phase);
        const int32_t offset = (int32_t)(uint16_t)expected - omitted_head;
        // The intermediate bytes are retained verbatim. With the proven
        // geometry the same '=' suffices, even if another appears later.
        if (size == (int32_t)(expected >> 16) && offset > 0 && offset <= end && url[offset - 1] == '=')
            start = offset;
    }
    if (!start)
        start = hls_packed_variable_begin(url, 0, end);
    if (start <= 0) {
        probe->variable_first = 0;
        return;
    }

    if (!probe->variable_seen) {
        // The fixed token reached its field delimiter in all earlier rows.
        probe->variable_seen = true;
        probe->variable_prefix = probe->token_prefix;
        probe->variable_leftmost = probe->shortest - probe->token_width - probe->token_suffix;
        if (probe->variable_leftmost < 0)
            probe->variable_leftmost = 0;
    }
    const int32_t offset = omitted_head + start;
    hls_packed_observe_split_shape(probe, url, omitted_head, size, offset);
    if (offset < probe->variable_leftmost)
        probe->variable_leftmost = offset;
    const int32_t limit = probe->variable_prefix < start ? probe->variable_prefix : start;
    const uint8_t *prior_literal = probe->first + probe->variable_first - limit;
    probe->variable_prefix = mpd_bytes_equal(prior_literal, url + start - limit, (size_t)limit) ? limit :
        (int32_t)mpd_matching_suffix(prior_literal + limit, url + start, (size_t)limit);
    if (probe->variable_prefix <= 1)
        probe->variable_first = 0;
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
        probe->token_width = probe->variable_first = 0;
        probe->prefix_periods = 0;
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

    const int32_t width = probe->token_width;
    if (width != 0) {
        const int32_t suffix = width + probe->token_suffix, offset = available - suffix;
        if (offset <= 0 || !hls_packed_token_read(url + offset, width, &probe->hex_case, NULL, probe->base64url)) {
            probe->token_width = probe->variable_first = 0;
            probe->prefix_periods = 0;
            probe->numeric_valid = false;
            return 0;
        }
        if (probe->variable_first) {
            if (probe->variable_seen || url[offset - 1] != '=') {
                if (probe->tail < probe->token_suffix)
                    probe->variable_first = 0;
                else
                    hls_packed_observe_variable(probe, url, offset, omitted_head);
            } else if (probe->count <= hls_packed_split_cycle_limit + 1) {
                hls_packed_observe_split_shape(probe, url, omitted_head, size, offset + omitted_head);
            }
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
    if (probe->numeric_valid) {
        if (!mpd_url_numeric_next(&probe->numeric, url, (size_t)size)) {
            if (probe->count == 2 && probe->token_width && !probe->base64url)
                hls_packed_start_periodic_prefix(probe, url, size + probe->token_width, omitted_head);
            probe->numeric_valid = false;
        }
    } else if (probe->prefix_periods) {
        hls_packed_observe_periodic_prefix(probe, url, size, omitted_head);
    }
    return 0;
}

static inline int32_t hls_packed_split_period(int32_t unit)
{
    return unit < hls_packed_end32 ? hls_packed_end32 - unit : 0;
}

static inline int32_t hls_packed_header_size(const hls_packed_header *header)
{
    if (header->count <= 0 || header->head < 0 || header->tail < 0 || header->body < 0)
        return -1;
    if (header->mode == hls_packed_affixes) {
        int32_t prefixes = 0;
        if (header->token_flags & hls_packed_periodic_head) {
            const int32_t period = hls_packed_periodic_prefix_period(header);
            prefixes = hls_packed_periodic_prefix_bytes(header);
            if (header->head <= 0 || header->head > hls_packed_prefix_bytes ||
                header->unit < 0 || !header->affix_token_bytes ||
                (header->token_flags & hls_packed_base64url) || (period != 2 && period != 3) ||
                prefixes < ((int32_t)sizeof(uint16_t) + 1) * (period - 1) ||
                prefixes > ((int32_t)sizeof(uint16_t) + hls_packed_prefix_bytes) * (period - 1))
                return -1;
        }
        const bool variable = (header->token_flags & hls_packed_variable_token) != 0;
        const int32_t maximum = header->affix_token_bytes ? mpd_url_numeric_bytes : hls_packed_affix_bytes;
        if (variable) {
            if ((header->token_flags & ~hls_packed_split_left_literals) !=
                (hls_packed_variable_token | hls_packed_base64url) ||
                !header->affix_token_bytes || header->affix_token_prefix <= 1 ||
                header->token_suffix != header->tail || header->unit > hls_packed_end32 ||
                header->unit < hls_packed_split_cycle_last)
                return -1;
            prefixes = hls_packed_split_period(header->unit) * (int32_t)sizeof(uint32_t);
            if (header->token_flags & hls_packed_split_left_literals) {
                if (!prefixes || header->head > hls_packed_split_left_sample ||
                    header->periodic_prefix <= hls_packed_split_left_table ||
                    header->periodic_prefix > hls_packed_split_left_table +
                        hls_packed_split_left_slots * hls_packed_split_left_sample)
                    return -1;
                prefixes += header->periodic_prefix;
            }
        }
        if ((!variable && (header->token_flags & hls_packed_split_left_literals)) ||
            header->head > maximum || header->tail > maximum - header->head ||
            header->affix_token_prefix > maximum - header->head - header->tail ||
            (header->affix_token_bytes == 0 && header->affix_token_prefix != 0) ||
            header->unit > mpd_url_numeric_bytes ||
            header->unit > maximum - header->head - header->tail - header->affix_token_prefix ||
            (header->token_flags & ~(hls_packed_hex_lower | hls_packed_base64url |
                hls_packed_variable_token | hls_packed_periodic_head | hls_packed_split_left_literals)) ||
            (header->affix_token_bytes != 0 && (!hls_packed_valid_token(header->affix_token_bytes, header->token_flags) ||
                header->token_suffix < header->tail || header->token_suffix > mpd_url_numeric_bytes)) ||
            (header->unit < hls_packed_end16 && header->unit != hls_packed_end32 && !variable) ||
            (header->unit == hls_packed_end8 ? header->minimum_width > mpd_url_numeric_bytes : header->minimum_width != 0))
            return -1;
        return (int32_t)sizeof *header + header->head + header->tail + header->affix_token_prefix + prefixes;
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
    if (unit < hls_packed_end32)
        return 0;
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
        ((header->token_flags & hls_packed_variable_token) && header->body - minimum > hls_packed_split_end_mask) ||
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

static void hls_packed_choose_periodic_affixes(const hls_packed_probe *probe, int32_t token_bytes, unsigned flags,
    hls_packed_header *best, int64_t *best_size)
{
    const int32_t period = __builtin_ctz(probe->prefix_periods);
    const int32_t token_width = hls_packed_token_width(token_bytes, flags);
    const int32_t before = probe->prefix_remainder - probe->token_suffix - token_width;
    if (before < 0)
        return;
    const int32_t token_prefix = probe->token_prefix < before ? probe->token_prefix : before;
    const int32_t tail = probe->tail < probe->token_suffix ? probe->tail : probe->token_suffix;
    const int32_t unit = probe->prefix_remainder - (token_width - token_bytes) - tail - token_prefix;
    int32_t body;
    if (ckd_mul(&body, unit, probe->count))
        return;
    int32_t prefixes = (period - 1) * (int32_t)sizeof(uint16_t);
    for (int32_t phase = 1; phase < period; ++phase)
        prefixes += probe->prefix_sizes[phase];
    const hls_packed_header affixes = {
        .mode = hls_packed_affixes, .count = probe->count, .head = probe->prefix_sizes[0], .tail = tail,
        .unit = unit, .body = body, .token_suffix = probe->token_suffix,
        .token_flags = flags | hls_packed_periodic_head, .affix_token_bytes = token_bytes, .affix_token_prefix = token_prefix,
        .periodic_prefix = (uint16_t)((period << hls_packed_prefix_size_bits) | prefixes)
    };
    const int32_t layout = hls_packed_header_size(&affixes);
    const int32_t bytes = hls_packed_storage_size(&affixes, layout);
    if (bytes >= 0 && bytes < *best_size && layout <= MPD_HLS_PACKED_URL_HEADER_BYTES) {
        *best = affixes;
        *best_size = bytes;
    }
}

static inline int32_t hls_packed_split_cycle_length(uint32_t row)
{
    return (int32_t)(uint8_t)(row >> 16);
}

static inline int32_t hls_packed_split_cycle_end(uint32_t row)
{
    return (int32_t)(uint16_t)row;
}

static inline int32_t hls_packed_split_left(uint32_t row)
{
    return (int32_t)(row >> 24);
}

static inline int32_t hls_packed_split_shape_size(uint32_t shape)
{
    return (int32_t)(shape >> 16);
}

static inline int32_t hls_packed_split_shape_start(uint32_t shape)
{
    return (int32_t)(uint16_t)shape;
}

static bool hls_packed_fit_split_cycle(const hls_packed_probe *probe, int32_t period, int32_t prefix,
    int32_t removed, int32_t token_bytes, int64_t body)
{
    if (period <= 0 || period > hls_packed_split_cycle_limit || probe->count < 3 * period)
        return false;
    int32_t cycle_bytes = 0, ending_bytes = 0;
    const int32_t remaining = probe->count % period;
    for (int32_t phase = 0; phase < period; ++phase) {
        const uint32_t shape = hls_packed_split_shape(probe, phase);
        const int32_t length = hls_packed_split_shape_size(shape) - removed;
        const int32_t split = hls_packed_split_shape_start(shape) - prefix;
        if (length < token_bytes || length > UINT8_MAX || split < 0 || split > length - token_bytes)
            return false;
        cycle_bytes += length;
        if (phase < remaining)
            ending_bytes += length;
    }
    return body == (int64_t)cycle_bytes * (probe->count / period) + ending_bytes;
}

static inline int32_t hls_packed_left_literal_size(const hls_packed_probe *probe,
    int32_t slot, const hls_packed_header *header)
{
    const int32_t start = probe->variable_left_starts[slot];
    const int32_t inner = start - header->affix_token_prefix;
    const int32_t found = probe->variable_left_sizes[slot];
    const int32_t end = inner < found ? inner : found;
    return end > header->head ? end - header->head : 0;
}

static void hls_packed_choose_split_left(const hls_packed_probe *probe,
    int32_t period, hls_packed_header *header)
{
    const int32_t buckets = probe->variable_left_count;
    if (buckets == 0 || buckets > hls_packed_split_left_slots || header->head > hls_packed_split_left_sample)
        return;
    const int32_t inner = header->head + header->affix_token_prefix;
    int32_t extra = hls_packed_split_left_table;
    for (int32_t i = 0; i < buckets; ++i)
        extra += header->head + hls_packed_left_literal_size(probe, i, header);
    int64_t savings = 0;
    for (int32_t phase = 0; phase < period; ++phase) {
        const int32_t start = hls_packed_split_shape_start(hls_packed_split_shape(probe, phase));
        const int32_t slot = hls_packed_left_slot(probe, start);
        if (slot == buckets)
            return;
        const int32_t literal = hls_packed_left_literal_size(probe, slot, header);
        if ((unsigned)(start - inner - literal) > hls_packed_split_left_mask)
            return;
        savings += (int64_t)literal * (header->count / period + (phase < header->count % period));
    }
    if (savings - extra < 64 || savings >= header->body)
        return;
    header->body -= (int32_t)savings;
    header->periodic_prefix = (uint16_t)extra;
    header->token_flags |= hls_packed_split_left_literals;
}

[[gnu::noinline]] static void hls_packed_choose_variable(const hls_packed_probe *probe,
    hls_packed_header *best, int64_t *best_size)
{
    const int32_t tail = probe->token_suffix;
    const int32_t token_bytes = hls_packed_token_bytes(probe);
    if (!probe->variable_first || !probe->variable_seen || !token_bytes || probe->tail < tail)
        return;
    const int32_t head = probe->head < probe->variable_leftmost ? probe->head : probe->variable_leftmost;
    const int32_t prefix_limit = probe->variable_leftmost - head;
    const int32_t prefix = probe->variable_prefix < prefix_limit ? probe->variable_prefix : prefix_limit;
    // The split is within the raw core, including rows seen before widths differed.
    const int32_t longest_core = probe->longest - head - tail - prefix - probe->token_width;
    if (prefix <= 1 || longest_core > UINT8_MAX)
        return;
    // Each end entry carries the split offset in its high byte.
    const int64_t core = probe->bytes -
        (int64_t)(head + tail + prefix + probe->token_width - token_bytes) * probe->count;
    int32_t body;
    if (core <= 0 || core > hls_packed_split_end_mask || ckd_add(&body, core, (int64_t)sizeof(int32_t) * probe->count))
        return;
    hls_packed_header variable = {
        .mode = hls_packed_affixes, .count = probe->count, .head = head, .tail = tail, .unit = hls_packed_end32,
        .body = body, .token_suffix = tail, .token_flags = hls_packed_variable_token | hls_packed_base64url,
        .affix_token_bytes = token_bytes, .affix_token_prefix = prefix
    };
    const int32_t period = probe->variable_cycle;
    if (hls_packed_fit_split_cycle(probe, period, head + prefix,
        head + tail + prefix + probe->token_width - token_bytes, token_bytes, core)) {
        variable.unit -= period;
        variable.body = (int32_t)core;
        hls_packed_choose_split_left(probe, period, &variable);
    }
    const int32_t bytes = hls_packed_min_size(&variable);
    if (bytes >= 0 && bytes < *best_size) {
        *best = variable;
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
    if (token_bytes) {
        hls_packed_choose_affixes(probe, token_bytes, token_flags, &best, &best_size);
        if (probe->prefix_periods)
            hls_packed_choose_periodic_affixes(probe, token_bytes, token_flags, &best, &best_size);
        else if (probe->variable_seen)
            hls_packed_choose_variable(probe, &best, &best_size);
    }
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
        if (best.affix_token_prefix) {
            const int32_t token = best.token_flags & hls_packed_variable_token ? probe->variable_first :
                probe->first_size - best.token_suffix - hls_packed_token_width(best.affix_token_bytes, best.token_flags);
            __builtin_memcpy(layout + best.head + best.tail,
                probe->first + token - best.affix_token_prefix, (size_t)best.affix_token_prefix);
        }
        const int32_t cycle = hls_packed_split_period(best.unit);
        if (cycle) {
            uint8_t *table = layout + best.head + best.tail + best.affix_token_prefix;
            const bool left = (best.token_flags & hls_packed_split_left_literals) != 0;
            if (left) {
                uint8_t *literals = table + hls_packed_split_left_table;
                int32_t used = 0;
                for (int32_t i = 0; i < hls_packed_split_left_slots; ++i) {
                    table[i] = (uint8_t)used;
                    if (i < probe->variable_left_count) {
                        const int32_t size = best.head + hls_packed_left_literal_size(probe, i, &best);
                        __builtin_memcpy(literals + used, probe->first + hls_packed_left_sample_offset(i), (size_t)size);
                        used += size;
                    }
                }
                table[hls_packed_split_left_slots] = (uint8_t)used;
                table += best.periodic_prefix;
            }
            const int32_t width = hls_packed_token_width(best.affix_token_bytes, best.token_flags);
            const int32_t prefix = best.head + best.affix_token_prefix;
            const int32_t removed = prefix + best.tail + width - best.affix_token_bytes;
            int32_t end = 0;
            for (int32_t phase = 0; phase < cycle; ++phase) {
                const uint32_t shape = hls_packed_split_shape(probe, phase);
                const int32_t start = hls_packed_split_shape_start(shape);
                int32_t length = hls_packed_split_shape_size(shape) - removed;
                int32_t position = start - prefix;
                if (left) {
                    const int32_t slot = hls_packed_left_slot(probe, start);
                    const int32_t literal = hls_packed_left_literal_size(probe, slot, &best);
                    length -= literal;
                    position = (position - literal) | slot << 6;
                }
                end += length;
                // Cumulative end for point reads, length and split for visits.
                const uint32_t record = (uint32_t)end | (uint32_t)length << 16 | (uint32_t)position << 24;
                __builtin_memcpy(table + (size_t)phase * sizeof record, &record, sizeof record);
            }
        } else if (best.token_flags & hls_packed_periodic_head) {
            const int32_t period = hls_packed_periodic_prefix_period(&best);
            uint8_t *sizes = layout + best.head + best.tail + best.affix_token_prefix;
            uint8_t *prefix = sizes + (period - 1) * sizeof(uint16_t);
            for (int32_t phase = 1; phase < period; ++phase) {
                const uint16_t length = probe->prefix_sizes[phase];
                __builtin_memcpy(sizes, &length, sizeof length);
                __builtin_memcpy(prefix, hls_packed_prefix_slot(probe, phase), length);
                sizes += sizeof length;
                prefix += length;
            }
        }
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

static inline uint32_t hls_packed_split_record(const uint8_t *body, int32_t index)
{
    uint32_t record;
    __builtin_memcpy(&record, body + (size_t)index * sizeof record, sizeof record);
    return record;
}

static inline uint32_t hls_packed_cycle_record(const uint8_t *body, int32_t period, int32_t phase)
{
    return hls_packed_split_record(body - (size_t)period * sizeof(uint32_t), phase);
}

static inline int32_t hls_packed_next_split_phase(int32_t phase, int32_t period)
{
    return phase + 1 == period ? 0 : phase + 1;
}

// A sequential split reader carries the next phase above its 24-bit offset.
static inline int32_t hls_packed_split_cycle_position(const uint8_t *body, int32_t period, int32_t index)
{
    const int32_t phase = index % period;
    const int32_t full = hls_packed_split_cycle_end(hls_packed_cycle_record(body, period, period - 1));
    const int32_t partial = hls_packed_split_cycle_end(hls_packed_cycle_record(body, period, phase));
    const int64_t end = (int64_t)(index / period) * full + partial;
    if (end > hls_packed_split_end_mask)
        return -1;
    return (int32_t)end | hls_packed_next_split_phase(phase, period) << 24;
}

static inline int32_t hls_packed_get_end(const uint8_t *body, const hls_packed_header *header, int32_t index)
{
    if (index < 0)
        return 0;
    if (header->token_flags & hls_packed_variable_token) {
        const int32_t period = hls_packed_split_period(header->unit);
        if (period)
            return hls_packed_split_cycle_position(body, period, index);
        return (int32_t)(hls_packed_split_record(body, index) & hls_packed_split_end_mask);
    }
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

static inline int32_t hls_packed_affix_head(const hls_packed_header *header, const uint8_t *layout,
    int32_t index, const uint8_t **head)
{
    *head = layout;
    if (!(header->token_flags & hls_packed_periodic_head))
        return header->head;
    const uint32_t row = (uint32_t)index;
    const int32_t period = hls_packed_periodic_prefix_period(header);
    const uint32_t phase = period == 2 ? row & 1u : row % 3u;
    if (!phase)
        return header->head;
    const uint8_t *sizes = layout + header->head + header->tail + header->affix_token_prefix;
    const int32_t table = (period - 1) * (int32_t)sizeof(uint16_t);
    uint16_t prefix, first = 0;
    __builtin_memcpy(&prefix, sizes + (phase - 1) * sizeof(uint16_t), sizeof prefix);
    if (phase > 1)
        __builtin_memcpy(&first, sizes, sizeof first);
    if (!prefix || prefix > hls_packed_prefix_bytes || (phase > 1 && (!first || first > hls_packed_prefix_bytes)) ||
        first + prefix > hls_packed_periodic_prefix_bytes(header) - table)
        return -1;
    *head = sizes + table + first;
    return prefix;
}

static inline int32_t hls_packed_split_left_literal(const hls_packed_header *header,
    const uint8_t *layout, int32_t *left, const uint8_t **literal)
{
    const int32_t slot = *left >> 6;
    const uint8_t *table = layout + header->head + header->tail + header->affix_token_prefix;
    const int32_t start = table[slot], end = table[slot + 1];
    if ((unsigned)(end - start - header->head) > (unsigned)(hls_packed_split_left_sample - header->head) ||
        end > header->periodic_prefix - hls_packed_split_left_table)
        return -1;
    *left &= hls_packed_split_left_mask;
    *literal = table + hls_packed_split_left_table + start;
    return end - start;
}

[[gnu::noinline]] static int32_t hls_packed_store_variable(hls_packed_view *view, int32_t index,
    const uint8_t *url, int32_t size, int32_t head)
{
    mpd_profile_work("split.input", size);
    const hls_packed_header header = view->header;
    const int32_t token_end = size - header.tail;
    const int32_t packed = header.affix_token_bytes;
    const int32_t width = packed / 3 * 4;
    const int32_t fixed = token_end - width;
    const int32_t literal = header.affix_token_prefix;
    if (fixed < head + literal)
        return MPD_HLS_INVALID;
    const int32_t period = hls_packed_split_period(header.unit);
    int32_t left, expected = 0;
    if (period) {
        const uint32_t record = hls_packed_cycle_record(view->body, period, view->anchor);
        left = hls_packed_split_left(record);
        if (header.token_flags & hls_packed_split_left_literals) {
            const uint8_t *prefix;
            const int32_t total = hls_packed_split_left_literal(&header, view->layout, &left, &prefix);
            const int32_t bytes = total - header.head;
            if (bytes < 0 || bytes > fixed - head - literal ||
                !hls_equal_bytes(url + head, prefix + header.head, bytes))
                return MPD_HLS_INVALID;
            head += bytes;
        }
        expected = hls_packed_split_cycle_length(record);
        view->anchor = hls_packed_next_split_phase(view->anchor, period);
    } else {
        left = hls_packed_variable_begin(url, head, fixed) - literal - head;
    }
    const int32_t core = fixed - head - literal;
    const int32_t stored = core + packed;
    const int32_t start = view->end;
    if ((period && stored != expected) || stored > header.body - view->index_bytes - start ||
        stored > hls_packed_split_end_mask - start)
        return MPD_HLS_INVALID;
    const int32_t split = head + left;
    if ((uint32_t)left > UINT8_MAX || left > core ||
        !hls_equal_bytes(url + split, view->layout + header.head + header.tail, literal))
        return MPD_HLS_INVALID;
    view->end = start + stored;
    if (!period) {
        const uint32_t record = (uint32_t)view->end | (uint32_t)left << 24;
        __builtin_memcpy(view->body + (size_t)index * sizeof record, &record, sizeof record);
    }
    uint8_t *destination = view->body + view->index_bytes + start;
    mpd_profile_work("split.token", width);
    if (!hls_url_base64url_read(url + fixed, width, destination + core))
        return MPD_HLS_INVALID;
#if defined(MPD_CORPUS_WORK)
    // This layout writes Base64URL directly, bypassing hls_packed_token_read.
    mpd_profile_work(!period ? "split.indexed" :
        header.token_flags & hls_packed_split_left_literals ? "split.table" : "split.cycle", size);
    mpd_profile_work("split.head", head);
    mpd_profile_work("split.literal", literal);
    mpd_profile_work("split.tail", header.tail);
    mpd_profile_work("split.packed", packed);
    mpd_profile_work("split.blocks", width & ~15);
    mpd_profile_work("split.remainder", width % 16);
    mpd_profile_work("split.body", stored);
    mpd_profile_work(!left ? "split.left_empty" : left <= 8 ? "split.left_short" : "split.left_long", left);
    const int32_t right = core - left;
    mpd_profile_work(!right ? "split.right_empty" : right <= 8 ? "split.right_short" : "split.right_long", right);
#endif
    __builtin_memcpy(destination, url + head, (size_t)left);
    __builtin_memcpy(destination + left, url + split + literal, (size_t)(core - left));
    return 0;
}

static inline int32_t hls_packed_store(hls_packed_view *view, int32_t index, const uint8_t *url, int32_t size)
{
    const hls_packed_header header = view->header;
    uint8_t *body = view->body;
    if ((uint32_t)index >= (uint32_t)header.count)
        return MPD_HLS_INVALID;
    if (header.mode == hls_packed_affixes) {
        const uint8_t *layout = view->layout;
        const int32_t omitted_head = size < 0 ? view->shared_head : 0;
        const uint8_t *leading;
        const int32_t head = hls_packed_affix_head(&header, layout, index, &leading) - omitted_head;
        if (size < 0)
            size = ~size;
        if (head < 0 || size < head + header.tail ||
            (leading != layout && omitted_head && !hls_equal_bytes(leading, layout, omitted_head)) ||
            !hls_equal_bytes(url, leading + omitted_head, head) ||
            !hls_equal_bytes(url + size - header.tail, layout + header.head, header.tail))
            return MPD_HLS_INVALID;
        if (header.token_flags & hls_packed_variable_token)
            return hls_packed_store_variable(view, index, url, size, head);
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

static inline void hls_packed_copy_split_prefix(uint8_t *output, const uint8_t *prefix, int32_t size)
{
    if (size >= 16 && size <= hls_packed_split_left_sample) {
        if (size >= 32) {
            __builtin_memcpy(output, prefix, 32);
            if (size == 32)
                return;
        } else {
            __builtin_memcpy(output, prefix, 16);
            if (size == 16)
                return;
        }
        __builtin_memcpy(output + size - 16, prefix + size - 16, 16);
    } else {
        __builtin_memcpy(output, prefix, (size_t)size);
    }
}

[[gnu::noinline]] static int32_t hls_packed_write_variable(const hls_packed_header *header, const uint8_t *layout,
    const uint8_t *stored, int32_t count, int32_t left, uint8_t *output, int32_t capacity)
{
    const int32_t packed = header->affix_token_bytes;
    if (count < packed || count > mpd_url_numeric_bytes)
        return MPD_HLS_INVALID;
    const int32_t core = count - packed;
    const int32_t literal = header->affix_token_prefix;
    const uint8_t *prefix = layout;
    int32_t prefix_bytes = header->head;
    if (header->token_flags & hls_packed_split_left_literals) {
        prefix_bytes = hls_packed_split_left_literal(header, layout, &left, &prefix);
        if (prefix_bytes < 0)
            return MPD_HLS_INVALID;
    }
    const int32_t size = prefix_bytes + core + literal + packed / 3 * 4 + header->tail;
    if (left > core || size > mpd_url_numeric_bytes)
        return MPD_HLS_INVALID;
    if (!output)
        return size;
    if (size > capacity)
        return MPD_HLS_CAPACITY;
    hls_packed_copy_split_prefix(output, prefix, prefix_bytes);
    uint8_t *middle = output + prefix_bytes;
    if (left == 5) {
        uint32_t first;
        const uint8_t last = stored[4];
        __builtin_memcpy(&first, stored, sizeof first);
        __builtin_memcpy(middle, &first, sizeof first);
        middle[4] = last;
    } else {
        __builtin_memcpy(middle, stored, (size_t)left);
    }
    __builtin_memcpy(middle + left, layout + header->head + header->tail, (size_t)literal);
    __builtin_memcpy(middle + left + literal, stored + left, (size_t)(core - left));
    hls_url_base64url_write(middle + core + literal, stored + core, packed);
    __builtin_memcpy(output + size - header->tail, layout + header->head, (size_t)header->tail);
    return size;
}

static inline int32_t hls_packed_write_open(hls_packed_header header, const uint8_t *layout, const uint8_t *body,
    int32_t table, const hls_packed_read_fields *fields, int32_t *previous_end, int32_t index,
    uint8_t *output, int32_t capacity)
{
    if (header.mode == hls_packed_affixes) {
        if (header.token_flags & hls_packed_variable_token) {
            const int32_t prior = previous_end ? *previous_end : hls_packed_get_end(body, &header, index - 1);
            const int32_t period = hls_packed_split_period(header.unit);
            if (prior < 0)
                return MPD_HLS_INVALID;
            int32_t start = prior, end, position;
            uint32_t record;
            if (period) {
                const int32_t phase = prior >> 24;
                if (phase >= period)
                    return MPD_HLS_INVALID;
                start = prior & hls_packed_split_end_mask;
                record = hls_packed_cycle_record(body, period, phase);
                end = start + hls_packed_split_cycle_length(record);
                position = end | hls_packed_next_split_phase(phase, period) << 24;
            } else {
                record = hls_packed_split_record(body, index);
                position = end = (int32_t)(record & hls_packed_split_end_mask);
            }
            if (end < start || end > header.body - table)
                return MPD_HLS_INVALID;
            if (previous_end)
                *previous_end = position;
            return hls_packed_write_variable(&header, layout, body + table + start, end - start,
                hls_packed_split_left(record), output, capacity);
        }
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
        const uint8_t *leading;
        const int32_t head = hls_packed_affix_head(&header, layout, index, &leading);
        if (head < 0 || core > mpd_url_numeric_bytes ||
            core > maximum - head - header.tail - (token_width - token_bytes) - token_prefix ||
            (token_bytes && token_offset < 0))
            return MPD_HLS_INVALID;
        const int32_t size = head + core + header.tail + (token_width - token_bytes) + token_prefix;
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
        __builtin_memcpy(output, leading, (size_t)head);
        uint8_t *destination = output + head;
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
