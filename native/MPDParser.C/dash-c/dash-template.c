#include "dash-template-internal.h"
#include "../mpd-bytes.h"
#include "../mpd-dash-compact.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-utf8.h"

static_assert(sizeof(mpd_dash_template_part) == 16 && offsetof(mpd_dash_template_part, start) == 0 &&
    offsetof(mpd_dash_template_part, length) == 4 && offsetof(mpd_dash_template_part, kind) == 8 &&
    offsetof(mpd_dash_template_part, width) == 12, "DASH template part ABI");
static_assert(sizeof(mpd_dash_segment_values) == 16 && offsetof(mpd_dash_segment_values, number) == 0 &&
    offsetof(mpd_dash_segment_values, time) == 8, "DASH segment values ABI");
static_assert(sizeof(mpd_dash_render_request) == 64 && offsetof(mpd_dash_render_request, source) == 0 &&
    offsetof(mpd_dash_render_request, representation) == 8 && offsetof(mpd_dash_render_request, parts) == 16 &&
    offsetof(mpd_dash_render_request, number) == 24 && offsetof(mpd_dash_render_request, time) == 32 &&
    offsetof(mpd_dash_render_request, bandwidth) == 40 && offsetof(mpd_dash_render_request, source_length) == 48 &&
    offsetof(mpd_dash_render_request, representation_length) == 52 &&
    offsetof(mpd_dash_render_request, part_count) == 56, "DASH template request ABI");

enum {
    PART_LITERAL = 0,
    PART_ESCAPE = 1,
    PART_REPRESENTATION = 2,
    PART_BANDWIDTH = 3,
    PART_NUMBER = DASH_TEMPLATE_NUMBER,
    PART_TIME = DASH_TEMPLATE_TIME,
    PART_HEX_LOWER = DASH_TEMPLATE_HEX_LOWER,
    PART_HEX_UPPER = DASH_TEMPLATE_HEX_UPPER,
    PART_SUBNUMBER = 8,
    MAX_WIDTH = DASH_TEMPLATE_MAX_WIDTH,
    MAX_NUMBER_LENGTH = 100,
    STATUS_INVALID = -1,
    STATUS_CAPACITY = -2
};

static const char hex_lower[] = "0123456789abcdef";
static const char hex_upper[] = "0123456789ABCDEF";
static const uint8_t escaped_dollar = '$';

static inline uint8_t *write_hex_digits(uint8_t *end, uint64_t value, const char *alphabet)
{
    do {
        *--end = (uint8_t)alphabet[value & 15];
        value >>= 4;
    } while (value != 0);

    return end;
}

/* Writes the numeral into the right edge of a slot that can hold at least its full width. */
static inline uint8_t *write_number(uint8_t *end, int64_t value, int32_t kind, int32_t width)
{
    uint64_t bits = (uint64_t)value;
    int negative = kind < PART_HEX_LOWER && value < 0;
    uint8_t *digits = kind < PART_HEX_LOWER
        ? mpd_write_u64_decimal(end, negative ? UINT64_C(0) - bits : bits)
        : write_hex_digits(end, bits, kind == PART_HEX_LOWER ? hex_lower : hex_upper);
    int32_t padding = width - (int32_t)(end - digits);
    while (padding-- > 0) {
        *--digits = '0';
    }

    if (negative) {
        *--digits = '-';
    }
    return digits;
}

static inline int32_t decimal_length(uint64_t magnitude)
{
    static const uint64_t powers[] = {
        0, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000,
        UINT64_C(10000000000), UINT64_C(100000000000), UINT64_C(1000000000000),
        UINT64_C(10000000000000), UINT64_C(100000000000000), UINT64_C(1000000000000000),
        UINT64_C(10000000000000000), UINT64_C(100000000000000000), UINT64_C(1000000000000000000),
        UINT64_C(10000000000000000000)
    };
    // For 1 to 64 bits, 1233 / 4096 gives floor(bits * log10(2)).
    const unsigned estimate = ((mpd_integer_highest_bit(magnitude | 1) + 1) * 1233) >> 12;
    return (int32_t)estimate + (magnitude >= powers[estimate]);
}

static inline int32_t number_length(int64_t value, int32_t kind, int32_t width)
{
    const uint64_t bits = (uint64_t)value;
    const bool hex = kind >= PART_HEX_LOWER;
    const bool negative = !hex && value < 0;
    const int32_t digits = hex ? 1 + (int32_t)(mpd_integer_highest_bit(bits | 1) >> 2) :
        decimal_length(negative ? UINT64_C(0) - bits : bits);
    return (width > digits ? width : digits) + negative;
}

static inline int valid_request(const mpd_dash_render_request *request)
{
    return request != NULL &&
        request->source_length >= 0 &&
        request->representation_length >= 0 &&
        request->part_count >= 0 &&
        (request->source_length == 0 || request->source != NULL) &&
        (request->representation_length == 0 || request->representation != NULL) &&
        (request->part_count == 0 || request->parts != NULL);
}

