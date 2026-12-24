#include "mpd-log-internal.h"
#include "mpd-decimal-integer.h"
#include "mpd-dash-compact.h"
#include "mpd-dash-plan.h"
#include "mpd-dash-utf8.h"
#include "mpd-hls-remote.h"
#include "media-c/mpd_media.h"

#include <stdatomic.h>

static _Atomic(int32_t) log_level = MPD_LOG_INFO;
static _Atomic(mpd_log_callback) log_callback;
static_assert(MPD_DASH_CAPACITY == MPD_HLS_CAPACITY, "Parser capacity status");

void mpd_log_set_level(int32_t level)
{
    atomic_store_explicit(&log_level, level, memory_order_relaxed);
}

int32_t mpd_log_get_level(void)
{
    return atomic_load_explicit(&log_level, memory_order_relaxed);
}

void mpd_log_set_callback(mpd_log_callback callback)
{
    atomic_store_explicit(&log_callback, callback, memory_order_release);
}

void mpd_log_emit(int32_t level, const char *component, const char *message, int32_t status)
{
    const mpd_log_callback callback = atomic_load_explicit(&log_callback, memory_order_acquire);
    if (callback && level <= mpd_log_get_level())
        callback(level, component, message, status);
}

static char *append_text(char *out, const char *end, const char *text)
{
    while (out < end && *text)
        *out++ = *text++;
    return out;
}

static char *append_value(char *out, const char *end, const char *name, int64_t value)
{
    uint8_t digits[21];
    uint8_t *const last = digits + sizeof digits - 1;
    *last = 0;
    const uint64_t bits = (uint64_t)value;
    uint8_t *first = mpd_write_u64_decimal(last, value < 0 ? UINT64_C(0) - bits : bits);
    if (value < 0)
        *--first = '-';
    out = append_text(out, end, name);
    out = append_text(out, end, "=");
    return append_text(out, end, (const char *)first);
}

[[gnu::noinline]] static void write_fields(int32_t level, const char *component, const char *message, int32_t status,
    const char *name, int64_t value, const char *second_name, int64_t second_value)
{
    const mpd_log_callback callback = atomic_load_explicit(&log_callback, memory_order_acquire);
    if (!callback)
        return;
    char line[192] = {0};
    const char *end = line + sizeof line - 1;
    char *out = append_text(line, end, message);
    out = append_text(out, end, " (");
    out = append_value(out, end, name, value);
    if (second_name) {
        out = append_text(out, end, ", ");
        out = append_value(out, end, second_name, second_value);
    }
    out = append_text(out, end, ")");
    *out = '\0';
    callback(level, component, line, status);
}

void mpd_log_fields(int32_t level, const char *component, const char *message, int32_t status,
    const char *name, int64_t value, const char *second_name, int64_t second_value)
{
    if (!atomic_load_explicit(&log_callback, memory_order_relaxed) || level > mpd_log_get_level())
        return;
    write_fields(level, component, message, status, name, value, second_name, second_value);
}

typedef struct {
    int32_t level;
    const char *reason;
} log_outcome;

static log_outcome dash_outcome(int32_t status, int32_t success_level)
{
    switch (status) {
    case MPD_DASH_CAPACITY: return (log_outcome){MPD_LOG_TRACE, "workspace too small"};
    case MPD_DASH_UNSUPPORTED_DECLARATION: return (log_outcome){MPD_LOG_ERROR, "unsupported XML declaration"};
    case MPD_DASH_DEPTH: return (log_outcome){MPD_LOG_ERROR, "XML nesting limit exceeded"};
    case MPD_DASH_DUPLICATE_ATTRIBUTE: return (log_outcome){MPD_LOG_ERROR, "duplicate XML attribute"};
    case MPD_DASH_ITEM_LIMIT: return (log_outcome){MPD_LOG_ERROR, "item or range limit exceeded"};
    case MPD_DASH_COMPACT_UNSUPPORTED:
    case MPD_DASH_RANGE_STORAGE_UNSUPPORTED:
        return (log_outcome){MPD_LOG_TRACE, "requested compact representation unavailable"};
    default: return status < 0 ? (log_outcome){MPD_LOG_ERROR, "invalid MPD data or arguments"}
                              : (log_outcome){success_level, "completed"};
    }
}

