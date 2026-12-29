#ifndef MPD_PROFILE_H
#define MPD_PROFILE_H

// Only the separate work-counting build calls the Linux corpus runner.
// The Release library has no counters, imports or changes to its public ABI.
#if defined(MPD_CORPUS_WORK)
#include <stddef.h>
[[gnu::weak]] void mpd_corpus_work(const char *operation, size_t bytes);
#define mpd_profile_work(op, size) mpd_corpus_work((op), (size_t)(size))
#else
#define mpd_profile_work(op, size) ((void)0)
#endif

#endif