[[clang::always_inline]] static inline int32_t render_template_parts(const mpd_dash_render_request *request,
    int64_t number, int64_t time, uint32_t subnumber, bool sequence, uint8_t *destination, int32_t capacity,
    bool measure)
{
    int32_t prefix = 0, written = 0;
    for (int32_t index = 0; index < request->part_count; ++index) {
        const mpd_dash_template_part *part = request->parts + index;
        uint8_t numeric[MAX_NUMBER_LENGTH];
        const uint8_t *source;
        int32_t length;
        if (sequence && part->kind == PART_SUBNUMBER) {
            if (written > INT32_MAX - prefix)
                return MPD_DASH_ITEM_LIMIT;
            prefix += written;
            written = 0;
            uint8_t *end = numeric + MAX_NUMBER_LENGTH;
            source = write_number(end, subnumber, PART_NUMBER, part->width);
            length = (int32_t)(end - source);
            if (length > INT32_MAX - prefix)
                return MPD_DASH_ITEM_LIMIT;
            if (destination) {
                if (length > capacity - prefix)
                    return STATUS_CAPACITY;
                __builtin_memcpy(destination + prefix, source, (size_t)length);
            }
            prefix += length;
            continue;
        }
        switch (part->kind) {
        case PART_LITERAL:
            if ((uint32_t)part->start > (uint32_t)request->source_length ||
                (uint32_t)part->length > (uint32_t)(request->source_length - part->start)) {
                return STATUS_INVALID;
            }
            length = part->length;
            source = length == 0 ? NULL : request->source + part->start;
            break;
        case PART_ESCAPE:
            source = &escaped_dollar;
            length = 1;
            break;
        case PART_REPRESENTATION:
            source = request->representation;
            length = request->representation_length;
            break;
        case PART_BANDWIDTH:
        case PART_NUMBER:
        case PART_TIME:
        case PART_HEX_LOWER:
        case PART_HEX_UPPER: {
            if ((uint32_t)part->width > MAX_WIDTH) {
                return STATUS_INVALID;
            }
            int64_t value = part->kind == PART_BANDWIDTH ? request->bandwidth :
                part->kind == PART_TIME ? time : number;
            if (measure) {
                length = number_length(value, part->kind, part->width);
                source = NULL;
            } else {
                uint8_t *end = numeric + MAX_NUMBER_LENGTH;
                source = write_number(end, value, part->kind, part->width);
                length = (int32_t)(end - source);
            }
            break;
        }
        default:
            return STATUS_INVALID;
        }

        if (length > INT32_MAX - written) {
            return STATUS_INVALID;
        }
        if (destination != NULL) {
            if (length > capacity - prefix - written) {
                return STATUS_CAPACITY;
            }
            for (int32_t offset = 0; offset < length; ++offset) {
                destination[prefix + written + offset] = source[offset];
            }
        }
        written += length;
    }
    return written > INT32_MAX - prefix ? MPD_DASH_ITEM_LIMIT : prefix + written;
}

int32_t dash_render_template(const mpd_dash_render_request *request, int64_t number, int64_t time,
    uint8_t *destination, int32_t capacity)
{
    return render_template_parts(request, number, time, 0, false, destination, capacity, false);
}

int32_t dash_measure_template(const mpd_dash_render_request *request, int64_t number, int64_t time)
{
    return render_template_parts(request, number, time, 0, false, NULL, 0, true);
}

static inline int32_t single_timing_part(const mpd_dash_render_request *request)
{
    int32_t timing = -1;
    for (int32_t index = 0; index < request->part_count; ++index) {
        const int32_t kind = request->parts[index].kind;
        if (kind < PART_NUMBER)
            continue;
        if (timing >= 0)
            return -1;
        timing = index;
    }
    return timing;
}

bool dash_bind_single_template(const mpd_dash_render_request *request, uint8_t *scratch, int32_t capacity,
    dash_bound_template *bound)
{
    return dash_bind_compiled_template(request, single_timing_part(request), scratch, capacity, bound);
}

bool dash_bind_template_length(const mpd_dash_render_request *request, dash_measured_template *measured)
{
    const int32_t timing = single_timing_part(request);
    if (timing < 0)
        return false;
    const mpd_dash_template_part *part = request->parts + timing;
    if (part->kind > PART_HEX_UPPER || (uint32_t)part->width > MAX_WIDTH)
        return false;

    mpd_dash_render_request fixed = *request;
    fixed.part_count = timing;
    const int32_t prefix = dash_measure_template(&fixed, 0, 0);
    if (prefix < 0)
        return false;
    fixed.parts += timing + 1;
    fixed.part_count = request->part_count - timing - 1;
    const int32_t suffix = dash_measure_template(&fixed, 0, 0);
    if (suffix < 0 || suffix > INT32_MAX - prefix)
        return false;
    *measured = (dash_measured_template){prefix + suffix, part->kind, part->width};
    return true;
}

int32_t dash_measure_bound_template(const dash_measured_template *bound, int64_t number, int64_t time)
{
    const int32_t length = number_length(bound->kind == PART_TIME ? time : number, bound->kind, bound->width);
    return length > INT32_MAX - bound->fixed_length ? STATUS_INVALID : bound->fixed_length + length;
}

