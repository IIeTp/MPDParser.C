#ifndef MPD_LOG_STDERR_H
#define MPD_LOG_STDERR_H

// Optional stdio sink for applications using the freestanding parser.
#include "mpd-log.h"
#include <inttypes.h>
#include <stdio.h>

static inline void mpd_log_write_stderr(int32_t level, const char *component, const char *message, int32_t status)
{
    const char *label;
    switch (level) {
    case MPD_LOG_PANIC: label = "panic"; break;
    case MPD_LOG_FATAL: label = "fatal"; break;
    case MPD_LOG_ERROR: label = "error"; break;
    case MPD_LOG_WARNING: label = "warning"; break;
    case MPD_LOG_INFO: label = "info"; break;
    case MPD_LOG_VERBOSE: label = "verbose"; break;
    case MPD_LOG_DEBUG: label = "debug"; break;
    case MPD_LOG_TRACE: label = "trace"; break;
    default: label = "log"; break;
    }
    if (status)
        fprintf(stderr, "[%s] [%s] %s (status %" PRId32 ")\n", component, label, message, status);
    else
        fprintf(stderr, "[%s] [%s] %s\n", component, label, message);
}

#endif
