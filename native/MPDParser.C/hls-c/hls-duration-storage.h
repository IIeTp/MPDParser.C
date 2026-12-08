#ifndef MPD_HLS_DURATION_STORAGE_H
#define MPD_HLS_DURATION_STORAGE_H

#include "../mpd-hls-compact.h"
#include "mpd_hls.h"

#include <limits.h>
#include <stddef.h>

enum {
    hls_duration_table_size = 16,
    hls_duration_period_mask = 0xffff,
    hls_duration_common_byte = hls_duration_table_size + 1,
    hls_duration_common_byte_tag = 2 * hls_duration_table_size + 1,
    hls_duration_predicted = hls_duration_common_byte + 1,
    hls_duration_predicted_lower = hls_duration_predicted + 1,
    hls_duration_decimal_first = hls_duration_predicted_lower + 1,
    hls_duration_decimal_last = hls_duration_decimal_first + 15,
    hls_duration_last_tag = hls_duration_table_size + hls_duration_decimal_last,
    hls_duration_decimal_offset = UINT16_MAX,
    hls_duration_block_rows = 128,
    hls_duration_word_bytes = sizeof(uint64_t),
    hls_duration_block_bytes = hls_duration_word_bytes + hls_duration_block_rows / 8,
    hls_duration_header_bytes = sizeof(int32_t) + 1
};
static_assert((hls_duration_block_rows & (hls_duration_block_rows - 1)) == 0, "HLS duration block is a power of two");

typedef struct {
    uint64_t table[hls_duration_table_size];
    uint32_t periods, phase;
    int32_t values;
    unsigned decimal_encoding;
} hls_duration_measure;

typedef struct {
    int32_t count, values, period;
} hls_duration_header;

typedef struct {
    uint8_t *payload;
    union {
        uint64_t previous_bits;
        struct { int32_t values, phase; };
    };
    hls_duration_header format;
    unsigned width;
} hls_duration_writer;

typedef struct {
    const uint8_t *payload;
    hls_duration_header format;
    int32_t count;
    unsigned width;
} hls_duration_reader;

static inline uint64_t hls_duration_load(const void *table, int32_t index)
{
    uint64_t bits;
    __builtin_memcpy(&bits, (const uint8_t *)table + (size_t)index * sizeof bits, sizeof bits);
    return bits;
}

static inline uint64_t hls_duration_decimal_scale(unsigned encoding)
{
    static const uint64_t scales[] = {
        1, 10, 100, 1000, 10000, 100000, 1000000, 10000000,
        100000000, 1000000000, UINT64_C(10000000000), UINT64_C(100000000000),
        UINT64_C(1000000000000), UINT64_C(10000000000000), UINT64_C(100000000000000), UINT64_C(1000000000000000)
    };
    return scales[encoding - hls_duration_decimal_first];
}

static inline uint64_t hls_duration_decimal_tick(uint64_t bits, unsigned encoding, const hls_decimal *decimal)
{
    // Missing EXTINF uses zero, regardless of earlier decimal fields.
    if (!bits)
        return 0;
    const uint64_t scale = hls_duration_decimal_scale(encoding);
    if (decimal && decimal->scale == scale)
        return decimal->significand;
    double value;
    __builtin_memcpy(&value, &bits, sizeof value);
    const double divisor = (double)(int64_t)scale;
    const double scaled = value * divisor;
    if (!(scaled >= 0 && scaled <= 1e15))
        return UINT64_MAX;
    const int64_t tick = (int64_t)(scaled + 0.5);
    return hls_duration_bits((double)tick / divisor) == bits ? (uint64_t)tick : UINT64_MAX;
}

static inline bool hls_duration_decimal_bounds(uint64_t tick, uint64_t *minimum, uint64_t *maximum)
{
    if (tick == UINT64_MAX)
        return false;
    if (tick < *minimum)
        *minimum = tick;
    if (tick > *maximum)
        *maximum = tick;
    return *maximum - *minimum <= hls_duration_decimal_offset;
}

typedef struct { uint64_t first, minimum, maximum; unsigned encoding; } hls_duration_decimal_range;