[[clang::always_inline]] static inline int32_t render_literal_fragment(const mpd_dash_render_request *request,
    uint8_t *destination, int32_t capacity)
{
    const mpd_dash_template_part *part = request->parts;
    if ((uint32_t)part->start > (uint32_t)request->source_length ||
        (uint32_t)part->length > (uint32_t)(request->source_length - part->start))
        return STATUS_INVALID;

    const int32_t length = part->length;
    if (destination != NULL) {
        if (length > capacity)
            return STATUS_CAPACITY;

        const uint8_t *source = length == 0 ? NULL : request->source + part->start;
        // Scratch may overlap the source, so each byte observes the preceding writes.
        for (int32_t offset = 0; offset < length; ++offset) {
            destination[offset] = source[offset];
        }
    }
    return length;
}

static __attribute__((noinline)) bool bind_three_parts(const mpd_dash_render_request *request, int32_t,
    uint8_t *scratch, int32_t capacity, dash_bound_template *bound)
{
    const mpd_dash_template_part *part = request->parts + 1;
    mpd_dash_render_request fixed = *request;
    const int32_t prefix = render_literal_fragment(&fixed, scratch, capacity);
    if (prefix < 0)
        return false;

    // The prefix may have written into the original request or a later part.
    fixed.parts += 2;
    fixed.part_count = request->part_count - 2;
    const int32_t suffix = fixed.part_count == 1 && fixed.parts[0].kind == PART_LITERAL
        ? render_literal_fragment(&fixed, scratch + prefix, capacity - prefix)
        : dash_render_template(&fixed, 0, 0, scratch + prefix, capacity - prefix);
    if (suffix < 0)
        return false;

    *bound = (dash_bound_template){scratch, prefix, suffix, part->kind, part->width};
    return true;
}

bool dash_bind_compiled_template(const mpd_dash_render_request *request, int32_t timing, uint8_t *scratch,
    int32_t capacity, dash_bound_template *bound)
{
    if (timing < 0 || timing >= request->part_count)
        return false;

    const mpd_dash_template_part *part = request->parts + timing;
    if (part->kind > PART_HEX_UPPER || (uint32_t)part->width > MAX_WIDTH)
        return false;

    if (timing == 1 && request->part_count == 3 && request->parts[0].kind == PART_LITERAL) {
        [[clang::musttail]] return bind_three_parts(request, timing, scratch, capacity, bound);
    }

    mpd_dash_render_request fixed = *request;
    fixed.part_count = timing;
    int32_t prefix = dash_render_template(&fixed, 0, 0, scratch, capacity);
    if (prefix < 0)
        return false;

    fixed.parts += timing + 1;
    fixed.part_count = request->part_count - timing - 1;
    int32_t suffix = dash_render_template(&fixed, 0, 0, scratch + prefix, capacity - prefix);
    if (suffix < 0)
        return false;

    *bound = (dash_bound_template){scratch, prefix, suffix, part->kind, part->width};
    return true;
}

#if defined(__SSE2__)
static inline uint8_t *write_hex_number(uint8_t *end, uint64_t value, int32_t kind, int32_t width)
{
    const __m128i mask = _mm_set1_epi8(15);
    const __m128i bytes = _mm_cvtsi64_si128((int64_t)__builtin_bswap64(value));
    const __m128i high = _mm_and_si128(_mm_srli_epi16(bytes, 4), mask);
    const __m128i low = _mm_and_si128(bytes, mask);
    const __m128i nibbles = _mm_unpacklo_epi8(high, low);
    const __m128i alphabet = _mm_set1_epi8((char)((kind == PART_HEX_LOWER ? 'a' : 'A') - '0' - 10));
    const __m128i letters = _mm_and_si128(_mm_cmpgt_epi8(nibbles, _mm_set1_epi8(9)), alphabet);
    // Every numeric buffer has room for 16 hex digits. The leading zeroes can
    // also satisfy the width, even when the value uses fewer digits.
    uint8_t *digits = end - 16;
    _mm_storeu_si128((__m128i_u *)digits, _mm_add_epi8(_mm_add_epi8(nibbles, _mm_set1_epi8('0')), letters));
    if (width <= 16) {
        const int32_t length = 1 + (int32_t)(mpd_integer_highest_bit(value | 1) / 4);
        return end - (width > length ? width : length);
    }
    __builtin_memset(end - width, '0', (size_t)(width - 16));
    return end - width;
}
#endif

static inline uint8_t *write_bound_number(uint8_t *end, int64_t value, int32_t kind, int32_t width)
{
#if defined(__SSE2__)
    if (kind >= PART_HEX_LOWER)
        return write_hex_number(end, (uint64_t)value, kind, width);
#endif
    return write_number(end, value, kind, width);
}

