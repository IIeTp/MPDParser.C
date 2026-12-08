#ifndef MPD_DASH_X86_VECTOR_H
#define MPD_DASH_X86_VECTOR_H

#if defined(__clang__) && defined(__x86_64__)
#include <stdint.h>
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif

enum dash_x86_vector_level {
    dash_x86_vector_baseline = 1,
    dash_x86_vector_ssse3,
    dash_x86_vector_avx2
};

static inline void dash_x86_cpuid(int32_t leaf, int32_t subleaf, uint32_t registers[4])
{
#if defined(_MSC_VER)
    int32_t values[4];
    __cpuidex(values, leaf, subleaf);
    __builtin_memcpy(registers, values, sizeof values);
#else
    __cpuid_count((uint32_t)leaf, (uint32_t)subleaf, registers[0], registers[1], registers[2], registers[3]);
#endif
}

[[gnu::target("xsave")]] static uint64_t dash_x86_xcr0(void)
{
    return _xgetbv(0);
}

static inline enum dash_x86_vector_level dash_x86_vectors(void)
{
    uint32_t registers[4];
    dash_x86_cpuid(0, 0, registers);
    const uint32_t maximum_leaf = registers[0];
    if (maximum_leaf < 1)
        return dash_x86_vector_baseline;
    dash_x86_cpuid(1, 0, registers);
    const uint32_t cpu_features = registers[2];
    const uint32_t avx_features = UINT32_C(7) << 26;
    if (maximum_leaf >= 7 && (cpu_features & avx_features) == avx_features &&
        (dash_x86_xcr0() & 6) == 6) {
        dash_x86_cpuid(7, 0, registers);
        if (registers[1] & (UINT32_C(1) << 5))
            return dash_x86_vector_avx2;
    }
    return (cpu_features & (UINT32_C(1) << 9)) ? dash_x86_vector_ssse3 : dash_x86_vector_baseline;
}

#endif
#endif