static inline hls_duration_decimal_range hls_duration_probe_decimal(const hls_duration_measure *measure, uint64_t bits)
{
    for (unsigned encoding = hls_duration_decimal_first; encoding <= hls_duration_decimal_last; ++encoding) {
        const uint64_t first = hls_duration_decimal_tick(measure->table[0], encoding, NULL);
        if (first == UINT64_MAX)
            continue;
        uint64_t minimum = first, maximum = first;
        if (!hls_duration_decimal_bounds(hls_duration_decimal_tick(bits, encoding, NULL), &minimum, &maximum))
            continue;
        int32_t i = 1;
        for (; i < hls_duration_table_size; ++i) {
            if (!hls_duration_decimal_bounds(hls_duration_decimal_tick(measure->table[i], encoding, NULL), &minimum, &maximum))
                break;
        }
        if (i == hls_duration_table_size)
            return (hls_duration_decimal_range){first, minimum, maximum, encoding};
    }
    return (hls_duration_decimal_range){0};
}

static inline uint32_t hls_duration_step_mask(uint64_t difference)
{
    return difference == 0 ? 3u : difference == 1 ? 1u : difference == UINT64_MAX ? 2u : 0u;
}

static inline void hls_duration_measure_step(hls_duration_measure *measure, uint64_t bits)
{
    // Test the two possible lower steps. Subtraction is modulo 2^64,
    // including the negative steps in a descending sequence.
    const uint64_t difference = bits - measure->table[2] - measure->table[1];
    if (difference)
        measure->phase &= hls_duration_step_mask(difference);
    measure->table[2] = bits;
}

static inline void hls_duration_probe_prediction(hls_duration_measure *measure, uint64_t bits, int32_t index)
{
    // At the first palette overflow, the first 16 distinct values are also
    // the first 16 rows only if this is row 17.
    measure->phase = 0;
    if (index != hls_duration_table_size)
        return;
    const uint64_t step = measure->table[1] - measure->table[0];
    uint32_t mask = hls_duration_step_mask(bits - measure->table[hls_duration_table_size - 1] - step);
    for (int32_t i = 2; i < hls_duration_table_size && mask; ++i)
        mask &= hls_duration_step_mask(measure->table[i] - measure->table[i - 1] - step);
    if (mask) {
        measure->table[1] = step;
        measure->table[2] = bits;
        measure->phase = mask;
    }
}

static inline int32_t hls_duration_find(const void *table, int32_t count, uint64_t bits)
{
    for (int32_t i = 0; i < count; ++i) {
        if (hls_duration_load(table, i) == bits)
            return i;
    }
    return count;
}

static inline void hls_duration_collect(uint64_t *table, int32_t *count, uint64_t bits)
{
    if (*count <= hls_duration_table_size && hls_duration_find(table, *count, bits) == *count) {
        if (*count < hls_duration_table_size)
            table[*count] = bits;
        ++*count;
    }
}

// Before the first different duration all preceding rows can be inferred.
static inline void hls_duration_measure_start(hls_duration_measure *measure, double first, int32_t count)
{
    const uint64_t bits = hls_duration_bits(first);
    for (int32_t i = 0; i < hls_duration_table_size; ++i)
        measure->table[i] = bits;
    measure->periods = count < hls_duration_table_size ? hls_duration_period_mask : 1;
    measure->phase = 0;
    measure->values = 0;
    measure->decimal_encoding = 0;
}