static inline void copy_bound_bytes(uint8_t *destination, const uint8_t *source, size_t length)
{
    if (length > 32) {
        if (length <= 64) {
            __builtin_memcpy_inline(destination, source, 32);
            __builtin_memcpy_inline(destination + length - 32, source + length - 32, 32);
        } else {
            __builtin_memcpy(destination, source, length);
        }
    } else if (length >= 16) {
        __builtin_memcpy_inline(destination, source, 16);
        __builtin_memcpy_inline(destination + length - 16, source + length - 16, 16);
    } else if (length >= 8) {
        __builtin_memcpy_inline(destination, source, 8);
        __builtin_memcpy_inline(destination + length - 8, source + length - 8, 8);
    } else if (length >= 4) {
        __builtin_memcpy_inline(destination, source, 4);
        __builtin_memcpy_inline(destination + length - 4, source + length - 4, 4);
    } else if (length >= 2) {
        __builtin_memcpy_inline(destination, source, 2);
        __builtin_memcpy_inline(destination + length - 2, source + length - 2, 2);
    } else if (length != 0) {
        *destination = *source;
    }
}

// Align the per-row Number and Time renderer independently of neighboring objects.
#if defined(__x86_64__)
[[gnu::aligned(32)]]
#endif
int32_t dash_render_bound_template(const dash_bound_template *bound, int64_t number, int64_t time,
    uint8_t *destination, int32_t capacity)
{
    uint8_t numeric[MAX_NUMBER_LENGTH];
    uint8_t *end = numeric + sizeof numeric;
    const int64_t value = bound->kind == PART_TIME ? time : number;
    const uint8_t *digits = write_bound_number(end, value, bound->kind, bound->width);
    int32_t length = (int32_t)(end - digits);
    int32_t fixed = bound->prefix_length + bound->suffix_length;
    if (length > INT32_MAX - fixed)
        return STATUS_INVALID;

    int32_t total = fixed + length;
    if (destination) {
        if (total > capacity)
            return STATUS_CAPACITY;
        copy_bound_bytes(destination, bound->fixed, (size_t)bound->prefix_length);
        copy_bound_bytes(destination + bound->prefix_length, digits, (size_t)length);
        copy_bound_bytes(destination + bound->prefix_length + length, bound->fixed + bound->prefix_length,
            (size_t)bound->suffix_length);
    }
    return total;
}

typedef struct {
    int64_t time, duration;
    int32_t zeroes;
} decimal_time_scale;

static inline decimal_time_scale scale_time_digits(int64_t time, int64_t duration)
{
    decimal_time_scale scale = {time / 100, duration / 100, 2};

    while (scale.duration % 10 == 0 && scale.time % 10 == 0) {
        scale.time /= 10;
        scale.duration /= 10;
        ++scale.zeroes;
    }
    return scale;
}

[[clang::always_inline]] static inline int32_t render_time_span(const dash_bound_template *bound,
    int64_t number, int64_t time, int64_t duration, int32_t count,
    uint8_t *destination, int32_t offset, int32_t available, int32_t *ends, mpd_dash_plan_segment *segments,
    decimal_time_scale scale, bool compact, bool scaled)
{
    // Both fragments fit one scratch span (at most INT32_MAX / 5).
    const uint8_t *fixed = bound->fixed;
    const int32_t prefix = bound->prefix_length, suffix = bound->suffix_length, width = bound->width;
    uint8_t numeric[MAX_NUMBER_LENGTH];
    uint8_t *const numeric_end = numeric + sizeof numeric;
    if (scaled)
        __builtin_memset(numeric_end - scale.zeroes, '0', (size_t)scale.zeroes);
    int32_t written = 0;
    uint8_t *const scaled_end = numeric_end - (scaled ? scale.zeroes : 0);
    uint8_t *number_end = scaled && scale.time > 0 ? scaled_end : numeric_end;
    for (int32_t i = 0;;) {
        const uint8_t *digits;
        if (scaled) {
            uint8_t *padded = mpd_write_u64_decimal(number_end, (uint64_t)scale.time);
            while (numeric_end - padded < width)
                *--padded = '0';
            digits = padded;
            number_end = scaled_end;
        } else {
            digits = write_number(numeric_end, time, PART_TIME, width);
        }
        const int32_t length = (int32_t)(numeric_end - digits);
        const int32_t size = prefix + length + suffix;
        if (size > available - written)
            return STATUS_CAPACITY;

        copy_bound_bytes(destination, fixed, (size_t)prefix);
        copy_bound_bytes(destination + prefix, digits, (size_t)length);
        copy_bound_bytes(destination + prefix + length, fixed + prefix, (size_t)suffix);
        if (compact) {
            ends[i] = offset + written + size;
        } else {
            segments[i] = (mpd_dash_plan_segment){
                .resource = {.offset = offset + written, .length = size},
                .number = number, .time = time, .duration = duration};
        }
        written += size;
        if (++i == count)
            return written;

        destination += size;
        time += duration;
        if (scaled)
            scale.time += scale.duration;
        if (!compact)
            ++number;
    }
}

