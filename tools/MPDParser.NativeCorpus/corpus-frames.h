#ifndef MPD_CORPUS_FRAMES_H
#define MPD_CORPUS_FRAMES_H

static _Atomic(uintptr_t) frame_base, frame_limit;

// The interrupted stack grows down from the still-active benchmark frame.
// Read one return slot only where the verified function has an RSP rule.
static uintptr_t parser_return(uintptr_t pc, uintptr_t sp)
{
    const uintptr_t base = atomic_load_explicit(&frame_base, memory_order_relaxed);
    const uintptr_t limit = atomic_load_explicit(&frame_limit, memory_order_relaxed);
    const size_t count = sizeof frame_rules / sizeof *frame_rules;
    const uintptr_t address = pc - base;
    size_t left = 0, right = count;
    while (left < right) {
        const size_t mid = left + (right - left) / 2;
        if (address < atomic_load_explicit(&frame_rules[mid].hi, memory_order_relaxed))
            right = mid;
        else
            left = mid + 1;
    }
    if (left == count || address < atomic_load_explicit(&frame_rules[left].lo, memory_order_relaxed))
        return 0;
    const uintptr_t offset = atomic_load_explicit(&frame_rules[left].offset, memory_order_relaxed);
    uintptr_t ret;
    if (sp >= limit || limit - sp < sizeof ret || offset > limit - sp - sizeof ret || sp % sizeof ret)
        return 0;
    __builtin_memcpy(&ret, (const void *)(sp + offset), sizeof ret);
    if (ret - base <= atomic_load_explicit(&frame_rules[0].lo, memory_order_relaxed) ||
        ret - base > atomic_load_explicit(&frame_rules[count - 1].hi, memory_order_relaxed))
        return 0;
    return ret;
}

#endif