static inline void hls_duration_measure_add(hls_duration_measure *measure, double duration, int32_t index,
    const hls_decimal *decimal)
{
    const uint64_t bits = hls_duration_bits(duration);
    uint32_t periods = measure->periods;
    if (periods) {
        if (index >= hls_duration_table_size && (periods & (periods - 1)) == 0) {
            const uint32_t period = (uint32_t)__builtin_ctz(periods) + 1;
            const uint32_t phase = measure->phase;
            measure->phase = phase + 1 == period ? 0 : phase + 1;
            if (measure->table[phase] == bits)
                return;
            periods = 0;
        } else {
            if (index < hls_duration_table_size)
                measure->table[index] = bits;
            for (uint32_t remaining = periods; remaining; remaining &= remaining - 1) {
                const uint32_t bit = (uint32_t)__builtin_ctz(remaining);
                const uint32_t period = bit + 1;
                if (period <= (uint32_t)index && measure->table[(uint32_t)index % period] != bits)
                    periods &= ~(UINT32_C(1) << bit);
            }
            if (index >= hls_duration_table_size - 1 && periods) {
                // Multiples of the shortest period already describe the same prefix and future.
                const uint32_t period = (uint32_t)__builtin_ctz(periods) + 1;
                for (uint32_t multiple = 2 * period; multiple <= hls_duration_table_size; multiple += period)
                    periods &= ~(UINT32_C(1) << (multiple - 1));
                if ((periods & (periods - 1)) == 0)
                    measure->phase = ((uint32_t)index + 1) % period;
            }
        }
        measure->periods = periods;
        if (periods)
            return;
        // Until this mismatch, every value was present in the first sixteen rows.
        // The palette occupies only the already visited prefix of the same table.
        for (int32_t i = 0; i < hls_duration_table_size; ++i) {
            const uint64_t value = measure->table[i];
            hls_duration_collect(measure->table, &measure->values, value);
        }
    } else if (measure->values > hls_duration_table_size) {
        if (measure->values == hls_duration_common_byte && (bits ^ measure->table[0]) >> 56)
            ++measure->values;
        if (measure->decimal_encoding &&
            !hls_duration_decimal_bounds(hls_duration_decimal_tick(bits, measure->decimal_encoding, decimal),
                &measure->table[4], &measure->table[5]))
            measure->decimal_encoding = 0;
        if (measure->phase)
            hls_duration_measure_step(measure, bits);
        return;
    }
    hls_duration_collect(measure->table, &measure->values, bits);
    if (measure->values == hls_duration_common_byte) {
        // Once the palette fills, keep checking just the shared top byte.
        for (int32_t i = 0; i < hls_duration_table_size; ++i) {
            if ((bits ^ measure->table[i]) >> 56) {
                ++measure->values;
                break;
            }
        }
        const hls_duration_decimal_range range = hls_duration_probe_decimal(measure, bits);
        hls_duration_probe_prediction(measure, bits, index);
        if (range.encoding) {
            // Both fits can use the former palette slots independently.
            measure->table[3] = range.first;
            measure->table[4] = range.minimum;
            measure->table[5] = range.maximum;
            measure->decimal_encoding = range.encoding;
        }
    }
}

static inline unsigned hls_duration_width(hls_duration_header format)
{
    if (format.period || !format.values || format.values > hls_duration_table_size)
        return 0;
    return format.values <= 2 ? 1u : format.values <= 4 ? 2u : 4u;
}

static inline int64_t hls_duration_bytes(hls_duration_header format)
{
    if (format.values == hls_duration_common_byte && format.period == 0 && format.count > hls_duration_table_size)
        return hls_duration_header_bytes + 2 + (int64_t)format.count * 7;
    if ((format.values == hls_duration_predicted || format.values == hls_duration_predicted_lower) &&
        format.period == 0 && format.count > hls_duration_table_size) {
        const int64_t blocks = ((int64_t)format.count + hls_duration_block_rows - 1) / hls_duration_block_rows;
        return hls_duration_header_bytes + hls_duration_word_bytes + hls_duration_block_bytes * blocks;
    }
    if (format.values >= hls_duration_decimal_first && format.values <= hls_duration_decimal_last &&
        format.period == 0 && format.count > hls_duration_table_size)
        return hls_duration_header_bytes + hls_duration_word_bytes + (int64_t)format.count * (int64_t)sizeof(uint16_t);
    if (format.count <= 0 || format.values < 0 || format.values > hls_duration_table_size || format.values > format.count ||
        format.period < 0 || (format.period && (format.period != format.values || format.period > format.count)))
        return -1;
    const int64_t values = format.values ? format.values : format.count;
    const unsigned width = hls_duration_width(format);
    return hls_duration_header_bytes + values * sizeof(double) + ((int64_t)format.count * width + 7) / 8;
}