int32_t dash_render_compact_time_span(const dash_bound_template *bound, int64_t time, int64_t duration,
    int32_t count, uint8_t *destination, int32_t offset, int32_t available, int32_t *ends)
{
    return render_time_span(bound, 0, time, duration, count, destination, offset, available, ends, NULL,
        (decimal_time_scale){0}, true, false);
}

int32_t dash_render_expanded_time_span(const dash_bound_template *bound, int64_t number, int64_t time, int64_t duration,
    int32_t count, uint8_t *destination, int32_t offset, int32_t available, mpd_dash_plan_segment *segments)
{
    return render_time_span(bound, number, time, duration, count, destination, offset, available, NULL, segments,
        (decimal_time_scale){0}, false, false);
}

static inline int32_t fixed_number_stride(const dash_bound_template *bound, int64_t first_number, int32_t count,
    int32_t available)
{
    if (first_number < 0 || first_number > INT64_MAX - (count - 1))
        return 0;

    const int32_t width = bound->width;
    const int32_t prefix = bound->prefix_length, suffix = bound->suffix_length;
    if (width > INT32_MAX - prefix - suffix)
        return 0;
    const int32_t stride = prefix + width + suffix;
    if (count > available / stride)
        return 0;

    // The nonnegative numbers increase by one. If the last fits, all use the padding width.
    uint8_t last_digits[19];
    uint8_t *last_end = last_digits + sizeof last_digits;
    const uint64_t last = (uint64_t)first_number + (uint32_t)(count - 1);
    return last_end - mpd_write_u64_decimal(last_end, last) <= width ? stride : 0;
}

enum { compact_url_cache_bytes = 256 };

#if defined(__x86_64__)
[[gnu::aligned(32)]]
#endif
[[gnu::noinline]] static int32_t render_cached_number_span(const dash_bound_template *bound, int64_t first_number,
    int32_t count, int32_t stride, uint8_t *destination, int32_t offset, int32_t *url_ends)
{
    uint8_t url[compact_url_cache_bytes];
    const int32_t prefix = bound->prefix_length, width = bound->width;
    uint8_t *number = url + prefix;
    uint8_t *end = number + width;
    copy_bound_bytes(url, bound->fixed, (size_t)prefix);
    uint8_t *digits = mpd_write_u64_decimal(end, (uint64_t)first_number);
    while (digits != number)
        *--digits = '0';
    copy_bound_bytes(end, bound->fixed + prefix, (size_t)bound->suffix_length);

    for (int32_t i = 0;;) {
        copy_bound_bytes(destination, url, (size_t)stride);
        offset += stride;
        url_ends[i] = offset;
        if (++i == count)
            return count * stride;

        // The last number fits, so the carry stops inside the numeric field.
        uint8_t *digit = end - 1;
        while (*digit == '9') {
            *digit = '0';
            --digit;
        }
        ++*digit;
        destination += stride;
    }
}

int32_t dash_render_fixed_number_span(const dash_bound_template *bound, int64_t first_number, int32_t count,
    uint8_t *destination, int32_t offset, int32_t available, int32_t *url_ends)
{
    const int32_t stride = fixed_number_stride(bound, first_number, count, available);
    if (!stride)
        return 0;
    if (count >= 8 && stride <= compact_url_cache_bytes)
        return render_cached_number_span(bound, first_number, count, stride, destination, offset, url_ends);

    const int32_t prefix = bound->prefix_length, suffix = bound->suffix_length, width = bound->width;
    for (int32_t i = 0; i < count; ++i) {
        copy_bound_bytes(destination, bound->fixed, (size_t)prefix);
        uint8_t *slot = destination + prefix;
        uint8_t *slot_end = slot + width;
        uint8_t *digits = mpd_write_u64_decimal(slot_end, (uint64_t)first_number + (uint32_t)i);
        while (digits != slot)
            *--digits = '0';
        copy_bound_bytes(slot_end, bound->fixed + prefix, (size_t)suffix);
        offset += stride;
        url_ends[i] = offset;
        destination += stride;
    }
    return count * stride;
}

int32_t dash_prepare_expanded_number_span(const dash_bound_template *bound, int64_t first_number, int32_t count,
    int32_t available, uint8_t digits[DASH_TEMPLATE_MAX_WIDTH])
{
    const int32_t stride = fixed_number_stride(bound, first_number, count, available);
    if (stride) {
        uint8_t *first = mpd_write_u64_decimal(digits + bound->width, (uint64_t)first_number);
        while (first != digits)
            *--first = '0';
    }
    return stride;
}

void dash_write_expanded_number_url(const dash_bound_template *bound, const uint8_t *digits, uint8_t *destination)
{
    copy_bound_bytes(destination, bound->fixed, (size_t)bound->prefix_length);
    destination += bound->prefix_length;
    copy_bound_bytes(destination, digits, (size_t)bound->width);
    copy_bound_bytes(destination + bound->width, bound->fixed + bound->prefix_length, (size_t)bound->suffix_length);
}

