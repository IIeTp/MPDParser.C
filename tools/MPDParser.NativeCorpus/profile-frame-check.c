#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static const struct { _Atomic(uintptr_t) lo, hi, offset; } frame_rules[] = {
    {16, 20, 0}, {20, 25, sizeof(uintptr_t)}, {26, 34, 3 * sizeof(uintptr_t)},
    {37, 46, 511 * sizeof(uintptr_t)}
};
#include "corpus-frames.h"

static unsigned checks;

static void check(uintptr_t pc, uintptr_t sp, uintptr_t expected)
{
    ++checks;
    if (parser_return(pc, sp) != expected) {
        fprintf(stderr, "Incorrect parser return in frame test %u\n", checks);
        exit(EXIT_FAILURE);
    }
}

int main(void)
{
    const uintptr_t base = 4096;
    atomic_store(&frame_base, base);
    for (size_t size = 1; size <= 512; ++size) {
        uintptr_t *stack = malloc(size * sizeof *stack);
        if (!stack)
            exit(EXIT_FAILURE);
        const uintptr_t sp = (uintptr_t)stack;
        const uintptr_t top = (uintptr_t)(stack + size);
        for (size_t i = 0; i < size; ++i)
            stack[i] = base + 17 + i % 30;
        atomic_store(&frame_limit, top);
        for (uintptr_t pc = 0; pc <= 50; ++pc) {
            size_t index = size;
            if (pc >= 16 && pc < 20)
                index = 0;
            if (pc >= 20 && pc < 25)
                index = 1;
            if (pc >= 26 && pc < 34)
                index = 3;
            if (pc >= 37 && pc < 46)
                index = 511;
            check(base + pc, sp, index < size ? stack[index] : 0);
            check(base + pc, sp + 1, 0);
            check(base + pc, top, 0);
            check(base + pc, top + sizeof *stack, 0);
        }
        check(base - 1, sp, 0);
        for (uintptr_t ret = 0; ret <= 50; ++ret) {
            stack[0] = base + ret;
            check(base + 16, sp, ret > 16 && ret <= 46 ? stack[0] : 0);
        }
        atomic_store(&frame_limit, sp + sizeof *stack - 1);
        check(base + 16, sp, 0);
        free(stack);
    }
    printf("%u sampled frame boundary checks passed\n", checks);
    return 0;
}