static inline mpd_hls_duration_storage hls_duration_measure_plan(const hls_duration_measure *measure, int32_t count,
    int32_t plain_runs, int32_t shared_runs)
{
    if (count < 2 || plain_runs <= shared_runs || shared_runs <= 0)
        return (mpd_hls_duration_storage){0};
    hls_duration_header best = {.count = count};
    if (measure->values > hls_duration_table_size && measure->phase)
        best.values = measure->phase == 2 ? hls_duration_predicted_lower : hls_duration_predicted;
    else if (measure->decimal_encoding)
        best.values = (int32_t)measure->decimal_encoding;
    else if (measure->values == hls_duration_common_byte)
        best.values = hls_duration_common_byte;
    int64_t bytes = hls_duration_bytes(best);
    int32_t values = measure->values;
    if (measure->periods) {
        const int32_t period = __builtin_ctz(measure->periods) + 1;
        if (period <= count) {
            if (period < count) {
                best.values = best.period = period;
                bytes = hls_duration_bytes(best);
            }
            uint64_t palette[hls_duration_table_size];
            values = 0;
            for (int32_t i = 0; i < period; ++i)
                hls_duration_collect(palette, &values, measure->table[i]);
        }
    }
    if (values > 0 && values <= hls_duration_table_size) {
        const hls_duration_header palette = {.count = count, .values = values};
        const int64_t palette_bytes = hls_duration_bytes(palette);
        if (palette_bytes < bytes) {
            best = palette;
            bytes = palette_bytes;
        }
    }
    const int64_t saved = ((int64_t)plain_runs - shared_runs) * sizeof(mpd_hls_compact_run);
    if (bytes < 0 || bytes > INT32_MAX || bytes >= saved)
        return (mpd_hls_duration_storage){0};
    // The decimal plan carries the distance from the first tick to the
    // minimum. Only the actual minimum is written to the duration arena.
    const int32_t period = best.values >= hls_duration_decimal_first
        ? -1 - (int32_t)(measure->table[3] - measure->table[4]) : best.period;
    return (mpd_hls_duration_storage){.bytes = (int32_t)bytes, .values = best.values, .period = period};
}

static inline int32_t hls_duration_prepare(hls_duration_writer *writer, mpd_hls_compact_rows *rows,
    const mpd_hls_duration_storage *plan, int32_t count, uint8_t *bytes, int32_t capacity, int32_t *used)
{
    *writer = (hls_duration_writer){0};
    rows->duration_offset_plus_one = 0;
    if (!plan || (!plan->bytes && !plan->values && !plan->period))
        return 0;
    hls_duration_header format = {.count = count, .values = plan->values, .period = plan->period};
    if (format.values >= hls_duration_decimal_first) {
        if (format.period >= 0 || format.period < -1 - hls_duration_decimal_offset)
            return MPD_HLS_INVALID;
        writer->previous_bits = (uint64_t)(-1 - format.period);
        format.period = 0;
    }
    const int64_t size = hls_duration_bytes(format);
    if (!bytes || *used < 0 || *used > capacity || size < 0 || size != plan->bytes)
        return MPD_HLS_INVALID;
    if (size > capacity - *used)
        return MPD_HLS_CAPACITY;
    uint8_t *header = bytes + *used;
    __builtin_memcpy(header, &format.count, sizeof format.count);
    header[sizeof format.count] = (uint8_t)(format.period ? hls_duration_table_size + format.period
        : format.values > hls_duration_table_size ? hls_duration_table_size + format.values : format.values);
    rows->duration_offset_plus_one = *used + 1;
    *used += plan->bytes;
    writer->payload = header + hls_duration_header_bytes;
    writer->format = format;
    writer->width = hls_duration_width(format);
    return 0;
}

static inline size_t hls_duration_block_offset(uint32_t index)
{
    return hls_duration_word_bytes + (size_t)(index / hls_duration_block_rows) * hls_duration_block_bytes;
}

static inline int32_t hls_duration_append_prediction(hls_duration_writer *writer, uint64_t bits, uint32_t index)
{
    uint8_t *payload = writer->payload;
    uint8_t *block = payload + hls_duration_block_offset(index);
    const uint32_t within = index & (hls_duration_block_rows - 1);
    if (!within) {
        __builtin_memcpy(block, &bits, sizeof bits);
        __builtin_memset(block + hls_duration_word_bytes, 0, hls_duration_block_rows / 8);
    } else {
        const uint64_t difference = bits - writer->previous_bits;
        if (index == 1) {
            const uint64_t step = difference - (writer->format.values == hls_duration_predicted_lower);
            __builtin_memcpy(payload, &step, sizeof step);
        }
        const uint64_t correction = difference - hls_duration_load(payload, 0);
        if (correction > 1)
            return MPD_HLS_INVALID;
        const uint32_t bit = within - 1;
        block[hls_duration_word_bytes + bit / 8] |= (uint8_t)(correction << (bit % 8));
    }
    writer->previous_bits = bits;
    return 0;
}