int32_t dash_render_bound_template_reusing_output(const dash_bound_template *bound, int64_t number, int64_t time,
    uint8_t *destination, int32_t capacity, int32_t previous_length)
{
    if (!destination || previous_length == 0)
        return dash_render_bound_template(bound, number, time, destination, capacity);

    uint8_t numeric[MAX_NUMBER_LENGTH];
    uint8_t *end = numeric + sizeof numeric;
    const int64_t value = bound->kind == PART_TIME ? time : number;
    const uint8_t *digits = write_bound_number(end, value, bound->kind, bound->width);
    const int32_t length = (int32_t)(end - digits);
    const int32_t fixed = bound->prefix_length + bound->suffix_length;
    if (length > INT32_MAX - fixed)
        return STATUS_INVALID;
    const int32_t total = fixed + length;
    if (total > capacity)
        return STATUS_CAPACITY;

    copy_bound_bytes(destination + bound->prefix_length, digits, (size_t)length);
    if (total != previous_length)
        copy_bound_bytes(destination + bound->prefix_length + length, bound->fixed + bound->prefix_length,
            (size_t)bound->suffix_length);
    return total;
}

/* Length and capacity are source units. NULL with zero capacity measures only. */
int32_t mpd_render_dash_template_utf8(const mpd_dash_render_request *request, uint8_t *destination, int32_t capacity)
{
    if (capacity < 0 || (destination == NULL && capacity != 0) || !valid_request(request)) {
        return STATUS_INVALID;
    }
    return destination ? dash_render_template(request, request->number, request->time, destination, capacity) :
        dash_measure_template(request, request->number, request->time);
}

static bool batch_buffers_overlap(const void *first, size_t first_size, const void *second, size_t second_size)
{
    if (!first_size || !second_size)
        return false;
    const uintptr_t a = (uintptr_t)first, b = (uintptr_t)second;
    return a <= b ? b - a < first_size : a - b < second_size;
}

static bool batch_template_overlaps(const mpd_dash_render_request *request, const void *output, size_t size)
{
    return batch_buffers_overlap(request->source, (size_t)request->source_length, output, size) ||
        batch_buffers_overlap(request->representation, (size_t)request->representation_length, output, size) ||
        batch_buffers_overlap(request->parts, (size_t)request->part_count * sizeof(*request->parts), output, size);
}

/* Renders packed strings with one length for every pair of input values. */
int32_t mpd_render_dash_template_batch_utf8(const mpd_dash_render_request *request, const mpd_dash_segment_values *input, int32_t count,
    uint8_t *destination, int32_t capacity, int32_t *lengths)
{
    if (count == 0) {
        return 0;
    }
    if (count < 0 || input == NULL || destination == NULL || capacity < 0 || lengths == NULL ||
        !valid_request(request)) {
        return STATUS_INVALID;
    }

    const mpd_dash_render_request common = {
        .source = request->source,
        .representation = request->representation,
        .parts = request->parts,
        .bandwidth = request->bandwidth,
        .source_length = request->source_length,
        .representation_length = request->representation_length,
        .part_count = request->part_count
    };
    uint8_t scratch[512];
    dash_bound_template bound;
    const bool bound_ready = count >= 8 &&
        !batch_template_overlaps(&common, destination, (size_t)capacity) &&
        !batch_template_overlaps(&common, lengths, (size_t)count * sizeof(*lengths)) &&
        dash_bind_single_template(&common, scratch, sizeof(scratch), &bound);
    int32_t written = 0;
    for (int32_t index = 0; index < count; ++index) {
        int32_t length = bound_ready ? dash_render_bound_template(&bound, input[index].number, input[index].time,
            destination + written, capacity - written) : STATUS_INVALID;
        if (length < 0) {
            // The generic writer can leave complete parts of the failing row
            // in the destination on a short buffer.
            length = dash_render_template(&common, input[index].number, input[index].time,
                destination + written, capacity - written);
        }
        if (length < 0)
            return length;
        lengths[index] = length;
        written += length;
    }
    return written;
}

/* The caller provides count slots, each stride source units. Leading unused units stay untouched. */
int32_t mpd_format_dash_template_numbers_utf8(const mpd_dash_segment_values *input, int32_t count, uint8_t *destination,
    uint8_t *lengths, int32_t kind, int32_t width, int32_t stride)
{
    if (count == 0) {
        return 0;
    }
    if (count < 0 || input == NULL || destination == NULL || lengths == NULL ||
        kind < PART_NUMBER || kind > PART_HEX_UPPER || (uint32_t)width > MAX_WIDTH) {
        return STATUS_INVALID;
    }

    int decimal = kind < PART_HEX_LOWER;
    int32_t maximum_digits = decimal ? 19 : 16;
    int32_t expected_stride = (width > maximum_digits ? width : maximum_digits) + decimal;
    if (stride != expected_stride) {
        return STATUS_INVALID;
    }

#if defined(__SSE2__)
    if (!decimal && width >= 16) {
        // Every uint64_t fits in 16 hex digits, so all bytes in each slot are used.
        for (int32_t index = 0; index < count; ++index) {
            uint8_t *end = destination + stride;
            write_hex_number(end, (uint64_t)input[index].number, kind, width);
            lengths[index] = (uint8_t)width;
            destination = end;
        }
        return count;
    }
#endif

    for (int32_t index = 0; index < count; ++index) {
        uint8_t *end = destination + stride;
        int64_t value = kind == PART_TIME ? input[index].time : input[index].number;
        const uint8_t *start = write_number(end, value, kind, width);
        lengths[index] = (uint8_t)(end - start);
        destination = end;
    }
    return count;
}

