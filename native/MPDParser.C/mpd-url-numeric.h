#ifndef MPD_URL_NUMERIC_H
#define MPD_URL_NUMERIC_H

#include <stddef.h>
#include <stdint.h>
#include <stdckdint.h>

#include "mpd-bytes.h"
#include "mpd-decimal-integer.h"

enum {
    mpd_url_numeric_fields = 12,
    mpd_url_numeric_bytes = 1024,
    MPD_URL_NUMERIC_LINEAR = 0,
    MPD_URL_NUMERIC_GROUPED,
    MPD_URL_NUMERIC_CYCLIC
};

typedef struct {
    uint64_t first, step;
    uint32_t period;
    uint8_t pad, descending, mode, reserved;
} mpd_url_numeric_rule;

typedef struct {
    mpd_url_numeric_rule rules[mpd_url_numeric_fields];
    uint16_t literal_lengths[mpd_url_numeric_fields + 1];
    uint16_t literal_bytes;
    uint8_t literals[mpd_url_numeric_bytes];

    uint8_t widths[mpd_url_numeric_fields];
    uint16_t natural_fields, fixed_fields;
    uint8_t field_count;
    uint32_t rows;
} mpd_url_numeric_recipe;

static_assert(sizeof(mpd_url_numeric_rule) == 24, "Numeric URL recipe record");

static inline bool mpd_url_numeric_digit(uint8_t value)
{
    return (unsigned)(value - '0') <= 9;
}

static inline uint8_t mpd_url_numeric_width(uint64_t value)
{
    uint8_t width = 1;
    while (value >= 10) {
        value /= 10;
        ++width;
    }
    return width;
}

static inline bool mpd_url_numeric_at(const mpd_url_numeric_rule *rule, uint32_t row, uint64_t *value)
{
    if (rule->mode != MPD_URL_NUMERIC_LINEAR) {
        if (rule->period == 0)
            return false;
        if (rule->mode == MPD_URL_NUMERIC_GROUPED)
            row /= rule->period;
        else if (rule->mode == MPD_URL_NUMERIC_CYCLIC)
            row %= rule->period;
        else
            return false;
    }

    uint64_t delta;
    return !ckd_mul(&delta, rule->step, row) &&
        (rule->descending ? !ckd_sub(value, rule->first, delta) : !ckd_add(value, rule->first, delta));
}

static inline bool mpd_url_numeric_read(const uint8_t **cursor, const uint8_t *end,
    uint64_t *result, uint8_t *width)
{
    const uint8_t *start = *cursor;
    const uint8_t *limit = end - start > 20 ? start + 20 : end;
    const uint8_t *read = start;
    mpd_profile_work("digits.input", limit - start);
    uint64_t value;
    if (!mpd_read_decimal_prefix(&read, limit, UINT64_MAX, &value) ||
        (read == limit && read < end && mpd_url_numeric_digit(*read))) {
        mpd_profile_work("digits.reject", limit - start);
        return false;
    }

    *cursor = read;
    *result = value;
    *width = (uint8_t)(read - start);
    mpd_profile_work(*width == 1 ? "digits.one" : *width <= 9 ? "digits.short" :
        *width < 20 ? "digits.long" : "digits.full", *width);
    mpd_profile_work("digits.unused", limit - read);
    mpd_profile_work("digits.checked", *width);
    return true;
}

// The draft owns the literal bytes. The first span can be reused immediately.
static inline bool mpd_url_numeric_first(mpd_url_numeric_recipe *recipe, const uint8_t *url, size_t length)
{
    recipe->rows = 0;
    recipe->field_count = 0;
    recipe->literal_bytes = 0;
    recipe->literal_lengths[0] = 0;
    recipe->natural_fields = 0;
    recipe->fixed_fields = 0;
    if (!url || length == 0 || length > mpd_url_numeric_bytes)
        return false;

    const uint8_t *cursor = url, *end = url + length;
    while (cursor != end) {
        int32_t field = recipe->field_count;
        if (!mpd_url_numeric_digit(*cursor)) {
            recipe->literals[recipe->literal_bytes++] = *cursor++;
            ++recipe->literal_lengths[field];
            continue;
        }

        uint64_t value;
        uint8_t width;
        const uint8_t *start = cursor;
        if (field == mpd_url_numeric_fields || !mpd_url_numeric_read(&cursor, end, &value, &width))
            return false;
        bool natural = width == 1 || *start != '0';
        uint16_t bit = (uint16_t)(1u << field);
        if (natural)
            recipe->natural_fields |= bit;
        recipe->fixed_fields |= bit;
        recipe->widths[field] = width;
        recipe->rules[field] = (mpd_url_numeric_rule){.first = value, .pad = natural ? 0 : width};
        recipe->literal_lengths[++recipe->field_count] = 0;
    }

    if (recipe->field_count == 0)
        return false;
    recipe->rows = 1;
    return true;
}

