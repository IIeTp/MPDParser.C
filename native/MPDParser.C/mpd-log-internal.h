#ifndef MPD_LOG_INTERNAL_H
#define MPD_LOG_INTERNAL_H

#include "mpd-log.h"

typedef enum {
    MPD_LOG_DASH, MPD_LOG_HLS, MPD_LOG_HLS_VARIABLES, MPD_LOG_BOX, MPD_LOG_INDEX
} mpd_log_domain;

void mpd_log_emit(int32_t level, const char *component, const char *message, int32_t status);
int32_t mpd_log_result(mpd_log_domain domain, int32_t status, int32_t success_level,
    const char *component, const char *subject);
void mpd_log_fields(int32_t level, const char *component, const char *message, int32_t status,
    const char *name, int64_t value, const char *second_name, int64_t second_value);

static inline void mpd_log_values(int32_t level, const char *component, const char *message,
    const char *name, int64_t value, const char *second_name, int64_t second_value)
{
    mpd_log_fields(level, component, message, 0, name, value, second_name, second_value);
}

#endif
