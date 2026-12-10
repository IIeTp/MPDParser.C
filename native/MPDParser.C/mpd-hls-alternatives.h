#ifndef MPD_HLS_ALTERNATIVES_H
#define MPD_HLS_ALTERNATIVES_H

#include "mpd-hls-resolved.h"

typedef struct {
    int32_t first_source, source_count;
} mpd_hls_source_group;

typedef struct {
    int32_t group, next_source, url_index;
} mpd_hls_source_ref;

typedef struct {
    uint64_t url_hash;
    mpd_hls_line attributes, type, rendition_group, redundant;
    int32_t kind, representative, bucket, next_in_bucket, tail;
} mpd_hls_source_scratch;

// Build an optional logical view of a streamed master without copying URL bytes.
// Allocate track_count entries in each of groups, sources and scratch, and keep
// these buffers disjoint from the master and its URL workspace. Pass the same
// effective URL used to read the master. Scratch can be released after this call.
// Returns the number of logical groups or a negative status. Group order follows
// the first occurrence in the master. Source indices are original track indices.
// next_source and url_index are -1 at the end of a chain and for an embedded
// rendition, respectively. url_index refers to the original, unchanged URL row.
// On a master read with urls NULL, pass urls NULL and all url_index values are -1.
//
// For strm.yandex.ru, a unique numeric redundant query parameter is ignored for
// comparison. All other URI bytes and declaring attributes participate in
// matching. Variants can refer to differently named rendition groups when
// their ordered members are equivalent. Each source retains its own original
// group references. An unparameterized source, if present, comes first.
// Other providers retain one group per declaration.
int32_t mpd_hls_group_yandex_sources_utf8(const mpd_hls_streamed_master *master,
    const mpd_hls_url_workspace *urls, mpd_hls_live_text effective_url, mpd_hls_source_group *groups,
    mpd_hls_source_ref *sources, mpd_hls_source_scratch *scratch, int32_t capacity);

typedef struct {
    mpd_hls_line url;  // A single resolved representative in the shared byte buffer.
    mpd_hls_line omit; // A query member to replace, relative to url.
} mpd_hls_source_url_template;

// Prepare one template per logical group of a streamed master. Singletons and
// query-only references resolve on demand. A NULL templates and bytes with
// zero byte capacity measures storage. Otherwise supply group_count template
// slots and the measured byte capacity. Returns bytes used or a negative status.
int32_t mpd_hls_prepare_source_urls_utf8(const mpd_hls_streamed_master *master, mpd_hls_live_text effective_url,
    const mpd_hls_source_group *groups, int32_t group_count, mpd_hls_source_url_template *templates,
    uint8_t *bytes, int32_t byte_capacity);

// Pass the original source index and templates[sources[source].group]. The
// shared bytes and the master remain alive. An embedded rendition has no URL.
// Output must be disjoint from the inputs. NULL output with zero capacity
// measures the URL. No terminating NUL is appended.
int32_t mpd_hls_write_source_url_utf8(const mpd_hls_streamed_master *master, mpd_hls_live_text effective_url,
    int32_t source, const mpd_hls_source_url_template *entry, mpd_hls_live_text shared, uint8_t *output, int32_t capacity);

#endif
