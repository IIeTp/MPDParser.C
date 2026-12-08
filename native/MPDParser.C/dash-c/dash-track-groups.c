#include "../mpd-dash-utf8.h"
#include "../mpd-bytes.h"

#include <stddef.h>
#include <stdint.h>

// Key interning and per-period counting are separate passes and use the same scratch table.
static_assert(sizeof(mpd_dash_group_input) == 12, "DASH track group input ABI");
static_assert(sizeof(mpd_dash_group_slot) == 16, "DASH track group hash ABI");

static inline uint64_t mix_hash(uint64_t value)
{
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

static uint64_t hash_key(const uint8_t *keys, mpd_dash_group_input input, uint64_t seed)
{
    uint64_t hash = seed ^ UINT64_C(0xcbf29ce484222325);
    for (int32_t i = 0; i < input.length; ++i) {
        hash ^= keys[input.offset + i];
        hash *= UINT64_C(0x100000001b3);
    }

    return mix_hash(hash);
}

static int keys_equal(const uint8_t *keys, mpd_dash_group_input left, mpd_dash_group_input right)
{
    if (left.length != right.length)
        return 0;
    if (left.offset == right.offset)
        return 1;

    return mpd_matching_prefix(keys + left.offset, keys + right.offset, left.length) == (size_t)left.length;
}

// The table remains at most half full, so an unsuccessful probe finds an empty slot.
static int32_t intern_keys(const uint8_t *keys, const mpd_dash_group_input *input, int32_t count, uint64_t seed,
    mpd_dash_group_slot *table, uint32_t mask, int32_t *ids)
{
    int32_t key_count = 0;
    int32_t previous_offset = -1;
    int32_t previous_length = -1;
    for (int32_t index = 0; index < count; ++index) {
        mpd_dash_group_input item = input[index];
        if (item.offset == previous_offset && item.length == previous_length) {
            ids[index] = ids[index - 1];
            continue;
        }
        previous_offset = item.offset;
        previous_length = item.length;
        uint64_t hash = hash_key(keys, item, seed);
        uint32_t position = (uint32_t)hash & mask;
        for (;;) {
            mpd_dash_group_slot *slot = table + position;
            if (slot->key.first == 0) {
                slot->key.hash = hash;
                slot->key.first = index + 1;
                slot->key.id = key_count++;
                ids[index] = slot->key.id;
                break;
            }

            if (slot->key.hash == hash && keys_equal(keys, item, input[slot->key.first - 1])) {
                ids[index] = slot->key.id;
                break;
            }

            position = (position + 1) & mask;
        }
    }

    return key_count;
}

static void count_ranks(const mpd_dash_group_input *input, int32_t count, uint64_t seed,
    mpd_dash_group_slot *table, uint32_t mask, const int32_t *keys, int32_t *ranks, int32_t *key_widths)
{
    for (int32_t index = 0; index < count; ++index) {
        int32_t key = keys[index];
        int32_t period = input[index].period;
        uint64_t pair = (uint64_t)(uint32_t)key << 32 | (uint32_t)period;
        uint32_t position = (uint32_t)mix_hash(pair ^ seed) & mask;
        for (;;) {
            mpd_dash_group_slot *slot = table + position;
            if (slot->rank.key == 0) {
                slot->rank.key = key + 1;
                slot->rank.period = period;
                slot->rank.count = 1;
                ranks[index] = 0;
                if (key_widths[key] == 0)
                    key_widths[key] = 1;
                break;
            }

            if (slot->rank.key == key + 1 && slot->rank.period == period) {
                ranks[index] = slot->rank.count++;
                if (slot->rank.count > key_widths[key])
                    key_widths[key] = slot->rank.count;
                break;
            }

            position = (position + 1) & mask;
        }
    }
}

static void count_ordered_ranks(const mpd_dash_group_input *input, int32_t count, mpd_dash_group_slot *table,
    const int32_t *keys, int32_t *ranks, int32_t *key_widths)
{
    for (int32_t index = 0; index < count; ++index) {
        const int32_t key = keys[index];
        const int32_t period = input[index].period;
        mpd_dash_group_slot *slot = table + key;
        if (slot->rank.period != period) {
            slot->rank.period = period;
            slot->rank.count = 0;
        }
        ranks[index] = slot->rank.count++;
        if (slot->rank.count > key_widths[key])
            key_widths[key] = slot->rank.count;
    }
}

static int32_t write_singleton_groups(int32_t count, int32_t *offsets, int32_t *members)
{
    for (int32_t i = 0; i < count; ++i) {
        offsets[i] = i;
        members[i] = i;
    }
    offsets[count] = count;
    return count;
}

static bool buffers_overlap(const void *first, size_t first_bytes, const void *second, size_t second_bytes)
{
    const uintptr_t a = (uintptr_t)first, b = (uintptr_t)second;
    return a <= b ? b - a < first_bytes : a - b < second_bytes;
}

int32_t mpd_group_dash_tracks_utf8(const uint8_t *keys, int32_t key_length,
    const mpd_dash_group_input *input, int32_t count, uint64_t seed, mpd_dash_group_slot *table,
    int32_t table_capacity, int32_t *scratch, int32_t scratch_length, int32_t *offsets, int32_t offset_capacity,
    int32_t *members, int32_t member_capacity)
{
    if (key_length < 0 || (key_length > 0 && !keys) || !input || count <= 0 ||
        !table || table_capacity <= 0 || (table_capacity & (table_capacity - 1)) != 0 ||
        count > table_capacity / 2 || !scratch || count > scratch_length / 4 ||
        !offsets || offset_capacity <= count || !members || member_capacity < count)
        return -1;

    const int32_t first_period = input[0].period;
    int32_t previous_period = first_period;
    bool single_period = true;
    bool ordered = true;
    for (int32_t i = 0; i < count; ++i) {
        mpd_dash_group_input item = input[i];
        if (item.offset < 0 || item.length < 0 || item.offset > key_length - item.length)
            return -1;
        single_period &= item.period == first_period;
        ordered &= item.period >= previous_period;
        previous_period = item.period;
    }

    // Every rank within one period is a separate group in declaration order.
    if (single_period)
        return write_singleton_groups(count, offsets, members);

    int32_t *ids = scratch;
    int32_t *ranks = ids + count;
    int32_t *key_starts = ranks + count;
    int32_t *group_for_rank = key_starts + count;
    const uint32_t minimum = (uint32_t)count * 2;
    const uint32_t active = UINT32_C(1) << (32 - __builtin_clz(minimum - 1));
    const size_t table_bytes = (size_t)active * sizeof(*table);
    const uint32_t mask = active - 1;
    __builtin_memset(table, 0, table_bytes);
    const int32_t key_count = intern_keys(keys, input, count, seed, table, mask, ids);
    if (key_count == count) {
        const size_t member_bytes = (size_t)count * sizeof(*members);
        const size_t offset_bytes = member_bytes + sizeof(*offsets);
        const size_t scratch_bytes = 4 * member_bytes;
        const size_t input_bytes = (size_t)count * sizeof(*input);
        // Distinct keys have rank zero and take groups in declaration order.
        // Keep the original writes when temporary storage can alias inputs or outputs.
        if (!buffers_overlap(offsets, offset_bytes, members, member_bytes) &&
            !buffers_overlap(scratch, scratch_bytes, offsets, offset_bytes) &&
            !buffers_overlap(scratch, scratch_bytes, members, member_bytes) &&
            !buffers_overlap(table, table_bytes, scratch, scratch_bytes) &&
            !buffers_overlap(table, table_bytes, offsets, offset_bytes) &&
            !buffers_overlap(table, table_bytes, members, member_bytes) &&
            !buffers_overlap(input, input_bytes, scratch, scratch_bytes) &&
            !buffers_overlap(input, input_bytes, table, table_bytes) &&
            (key_length == 0 || (!buffers_overlap(keys, (size_t)key_length, scratch, scratch_bytes) &&
                !buffers_overlap(keys, (size_t)key_length, table, table_bytes))))
            return write_singleton_groups(count, offsets, members);
    }
    __builtin_memset(key_starts, 0, (size_t)key_count * sizeof(*key_starts));
    if (ordered) {
        __builtin_memset(table, 0, (size_t)key_count * sizeof(*table));
        count_ordered_ranks(input, count, table, ids, ranks, key_starts);
    } else {
        __builtin_memset(table, 0, table_bytes);
        count_ranks(input, count, seed, table, mask, ids, ranks, key_starts);
    }

    int32_t total_groups = 0;
    for (int32_t key = 0; key < key_count; ++key) {
        int32_t width = key_starts[key];
        key_starts[key] = total_groups;
        total_groups += width;
    }

    // For one key and one period, the n-th occurrence takes that key's n-th group.
    // Assign global group numbers when a pair is first visited in the original order.
    __builtin_memset(group_for_rank, 0, (size_t)total_groups * sizeof(*group_for_rank));
    __builtin_memset(offsets, 0, ((size_t)total_groups + 1) * sizeof(*offsets));
    int32_t next_group = 0;
    for (int32_t index = 0; index < count; ++index) {
        int32_t *group = group_for_rank + key_starts[ids[index]] + ranks[index];
        if (*group == 0)
            *group = ++next_group;

        ranks[index] = *group - 1;
        ++offsets[*group];
    }

    for (int32_t group = 0; group < total_groups; ++group) {
        offsets[group + 1] += offsets[group];
        ids[group] = offsets[group];
    }

    for (int32_t index = 0; index < count; ++index)
        members[ids[ranks[index]]++] = index;

    return total_groups;
}
