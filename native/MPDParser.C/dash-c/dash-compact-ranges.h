#ifndef DASH_COMPACT_RANGES_H
#define DASH_COMPACT_RANGES_H

#include "../mpd-dash-plan.h"

enum {
    dash_range_stride32 = 8,
    dash_range_stride64 = 12,
    dash_range_stride_full = 16,
    dash_range_plan32 = 2,
    dash_range_plan64 = 4,
    dash_range_plan_mask = dash_range_plan32 | dash_range_plan64
};

static_assert(sizeof(mpd_dash_list_range) == dash_range_stride_full, "Compact list range pair");

enum { dash_list_dictionary_entries = 256, dash_list_dictionary_slots = 512 };

static inline bool dash_range_stride_valid(int32_t stride)
{
    return stride == dash_range_stride32 || stride == dash_range_stride64 || stride == dash_range_stride_full;
}

static inline uint32_t dash_range_plan_flag(int32_t stride)
{
    return stride == dash_range_stride32 ? dash_range_plan32 : stride == dash_range_stride64 ? dash_range_plan64 : 0;
}

static inline int32_t dash_range_stride(uint32_t flags)
{
    switch (flags & dash_range_plan_mask) {
    case 0: return dash_range_stride_full;
    case dash_range_plan32: return dash_range_stride32;
    case dash_range_plan64: return dash_range_stride64;
    default: return 0;
    }
}

static inline bool dash_range_fits(int32_t stride, int64_t first, int64_t last)
{
    return stride == dash_range_stride_full || first < 0 ||
        ((uint64_t)(last - first) < UINT32_MAX && (stride != dash_range_stride32 || (uint64_t)first <= UINT32_MAX));
}

static inline void dash_store_range(mpd_dash_list_range *rows, int32_t index, int32_t stride, int64_t first,
    int64_t last)
{
    if (stride == dash_range_stride_full) {
        rows[index] = (mpd_dash_list_range){first, last};
        return;
    }
    uint8_t *bytes = (uint8_t *)rows + (size_t)index * (size_t)stride;
    const uint32_t length_minus_one = first >= 0 ? (uint32_t)(last - first) : UINT32_MAX;
    if (stride == dash_range_stride32) {
        const uint32_t start = (uint32_t)first;
        __builtin_memcpy(bytes, &start, sizeof start);
    } else {
        __builtin_memcpy(bytes, &first, sizeof first);
    }
    __builtin_memcpy(bytes + stride - sizeof length_minus_one, &length_minus_one, sizeof length_minus_one);
}

static inline mpd_dash_list_range dash_load_range(const mpd_dash_list_range *rows, int32_t index, int32_t stride)
{
    if (!rows)
        return (mpd_dash_list_range){-1, -1};
    if (stride == dash_range_stride_full)
        return rows[index];
    const uint8_t *bytes = (const uint8_t *)rows + (size_t)index * (size_t)stride;
    uint32_t length_minus_one;
    __builtin_memcpy(&length_minus_one, bytes + stride - sizeof length_minus_one, sizeof length_minus_one);
    if (length_minus_one == UINT32_MAX)
        return (mpd_dash_list_range){-1, -1};
    if (stride == dash_range_stride32) {
        uint32_t start;
        __builtin_memcpy(&start, bytes, sizeof start);
        return (mpd_dash_list_range){start, (int64_t)start + length_minus_one};
    }
    int64_t first;
    __builtin_memcpy(&first, bytes, sizeof first);
    if (first < 0 || first > INT64_MAX - length_minus_one)
        return (mpd_dash_list_range){-1, -1};
    return (mpd_dash_list_range){first, first + length_minus_one};
}

#endif