static_assert(sizeof(mpd_dash_template_info) == 16, "Compiled DASH template metadata ABI");

enum {
    TEMPLATE_HAS_BANDWIDTH = 1,
    TEMPLATE_SINGLE_NUMBER = 2
};

static int starts_ascii_token(const uint8_t *text, int32_t length, const char *lower, int32_t width)
{
    if (length < width)
        return 0;
    for (int32_t i = 0; i < width; ++i) {
        unsigned ch = text[i];
        if (ch - 'A' <= 'Z' - 'A')
            ch += 'a' - 'A';
        if (ch != (unsigned)lower[i])
            return 0;
    }
    return 1;
}

static int32_t read_template_token(const uint8_t *text, int32_t length, int32_t *kind, int32_t *width)
{
    *width = 0;
    if (length >= 2 && text[1] == '$') {
        *kind = PART_ESCAPE;
        return 2;
    }
    if (starts_ascii_token(text, length, "$representationid$", 18)) {
        *kind = PART_REPRESENTATION;
        return 18;
    }

    int32_t prefix;
    if (starts_ascii_token(text, length, "$number", 7)) {
        *kind = PART_NUMBER;
        prefix = 7;
    } else if (starts_ascii_token(text, length, "$time", 5)) {
        *kind = PART_TIME;
        prefix = 5;
    } else if (starts_ascii_token(text, length, "$bandwidth", 10)) {
        *kind = PART_BANDWIDTH;
        prefix = 10;
    } else {
        return 0;
    }

    text += prefix;
    length -= prefix;
    if (length > 0 && text[0] == '$')
        return prefix + 1;

    if (length < 5 || text[0] != '%' || text[1] != '0' || (unsigned)text[2] - '0' > 9)
        return 0;

    int32_t position = 3;
    int32_t minimum_width = text[2] - '0';
    if ((unsigned)text[position] - '0' <= 9)
        minimum_width = minimum_width * 10 + text[position++] - '0';
    if (position + 1 >= length || text[position + 1] != '$')
        return 0;

    unsigned format = text[position];
    if (format != 'd') {
        if (*kind != PART_NUMBER || (format != 'x' && format != 'X'))
            return 0;
        *kind = format == 'x' ? PART_HEX_LOWER : PART_HEX_UPPER;
    }
    *width = minimum_width;
    return prefix + position + 2;
}

static void append_part(mpd_dash_template_part *output, int32_t capacity, int32_t *count, mpd_dash_template_part part)
{
    if (*count < capacity)
        output[*count] = part;
    ++*count;
}

static inline int32_t compile_template(const uint8_t *source, int32_t length, int32_t substitute_timing,
    mpd_dash_template_part *parts, int32_t capacity, mpd_dash_template_info *info,
    int32_t *timing)
{
    if (length < 0 || (length > 0 && !source) || capacity < 0 || (capacity > 0 && !parts) || !info)
        return STATUS_INVALID;

    mpd_dash_template_info metadata = { 0, 0, 0 };
    int32_t count = 0;
    int32_t literal = 0;
    int32_t segment_tokens = 0;
    int32_t timing_part = DASH_TEMPLATE_NO_TIMING;
    for (int32_t cursor = 0; cursor < length;) {
        if (source[cursor] != '$') {
            const uint8_t *end = source + length;
            const uint8_t *next = mpd_find_either_byte(source + cursor + 1, end, '$', '$');
            if (next == end)
                break;
            cursor = (int32_t)(next - source);
        }

        int32_t kind, width;
        int32_t consumed = read_template_token(source + cursor, length - cursor, &kind, &width);
        if (consumed == 0) {
            if (timing && substitute_timing && length - cursor >= 11 &&
                source[cursor + 1] == 'S' && mpd_bytes_equal(source + cursor + 2, (const uint8_t *)"ubNumber", 8) &&
                (source[cursor + 10] == '$' || source[cursor + 10] == '%'))
                return MPD_DASH_UNSUPPORTED_DECLARATION;
            ++cursor;
            continue;
        }

        int32_t start = cursor;
        cursor += consumed;
        if (kind >= PART_NUMBER) {
            if (!substitute_timing)
                continue;
            ++segment_tokens;
            if (kind == PART_TIME)
                metadata.flags |= DASH_TEMPLATE_USES_TIME;
        }

        if (start > literal) {
            append_part(parts, capacity, &count, (mpd_dash_template_part){literal, start - literal, PART_LITERAL, 0});
            metadata.minimum_length += start - literal;
        }

        if (timing && kind >= PART_NUMBER) {
            timing_part = timing_part == DASH_TEMPLATE_NO_TIMING ? count : DASH_TEMPLATE_MULTIPLE_TIMING;
        }
        append_part(parts, capacity, &count, (mpd_dash_template_part){0, 0, kind, width});
        literal = cursor;
        if (kind == PART_REPRESENTATION) {
            ++metadata.representation_count;
        } else {
            metadata.minimum_length += width > 1 ? width : 1;
            if (kind == PART_BANDWIDTH)
                metadata.flags |= TEMPLATE_HAS_BANDWIDTH;
        }
    }

    if (count == 0) {
        metadata.minimum_length = length;
    } else if (literal < length) {
        append_part(parts, capacity, &count, (mpd_dash_template_part){literal, length - literal, PART_LITERAL, 0});
        metadata.minimum_length += length - literal;
    }

    if (segment_tokens == 1 && (metadata.flags & DASH_TEMPLATE_USES_TIME) == 0)
        metadata.flags |= TEMPLATE_SINGLE_NUMBER;

    *info = metadata;
    if (timing)
        *timing = timing_part;
    return count;
}