static inline void mpd_url_numeric_step(mpd_url_numeric_rule *rule, uint64_t next)
{
    rule->descending = next < rule->first;
    rule->step = rule->descending ? rule->first - next : next - rule->first;
}

// A rejection leaves the successfully trained prefix available to the writer.
static inline bool mpd_url_numeric_next(mpd_url_numeric_recipe *recipe, const uint8_t *url, size_t length)
{
    uint32_t row = recipe->rows;
    mpd_profile_work("rule.input", length);
    if (!url || length == 0 || length > mpd_url_numeric_bytes || row == 0 || row == UINT32_MAX) {
        mpd_profile_work("rule.invalid", length);
        return false;
    }

    const uint8_t *cursor = url, *end = url + length, *literal = recipe->literals;
    uint16_t natural = recipe->natural_fields, fixed = recipe->fixed_fields, changed = 0;
    mpd_url_numeric_rule updates[mpd_url_numeric_fields];
    for (int32_t field = 0;; ++field) {
        uint16_t span = recipe->literal_lengths[field];
        if (span > end - cursor) {
            mpd_profile_work("rule.short", end - cursor);
            return false;
        }
        if (mpd_matching_prefix(cursor, literal, span) != span) {
            mpd_profile_work("rule.different", end - cursor);
            return false;
        }
        mpd_profile_work(field == 0 ? "rule.leading" : "rule.literal", span);
        cursor += span;
        literal += span;
        if (field == recipe->field_count)
            break;

        uint64_t value, expected;
        uint8_t width;
        const uint8_t *start = cursor;
        if (!mpd_url_numeric_read(&cursor, end, &value, &width)) {
            mpd_profile_work("rule.missing", end - cursor);
            return false;
        }
        mpd_profile_work("rule.number", width);
        uint16_t bit = (uint16_t)(1u << field);
        if (width > 1 && *start == '0')
            natural &= (uint16_t)~bit;
        if (width != recipe->widths[field])
            fixed &= (uint16_t)~bit;
        if (!((natural | fixed) & bit)) {
            mpd_profile_work("rule.wrong_width", width);
            mpd_profile_work("rule.width", end - cursor);
            return false;
        }

        mpd_url_numeric_rule rule = recipe->rules[field];
        bool update = false;
        if (row == 1) {
            mpd_url_numeric_step(&rule, value);
            update = true;
        } else if (!mpd_url_numeric_at(&rule, row, &expected) || value != expected) {
            if (rule.mode != MPD_URL_NUMERIC_LINEAR) {
                mpd_profile_work("rule.wrong_value", width);
                mpd_profile_work("rule.mismatch", end - cursor);
                return false;
            }

            // The first change after a flat prefix determines a group size.
            // A nonconstant linear prefix can instead restart at its first value.
            if (rule.step == 0) {
                rule.mode = MPD_URL_NUMERIC_GROUPED;
                mpd_url_numeric_step(&rule, value);
            } else if (value == rule.first) {
                rule.mode = MPD_URL_NUMERIC_CYCLIC;
            } else {
                mpd_profile_work("rule.wrong_value", width);
                mpd_profile_work("rule.mismatch", end - cursor);
                return false;
            }
            rule.period = row;
            update = true;
        }

        mpd_profile_work(row == 1 ? "rule.train" :
            update ? (rule.mode == MPD_URL_NUMERIC_GROUPED ? "rule.group" : "rule.cycle") :
            rule.mode == MPD_URL_NUMERIC_GROUPED ? "rule.grouped" :
            rule.mode == MPD_URL_NUMERIC_CYCLIC ? "rule.cyclic" :
            rule.step == 0 ? "rule.constant" : "rule.linear", width);
        uint8_t pad = (natural & bit) ? 0 : recipe->widths[field];
        if (update || rule.pad != pad) {
            rule.pad = pad;
            updates[field] = rule;
            changed |= bit;
        }
    }

    if (cursor != end) {
        mpd_profile_work("rule.extra", end - cursor);
        return false;
    }
    mpd_profile_work(changed || fixed != recipe->fixed_fields || natural != recipe->natural_fields ? "rule.updated" :
        recipe->field_count == 1 ? "rule.single" : recipe->field_count == 2 ? "rule.pair" : "rule.many", length);
    mpd_profile_work("rule.head", recipe->literal_lengths[0]);
    mpd_profile_work("rule.text", recipe->literal_bytes);
    while (changed) {
        unsigned field = (unsigned)__builtin_ctz((unsigned)changed);
        recipe->rules[field] = updates[field];
        changed &= (uint16_t)(changed - 1);
    }
    recipe->natural_fields = natural;
    recipe->fixed_fields = fixed;
    recipe->rows = row + 1;
    return true;
}