static log_outcome hls_outcome(mpd_log_domain domain, int32_t status, int32_t success_level)
{
    switch (status) {
    case MPD_HLS_CAPACITY: return (log_outcome){MPD_LOG_TRACE, "workspace too small"};
    case MPD_HLS_MEDIA_UNSUPPORTED:
        return domain == MPD_LOG_HLS_VARIABLES
            ? (log_outcome){MPD_LOG_ERROR, "expanded playlist limit exceeded"}
            : (log_outcome){MPD_LOG_VERBOSE, "playlist requires a different reader"};
    case MPD_HLS_LIVE_MISSING_HISTORY:
        return (log_outcome){MPD_LOG_WARNING, "delta history unavailable, reload the full playlist"};
    case MPD_HLS_LIVE_STALE:
        return (log_outcome){MPD_LOG_VERBOSE, "older media sequence, ignoring update"};
    case MPD_HLS_REMOTE_LOAD_FAILED: return (log_outcome){MPD_LOG_ERROR, "playlist download failed"};
    default: return status < 0 ? (log_outcome){MPD_LOG_ERROR, "invalid playlist data or arguments"}
                              : (log_outcome){success_level, "completed"};
    }
}

static log_outcome media_outcome(mpd_log_domain domain, int32_t status, int32_t success_level)
{
    if (status == 0)
        return (log_outcome){success_level, "parsed"};
    if (domain == MPD_LOG_BOX) {
        if (status == MPD_BOX_CAPACITY)
            return (log_outcome){MPD_LOG_TRACE, "workspace too small"};
        if (status == MPD_BOX_LIMIT)
            return (log_outcome){MPD_LOG_ERROR, "box, depth or payload limit exceeded"};
        return (log_outcome){MPD_LOG_ERROR, "malformed box data or arguments"};
    }
    switch (status) {
    case MPD_INDEX_CAPACITY: return (log_outcome){MPD_LOG_TRACE, "workspace too small"};
    case MPD_INDEX_MISSING: return (log_outcome){MPD_LOG_TRACE, "index not found in the supplied bytes"};
    case MPD_INDEX_UNSUPPORTED: return (log_outcome){MPD_LOG_VERBOSE, "index layout not supported"};
    case MPD_INDEX_LIMIT: return (log_outcome){MPD_LOG_ERROR, "index limit exceeded"};
    default: return (log_outcome){MPD_LOG_ERROR, "malformed index data or arguments"};
    }
}

[[gnu::noinline]] static int32_t write_result(mpd_log_domain domain, int32_t status, int32_t success_level,
    const char *component, const char *subject)
{
    const mpd_log_callback callback = atomic_load_explicit(&log_callback, memory_order_acquire);
    if (!callback)
        return status;
    log_outcome outcome = domain == MPD_LOG_DASH ? dash_outcome(status, success_level)
        : domain == MPD_LOG_HLS || domain == MPD_LOG_HLS_VARIABLES ? hls_outcome(domain, status, success_level)
        : media_outcome(domain, status, success_level);
    if (outcome.level <= mpd_log_get_level()) {
        char line[192] = {0};
        const char *end = line + sizeof line - 1;
        char *out = append_text(line, end, subject);
        out = append_text(out, end, ": ");
        *append_text(out, end, outcome.reason) = '\0';
        callback(outcome.level, component, line, status);
    }
    return status;
}

int32_t mpd_log_result(mpd_log_domain domain, int32_t status, int32_t success_level,
    const char *component, const char *subject)
{
    if (!atomic_load_explicit(&log_callback, memory_order_relaxed) || mpd_log_get_level() < MPD_LOG_PANIC)
        return status;
    [[clang::musttail]] return write_result(domain, status, success_level, component, subject);
}