static inline int32_t hls_duration_append(hls_duration_writer *writer, double value, int32_t index,
    const hls_decimal *decimal)
{
    // The row append owns the ordinal and aborts the read on failure.
    if ((uint32_t)index >= (uint32_t)writer->format.count)
        return MPD_HLS_INVALID;
    if (writer->format.period) {
        const int32_t phase = writer->phase;
        const uint64_t bits = hls_duration_bits(value);
        if (index < writer->format.period) {
            __builtin_memcpy(writer->payload + (size_t)phase * sizeof bits, &bits, sizeof bits);
        } else if (hls_duration_load(writer->payload, phase) != bits) {
            return MPD_HLS_INVALID;
        }
        writer->phase = phase + 1 == writer->format.period ? 0 : phase + 1;
    } else if (writer->width) {
        const uint64_t bits = hls_duration_bits(value);
        const int32_t id = hls_duration_find(writer->payload, writer->values, bits);
        if (id == writer->values) {
            if (id == writer->format.values)
                return MPD_HLS_INVALID;
            __builtin_memcpy(writer->payload + (size_t)id * sizeof bits, &bits, sizeof bits);
            ++writer->values;
        }
        const uint64_t position = (uint64_t)index * writer->width;
        uint8_t *destination = writer->payload + (size_t)writer->format.values * sizeof bits + (position >> 3);
        const unsigned shift = (unsigned)position & 7u;
        if (shift == 0)
            *destination = (uint8_t)id;
        else
            *destination |= (uint8_t)((unsigned)id << shift);
    } else if (writer->format.values >= hls_duration_decimal_first) {
        const uint64_t tick = hls_duration_decimal_tick(hls_duration_bits(value), (unsigned)writer->format.values, decimal);
        if (tick == UINT64_MAX)
            return MPD_HLS_INVALID;
        if (!index) {
            if (tick < writer->previous_bits)
                return MPD_HLS_INVALID;
            writer->previous_bits = tick - writer->previous_bits;
            __builtin_memcpy(writer->payload, &writer->previous_bits, sizeof writer->previous_bits);
        }
        const uint64_t offset = tick - writer->previous_bits;
        if (offset > hls_duration_decimal_offset)
            return MPD_HLS_INVALID;
        const uint16_t cell = (uint16_t)offset;
        __builtin_memcpy(writer->payload + hls_duration_word_bytes + (size_t)index * sizeof cell, &cell, sizeof cell);
    } else if (writer->format.values >= hls_duration_predicted) {
        return hls_duration_append_prediction(writer, hls_duration_bits(value), (uint32_t)index);
    } else if (writer->format.values == hls_duration_common_byte) {
        const uint64_t bits = hls_duration_bits(value);
        const uint8_t high = (uint8_t)(bits >> 56);
        if (index == 0)
            writer->payload[0] = high;
        else if (writer->payload[0] != high)
            return MPD_HLS_INVALID;
        // On Win64 each store overlaps the next slot by one byte. The read
        // masks that byte, including the reserved padding after the last row.
        __builtin_memcpy(writer->payload + 1 + (size_t)index * 7, &bits, sizeof bits);
    } else {
        __builtin_memcpy(writer->payload + (size_t)index * sizeof value, &value, sizeof value);
    }
    return 0;
}

static inline bool hls_duration_complete(const hls_duration_writer *writer, int32_t count)
{
    return count == writer->format.count && (!writer->width || writer->values == writer->format.values);
}