int32_t mpd_compile_dash_template_utf8(const uint8_t *source, int32_t length, int32_t substitute_timing,
    mpd_dash_template_part *parts, int32_t capacity, mpd_dash_template_info *info)
{
    return compile_template(source, length, substitute_timing, parts, capacity, info, NULL);
}

int32_t dash_compile_template(const uint8_t *source, int32_t length, int32_t substitute_timing,
    mpd_dash_template_part *parts, int32_t capacity, mpd_dash_template_info *info,
    int32_t *timing)
{
    return compile_template(source, length, substitute_timing, parts, capacity, info, timing);
}

// Called only for a reserved SubNumber prefix followed by '$' or '%'.
static int32_t read_subnumber_token(const uint8_t *text, int32_t length, int32_t *width)
{
    enum { prefix = 10 };
    if (text[prefix] == '$')
        return prefix + 1;
    if (length < prefix + 5 || text[prefix + 1] != '0' || (unsigned)text[prefix + 2] - '0' > 9)
        return 0;
    int32_t suffix = prefix + 3;
    int32_t digits = text[prefix + 2] - '0';
    if ((unsigned)text[suffix] - '0' <= 9)
        digits = digits * 10 + text[suffix++] - '0';
    if (suffix + 1 >= length || text[suffix] != 'd' || text[suffix + 1] != '$')
        return 0;
    *width = digits;
    return suffix + 2;
}

int32_t dash_compile_sequence_template(const uint8_t *source, int32_t length,
    mpd_dash_template_part *parts, int32_t capacity)
{
    int32_t count = 0, literal = 0;
    bool has_subnumber = false;
    for (int32_t start = 0; start < length;) {
        if (source[start] != '$') {
            ++start;
            continue;
        }
        int32_t kind, width;
        int32_t consumed = read_template_token(source + start, length - start, &kind, &width);
        if (!consumed && length - start >= 11 &&
            mpd_bytes_equal(source + start + 1, (const uint8_t *)"SubNumber", 9) &&
            (source[start + 10] == '$' || source[start + 10] == '%')) {
            consumed = read_subnumber_token(source + start, length - start, &width);
            if (!consumed)
                return MPD_DASH_UNSUPPORTED_DECLARATION;
            kind = PART_SUBNUMBER;
            has_subnumber = true;
        }
        if (!consumed) {
            ++start;
            continue;
        }
        if (start > literal)
            append_part(parts, capacity, &count, (mpd_dash_template_part){literal, start - literal, PART_LITERAL, 0});
        append_part(parts, capacity, &count, (mpd_dash_template_part){0, 0, kind, width});
        start += consumed;
        literal = start;
    }
    if (!has_subnumber)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    if (literal < length)
        append_part(parts, capacity, &count, (mpd_dash_template_part){literal, length - literal, PART_LITERAL, 0});
    return count <= capacity ? count : MPD_DASH_CAPACITY;
}

int32_t dash_render_sequence_template(const mpd_dash_render_request *request, int64_t number, int64_t time,
    uint32_t subnumber, uint8_t *destination, int32_t capacity)
{
    return render_template_parts(request, number, time, subnumber, true, destination, capacity, false);
}

int32_t dash_render_compact_scaled_time_span(const dash_bound_template *bound, int64_t time, int64_t duration,
    int32_t count, uint8_t *destination, int32_t offset, int32_t available, int32_t *ends)
{
    const decimal_time_scale scale = scale_time_digits(time, duration);
    return render_time_span(bound, 0, time, duration, count, destination, offset, available, ends, NULL,
        scale, true, true);
}

int32_t dash_render_expanded_scaled_time_span(const dash_bound_template *bound, int64_t number, int64_t time, int64_t duration,
    int32_t count, uint8_t *destination, int32_t offset, int32_t available, mpd_dash_plan_segment *segments)
{
    const decimal_time_scale scale = scale_time_digits(time, duration);
    return render_time_span(bound, number, time, duration, count, destination, offset, available, NULL, segments,
        scale, false, true);
}