static inline void mpd_url_numeric_write_decimal(uint8_t *end, uint64_t value, uint8_t width)
{
    uint8_t *digits = mpd_write_u64_decimal(end, value);
    while (digits > end - width)
        *--digits = '0';
}

// Use the folded draft for matching or rendering after training has finished.
__attribute__((noinline))
static inline void mpd_url_numeric_fold_constants(mpd_url_numeric_recipe *recipe)
{
    uint8_t literals[mpd_url_numeric_bytes];
    uint16_t lengths[mpd_url_numeric_fields + 1] = {0};
    uint16_t read = 0, write = 0;
    uint8_t fields = 0;
    for (uint8_t i = 0; i <= recipe->field_count; ++i) {
        const uint16_t span = recipe->literal_lengths[i];
        __builtin_memcpy(literals + write, recipe->literals + read, span);
        read += span;
        write += span;
        lengths[fields] += span;
        if (i == recipe->field_count)
            break;

        const mpd_url_numeric_rule rule = recipe->rules[i];
        if (rule.step == 0) {
            const uint8_t natural = mpd_url_numeric_width(rule.first);
            const uint8_t width = rule.pad > natural ? rule.pad : natural;
            write += width;
            lengths[fields] += width;
            mpd_url_numeric_write_decimal(literals + write, rule.first, width);
        } else {
            recipe->rules[fields++] = rule;
        }
    }
    // A folded field occupies the same bytes as in the first accepted URL.
    __builtin_memcpy(recipe->literals, literals, write);
    __builtin_memcpy(recipe->literal_lengths, lengths, (size_t)(fields + 1) * sizeof(uint16_t));
    recipe->literal_bytes = write;
    recipe->field_count = fields;
}

static inline bool mpd_url_numeric_same_rule(const mpd_url_numeric_rule *left, const mpd_url_numeric_rule *right)
{
    return left->first == right->first && left->step == right->step && left->period == right->period &&
        left->pad == right->pad && left->descending == right->descending && left->mode == right->mode;
}

static inline bool mpd_url_numeric_identical_rules(const mpd_url_numeric_rule *rules, int32_t field_count)
{
    for (int32_t field = 1; field < field_count; ++field) {
        if (!mpd_url_numeric_same_rule(rules, rules + field))
            return false;
    }
    return true;
}

enum { mpd_url_numeric_max_digits = 20 };

// end follows a slot that holds a full uint64_t numeral.
static inline uint8_t *mpd_url_numeric_render_rule(const mpd_url_numeric_rule *rule, uint32_t row, uint8_t *end)
{
    uint64_t value;
    if (rule->pad > mpd_url_numeric_max_digits || !mpd_url_numeric_at(rule, row, &value))
        return NULL;

    uint8_t *digits = mpd_write_u64_decimal(end, value);
    uint8_t *padding = end - rule->pad;
    while (digits > padding)
        *--digits = '0';
    return digits;
}