static inline bool hls_duration_open(const mpd_hls_compact_rows *rows, hls_duration_reader *reader)
{
    if (!rows->text || rows->duration_offset_plus_one <= 0 || rows->text_length < 0 || rows->count < 0)
        return false;
    const int32_t offset = rows->duration_offset_plus_one - 1;
    if (offset > rows->text_length || rows->text_length - offset < hls_duration_header_bytes)
        return false;
    const uint8_t *header = rows->text + offset;
    hls_duration_header format = {0};
    __builtin_memcpy(&format.count, header, sizeof format.count);
    const uint8_t tag = header[sizeof format.count];
    if (tag > hls_duration_last_tag)
        return false;
    if (tag >= hls_duration_common_byte_tag)
        format.values = tag - hls_duration_table_size;
    else if (tag > hls_duration_table_size)
        format.values = format.period = tag - hls_duration_table_size;
    else
        format.values = tag;
    const int64_t bytes = hls_duration_bytes(format);
    if (bytes < 0 || bytes > rows->text_length - offset || rows->count > format.count)
        return false;
    if (format.values >= hls_duration_decimal_first &&
        hls_duration_load(header + hls_duration_header_bytes, 0) > UINT64_C(1000000000000000))
        return false;
    *reader = (hls_duration_reader){
        .payload = header + hls_duration_header_bytes, .format = format, .count = rows->count,
        .width = hls_duration_width(format)
    };
    return true;
}

static inline unsigned hls_duration_palette_id(const uint8_t *ids, uint64_t position, unsigned mask)
{
    return (ids[position >> 3] >> ((unsigned)position & 7u)) & mask;
}

static inline double hls_duration_decimal_value(const uint8_t *cells, uint32_t ordinal, int64_t base,
    double divisor)
{
    uint16_t cell;
    __builtin_memcpy(&cell, cells + (size_t)ordinal * sizeof cell, sizeof cell);
    return (double)(base + cell) / divisor;
}

static inline uint64_t hls_duration_predicted_bits(const uint8_t *block, uint64_t step, uint32_t within)
{
    uint64_t bits = hls_duration_load(block, 0);
    if (within) {
        const uint64_t low = hls_duration_load(block, 1);
        const uint32_t ones = within < 64 ? (uint32_t)__builtin_popcountll(low & ((UINT64_C(1) << within) - 1))
            : (uint32_t)(__builtin_popcountll(low) +
                __builtin_popcountll(hls_duration_load(block, 2) & ((UINT64_C(1) << (within - 64)) - 1)));
        bits += step * within + ones;
    }
    return bits;
}

static inline bool hls_duration_at(const hls_duration_reader *reader, int32_t ordinal, double *value)
{
    if ((uint32_t)ordinal >= (uint32_t)reader->count)
        return false;
    int32_t slot = ordinal;
    if (reader->format.period) {
        const uint32_t period = (uint32_t)reader->format.period;
        slot = (period & (period - 1)) == 0 ? (int32_t)((uint32_t)ordinal & (period - 1))
            : (int32_t)((uint32_t)ordinal % period);
    } else if (reader->width) {
        const uint64_t position = (uint64_t)ordinal * reader->width;
        const uint8_t *ids = reader->payload + (size_t)reader->format.values * sizeof(double);
        slot = (int32_t)hls_duration_palette_id(ids, position, (1u << reader->width) - 1u);
        if (slot >= reader->format.values)
            return false;
    } else if (reader->format.values >= hls_duration_decimal_first) {
        const unsigned encoding = (unsigned)reader->format.values;
        *value = hls_duration_decimal_value(reader->payload + hls_duration_word_bytes, (uint32_t)ordinal,
            (int64_t)hls_duration_load(reader->payload, 0), (double)(int64_t)hls_duration_decimal_scale(encoding));
        return true;
    } else if (reader->format.values >= hls_duration_predicted) {
        const uint8_t *block = reader->payload + hls_duration_block_offset((uint32_t)ordinal);
        const uint32_t within = (uint32_t)ordinal & (hls_duration_block_rows - 1);
        const uint64_t bits = hls_duration_predicted_bits(block, hls_duration_load(reader->payload, 0), within);
        __builtin_memcpy(value, &bits, sizeof bits);
        return true;
    } else if (reader->format.values == hls_duration_common_byte) {
        uint64_t bits;
        __builtin_memcpy(&bits, reader->payload + 1 + (size_t)ordinal * 7, sizeof bits);
        bits = (bits & UINT64_C(0x00ffffffffffffff)) | (uint64_t)reader->payload[0] << 56;
        __builtin_memcpy(value, &bits, sizeof bits);
        return true;
    }
    __builtin_memcpy(value, reader->payload + (size_t)slot * sizeof *value, sizeof *value);
    return true;
}

#endif
