#ifndef MPD_LOG_H
#define MPD_LOG_H

#include <stdint.h>

// FFmpeg severity values. A threshold includes all levels at or below it.
enum {
    MPD_LOG_QUIET = -8,
    MPD_LOG_PANIC = 0,
    MPD_LOG_FATAL = 8,
    MPD_LOG_ERROR = 16,
    MPD_LOG_WARNING = 24,
    MPD_LOG_INFO = 32,
    MPD_LOG_VERBOSE = 40,
    MPD_LOG_DEBUG = 48,
    MPD_LOG_TRACE = 56
};

// Component and message are NUL-terminated UTF-8 and valid during the callback.
// Status is the underlying return code, or zero for an informational event.
// Calls can overlap across threads.
typedef void (*mpd_log_callback)(int32_t level, const char *component, const char *message, int32_t status);

// The initial level is INFO. The callback is initially NULL and can be
// cleared with NULL. Keep replaced callbacks valid until concurrent parser
// calls have finished.
void mpd_log_set_level(int32_t level);
int32_t mpd_log_get_level(void);
void mpd_log_set_callback(mpd_log_callback callback);

#endif
