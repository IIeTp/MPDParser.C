// Link only into the counting runner and its corresponding shared library.
// The linker redirects out-of-line transfers. Inlined moves stay untouched.
#include <stddef.h>

[[gnu::weak]] void mpd_corpus_transfer(const char *operation, size_t bytes, const void *from);
void *__real_memcpy(void *dest, const void *src, size_t bytes);
void *__real_memmove(void *dest, const void *src, size_t bytes);
void *__real_memset(void *dest, int value, size_t bytes);

void *__wrap_memcpy(void *dest, const void *src, size_t bytes)
{
    mpd_corpus_transfer("transfer.memcpy", bytes, __builtin_return_address(0));
    return __real_memcpy(dest, src, bytes);
}

void *__wrap_memmove(void *dest, const void *src, size_t bytes)
{
    mpd_corpus_transfer("transfer.memmove", bytes, __builtin_return_address(0));
    return __real_memmove(dest, src, bytes);
}

void *__wrap_memset(void *dest, int value, size_t bytes)
{
    mpd_corpus_transfer("transfer.memset", bytes, __builtin_return_address(0));
    return __real_memset(dest, value, bytes);
}