static inline bool mpd_url_numeric_matches(const mpd_url_numeric_recipe *recipe, uint32_t row,
    const uint8_t *url, size_t length)
{
    if (!recipe || !url || length == 0 || length > mpd_url_numeric_bytes ||
        recipe->field_count > mpd_url_numeric_fields || recipe->literal_bytes > mpd_url_numeric_bytes)
        return false;

    const uint8_t *cursor = url, *end = url + length, *literal = recipe->literals;
    const uint8_t *literal_end = literal + recipe->literal_bytes;
    uint8_t number[mpd_url_numeric_max_digits];
    uint8_t *number_end = number + sizeof number;
    const uint8_t *digits = number_end;
    for (int32_t i = 0;; ++i) {
        const uint16_t span = recipe->literal_lengths[i];
        if (span > end - cursor || span > literal_end - literal ||
            !mpd_bytes_equal(cursor, literal, span))
            return false;
        cursor += span;
        literal += span;
        if (i == recipe->field_count)
            return cursor == end && literal == literal_end;

        const mpd_url_numeric_rule *rule = &recipe->rules[i];
        if (i == 0 || !mpd_url_numeric_same_rule(rule - 1, rule)) {
            digits = mpd_url_numeric_render_rule(rule, row, number_end);
            if (!digits)
                return false;
        }
        const size_t width = (size_t)(number_end - digits);
        if (width > (size_t)(end - cursor) || !mpd_bytes_equal(cursor, digits, width))
            return false;
        cursor += width;
    }
}

// Returns the UTF-8 length, -1 for an invalid recipe or -2 for a short buffer.
// NULL output with zero capacity measures only. The literal arena must cover
// the sum of lengths[0..field_count]. An optional zero-initialized width array
// describes the preceding URL in the same unchanged output buffer.
static inline int32_t mpd_url_numeric_write(const mpd_url_numeric_rule *rules, const uint16_t *lengths,
    int32_t field_count, const uint8_t *literals, uint32_t row, uint8_t *out, int32_t capacity,
    uint8_t *previous_widths)
{
    if ((uint32_t)field_count > mpd_url_numeric_fields || (field_count && !rules) ||
        !lengths || capacity < 0 || (!out && capacity != 0))
        return -1;

    uint8_t numbers[mpd_url_numeric_fields][mpd_url_numeric_max_digits];
    const uint8_t *digits[mpd_url_numeric_fields];
    uint8_t widths[mpd_url_numeric_fields];
    int32_t literal_bytes = lengths[field_count], numeric_bytes = 0;
    for (int32_t i = 0; i < field_count; ++i) {
        const mpd_url_numeric_rule *rule = &rules[i];
        if (i != 0 && mpd_url_numeric_same_rule(rule - 1, rule)) {
            digits[i] = digits[i - 1];
            widths[i] = widths[i - 1];
        } else {
            uint8_t *end = numbers[i] + sizeof numbers[i];
            digits[i] = mpd_url_numeric_render_rule(rule, row, end);
            if (!digits[i])
                return -1;
            widths[i] = (uint8_t)(end - digits[i]);
        }
        literal_bytes += lengths[i];
        numeric_bytes += widths[i];
    }
    const int32_t size = literal_bytes + numeric_bytes;
    if (size > mpd_url_numeric_bytes || (!literals && literal_bytes))
        return -1;
    if (!out)
        return size;
    if (size > capacity)
        return -2;

    bool copy_literals = !previous_widths;
    if (previous_widths) {
        for (int32_t i = 0; i < field_count; ++i)
            copy_literals |= previous_widths[i] != widths[i];
    }
    for (int32_t i = 0;; ++i) {
        if (lengths[i]) {
            if (copy_literals)
                __builtin_memcpy(out, literals, lengths[i]);
            out += lengths[i];
            literals += lengths[i];
        }
        if (i == field_count) {
            if (previous_widths && copy_literals)
                __builtin_memcpy(previous_widths, widths, (size_t)field_count);
            return size;
        }
        __builtin_memcpy(out, digits[i], widths[i]);
        out += widths[i];
    }
}

#endif
