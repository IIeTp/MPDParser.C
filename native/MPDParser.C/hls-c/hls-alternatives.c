#include "../mpd-hls-alternatives.h"
#include "../mpd-log-internal.h"
#include "mpd_hls.h"
#include "../mpd-bytes.h"
#include "../mpd-url-internal.h"

static_assert(sizeof(mpd_hls_source_group) == 8 && sizeof(mpd_hls_source_ref) == 12, "HLS source grouping ABI");
static_assert(sizeof(mpd_hls_source_scratch) == 64, "HLS source grouping workspace ABI");
static_assert(sizeof(mpd_hls_source_url_template) == 16, "HLS source URL template ABI");

static bool span_equal(mpd_url_span a, mpd_url_span b)
{
    return a.length == b.length && mpd_bytes_equal(a.bytes, b.bytes, a.length);
}

static mpd_url_span slice(const uint8_t *base, mpd_hls_line line)
{
    return (mpd_url_span){base + line.start, (size_t)line.length};
}

#define TOKEN(span, text) ((span).length == sizeof(text) - 1 && \
    mpd_bytes_equal((span).bytes, (const uint8_t *)(text), sizeof(text) - 1))

static bool yandex_authority(mpd_url_parts parts)
{
    static const char authority[] = "strm.yandex.ru";
    return parts.has_authority && mpd_match_ascii_prefix(parts.authority.bytes, parts.authority.length,
        authority, sizeof(authority) - 1, true) && parts.authority.length == sizeof(authority) - 1;
}

static bool provider_url(mpd_hls_live_text url)
{
    if (!url.bytes || url.length <= 0)
        return false;
    mpd_url_base base;
    mpd_url_prepare_base(&base, url.bytes, (size_t)url.length);
    return yandex_authority(base.parts) && (TOKEN(base.parts.scheme, "https") || TOKEN(base.parts.scheme, "http"));
}

static bool provider_reference(mpd_url_span uri)
{
    if (!mpd_url_has_scheme(uri) && (uri.length < 2 || uri.bytes[0] != '/' || uri.bytes[1] != '/'))
        return true;
    mpd_url_base base;
    mpd_url_prepare_base(&base, uri.bytes, uri.length);
    return yandex_authority(base.parts) &&
        (!base.parts.scheme.length || TOKEN(base.parts.scheme, "https") || TOKEN(base.parts.scheme, "http"));
}

static bool decimal_value(const uint8_t *begin, const uint8_t *end)
{
    if (begin == end)
        return false;
    for (; begin != end; ++begin)
        if ((unsigned)(*begin - '0') > 9)
            return false;
    return true;
}

// Omit one query member and its separator for comparison. Never edit the URL.
static mpd_hls_line redundant_parameter(mpd_url_span uri)
{
    const uint8_t *begin = uri.bytes, *end = begin + uri.length;
    const uint8_t *query = mpd_find_either_byte(begin, end, '?', '#');
    mpd_hls_line omit = {(int32_t)uri.length, 0};
    if (query == end || *query != '?')
        return omit;

    end = mpd_find_either_byte(query + 1, end, '#', '#');
    for (const uint8_t *parameter = query + 1; parameter != end;) {
        const uint8_t *next = mpd_find_either_byte(parameter, end, '&', '&');
        const uint8_t *name_end = mpd_find_either_byte(parameter, next, '=', '=');
        const mpd_url_span name = {parameter, (size_t)(name_end - parameter)};
        if (TOKEN(name, "redundant")) {
            if (omit.length != 0 || name_end == next || !decimal_value(name_end + 1, next))
                return (mpd_hls_line){(int32_t)uri.length, 0};
            const bool first_of_many = parameter == query + 1 && next != end;
            const uint8_t *left = first_of_many ? parameter : parameter - 1;
            const uint8_t *right = first_of_many ? next + 1 : next;
            omit = (mpd_hls_line){(int32_t)(left - begin), (int32_t)(right - left)};
        }
        parameter = next == end ? end : next + 1;
    }
    return omit;
}

static uint64_t hash_bytes(uint64_t hash, const uint8_t *bytes, size_t length)
{
    for (size_t i = 0; i < length; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    return hash;
}

static uint64_t uri_hash(mpd_url_span uri, mpd_hls_line omit, int32_t kind)
{
    const size_t tail = (size_t)omit.start + (size_t)omit.length;
    const uint64_t seed = UINT64_C(14695981039346656037) ^ (uint32_t)kind;
    return hash_bytes(hash_bytes(seed, uri.bytes, (size_t)omit.start), uri.bytes + tail, uri.length - tail);
}

static bool same_uri(mpd_url_span a, mpd_hls_line skip_a, mpd_url_span b, mpd_hls_line skip_b)
{
    if (skip_a.start > skip_b.start) {
        const mpd_url_span uri = a;
        const mpd_hls_line skip = skip_a;
        a = b;
        skip_a = skip_b;
        b = uri;
        skip_b = skip;
    }
    const size_t first = (size_t)skip_a.start, second = (size_t)skip_b.start;
    const size_t omit_a = (size_t)skip_a.length, omit_b = (size_t)skip_b.length;
    const size_t length = a.length - omit_a;
    if (length != b.length - omit_b)
        return false;
    return mpd_bytes_equal(a.bytes, b.bytes, first) &&
        mpd_bytes_equal(a.bytes + first + omit_a, b.bytes + first, second - first) &&
        mpd_bytes_equal(a.bytes + second + omit_a, b.bytes + second + omit_b, length - second);
}

static const char *group_type(mpd_url_span key)
{
    if (TOKEN(key, "AUDIO"))
        return "AUDIO";
    if (TOKEN(key, "VIDEO"))
        return "VIDEO";
    if (TOKEN(key, "SUBTITLES"))
        return "SUBTITLES";
    if (TOKEN(key, "CLOSED-CAPTIONS"))
        return "CLOSED-CAPTIONS";
    return NULL;
}

typedef struct {
    const uint8_t *text;
    const mpd_hls_streamed_master_ref *tracks;
    mpd_hls_source_scratch *scratch;
    int32_t count;
} source_catalog;

static bool same_fields(const source_catalog *catalog, mpd_url_span a, mpd_url_span b, bool rendition);

static int32_t next_rendition(const source_catalog *catalog, int32_t start, mpd_url_span group, mpd_url_span type)
{
    for (int32_t i = start; i < catalog->count; ++i) {
        const mpd_hls_source_scratch *item = catalog->scratch + i;
        if (item->kind == MPD_HLS_EVENT_MEDIA && span_equal(slice(catalog->text, item->rendition_group), group) &&
            span_equal(slice(catalog->text, item->type), type))
            return i;
    }
    return catalog->count;
}

static bool same_rendition(const source_catalog *catalog, int32_t i, int32_t j)
{
    const mpd_hls_source_scratch *a = catalog->scratch + i, *b = catalog->scratch + j;
    if (a->representative == b->representative)
        return true;
    // Embedded renditions have no request to group and inherit the selected variant's source.
    return catalog->tracks[i].track.uri.length == 0 && catalog->tracks[j].track.uri.length == 0 &&
        same_fields(catalog, slice(catalog->text, a->attributes), slice(catalog->text, b->attributes), true);
}

static bool same_group(const source_catalog *catalog, mpd_url_span a, mpd_url_span b, mpd_url_span type)
{
    int32_t i = next_rendition(catalog, 0, a, type);
    int32_t j = next_rendition(catalog, 0, b, type);
    if (i == catalog->count || j == catalog->count)
        return false;
    for (; i != catalog->count && j != catalog->count;) {
        if (!same_rendition(catalog, i, j))
            return false;
        i = next_rendition(catalog, i + 1, a, type);
        j = next_rendition(catalog, j + 1, b, type);
    }
    return i == j;
}

static bool next_field(mpd_url_span attributes, const uint8_t **cursor, mpd_hls_attribute *field, bool rendition)
{
    const uint8_t *end = attributes.bytes + attributes.length;
    while (mpd_hls_next_attribute(attributes.bytes, end, cursor, field)) {
        const mpd_url_span key = {attributes.bytes + field->key_start, (size_t)field->key_length};
        if (!(rendition && (TOKEN(key, "URI") || TOKEN(key, "GROUP-ID"))))
            return true;
    }
    return false;
}

static bool same_field(const source_catalog *catalog, mpd_url_span a, mpd_hls_attribute left,
    mpd_url_span b, mpd_hls_attribute right, mpd_url_span key, bool rendition)
{
    const mpd_url_span first = {a.bytes + left.value_start, (size_t)left.value_length};
    const mpd_url_span second = {b.bytes + right.value_start, (size_t)right.value_length};
    const bool quoted = first.bytes[-1] == '"';
    if (quoted != (second.bytes[-1] == '"'))
        return false;
    if (span_equal(first, second))
        return true;
    const char *type = rendition || !quoted ? NULL : group_type(key);
    return type && same_group(catalog, first, second, (mpd_url_span){(const uint8_t *)type, key.length});
}

static mpd_url_span field_key(mpd_url_span attributes, mpd_hls_attribute field)
{
    return (mpd_url_span){attributes.bytes + field.key_start, (size_t)field.key_length};
}

static bool same_reordered_fields(const source_catalog *catalog, mpd_url_span a, mpd_url_span b, bool rendition)
{
    const uint8_t *cursor_a = a.bytes;
    mpd_hls_attribute left, right;
    uint64_t used = 0;
    unsigned matched = 0;
    while (next_field(a, &cursor_a, &left, rendition)) {
        const mpd_url_span key = field_key(a, left);
        const uint8_t *cursor_b = b.bytes;
        unsigned index = 0;
        bool found = false;
        while (next_field(b, &cursor_b, &right, rendition)) {
            if (index == 64)
                return false;
            const uint64_t mask = UINT64_C(1) << index++;
            if (!(used & mask) && span_equal(key, field_key(b, right)) &&
                same_field(catalog, a, left, b, right, key, rendition)) {
                used |= mask;
                found = true;
                break;
            }
        }
        if (!found)
            return false;
        ++matched;
    }
    const uint8_t *cursor_b = b.bytes;
    unsigned count = 0;
    while (next_field(b, &cursor_b, &right, rendition))
        if (++count > matched)
            return false;
    return count == matched;
}

// Attribute order carries no meaning. Matching ordered lists needs one walk.
static bool same_fields(const source_catalog *catalog, mpd_url_span a, mpd_url_span b, bool rendition)
{
    if (span_equal(a, b))
        return true;
    const uint8_t *cursor_a = a.bytes, *cursor_b = b.bytes;
    mpd_hls_attribute left, right;
    while (next_field(a, &cursor_a, &left, rendition)) {
        if (!next_field(b, &cursor_b, &right, rendition))
            return false;
        const mpd_url_span key = field_key(a, left);
        if (!span_equal(key, field_key(b, right)))
            return same_reordered_fields(catalog, a, b, rendition);
        if (!same_field(catalog, a, left, b, right, key, rendition))
            return false;
    }
    return !next_field(b, &cursor_b, &right, rendition);
}

static bool track_attributes(const source_catalog *catalog, int32_t index, int32_t source_length)
{
    const mpd_hls_streamed_master_ref *track = catalog->tracks + index;
    mpd_hls_source_scratch *item = catalog->scratch + index;
    const mpd_hls_line uri = track->track.uri;
    if (track->attributes_line_start < 0 || track->attributes_line_start >= source_length ||
        uri.start < 0 || uri.start > source_length || uri.length < 0 || uri.length > source_length - uri.start)
        return false;
    mpd_hls_event event;
    if (!mpd_hls_read_master_track_tag_at(catalog->text, catalog->text + source_length,
        catalog->text + track->attributes_line_start, &event))
        return false;
    item->kind = event.kind;
    item->attributes = (mpd_hls_line){event.value_start, event.value_length};

    if (item->kind == MPD_HLS_EVENT_MEDIA) {
        const uint8_t *cursor = catalog->text + event.value_start, *end = cursor + event.value_length;
        mpd_hls_attribute attribute;
        while (mpd_hls_next_attribute(catalog->text, end, &cursor, &attribute)) {
            const mpd_url_span key = {catalog->text + attribute.key_start, (size_t)attribute.key_length};
            if (TOKEN(key, "TYPE"))
                item->type = (mpd_hls_line){attribute.value_start, attribute.value_length};
            else if (TOKEN(key, "GROUP-ID"))
                item->rendition_group = (mpd_hls_line){attribute.value_start, attribute.value_length};
        }
    }

    if (uri.length > 0) {
        const mpd_url_span value = slice(catalog->text, uri);
        item->redundant = redundant_parameter(value);
        if (provider_reference(value)) {
            const uint64_t hash = uri_hash(value, item->redundant, item->kind);
            item->url_hash = hash ? hash : UINT64_C(1);
        } else {
            item->redundant = (mpd_hls_line){uri.length, 0};
        }
    }
    return true;
}

static bool same_source(const source_catalog *catalog, int32_t i, int32_t j, bool rendition)
{
    const mpd_hls_source_scratch *a = catalog->scratch + i, *b = catalog->scratch + j;
    return a->kind == b->kind && a->url_hash == b->url_hash &&
        same_uri(slice(catalog->text, catalog->tracks[i].track.uri), a->redundant,
            slice(catalog->text, catalog->tracks[j].track.uri), b->redundant) &&
        same_fields(catalog, slice(catalog->text, a->attributes), slice(catalog->text, b->attributes), rendition);
}

static void group_sources(const source_catalog *catalog, bool renditions)
{
    for (int32_t i = 0; i < catalog->count; ++i) {
        mpd_hls_source_scratch *item = catalog->scratch + i;
        if (item->url_hash == 0 || (item->kind == MPD_HLS_EVENT_MEDIA) != renditions)
            continue;
        const int32_t bucket = (int32_t)(item->url_hash % (uint32_t)catalog->count);
        mpd_hls_source_scratch *head = catalog->scratch + bucket;
        int32_t candidate = head->bucket;
        while (candidate >= 0 && !same_source(catalog, i, candidate, renditions))
            candidate = catalog->scratch[candidate].next_in_bucket;
        if (candidate >= 0) {
            item->representative = candidate;
        } else {
            item->next_in_bucket = head->bucket;
            head->bucket = i;
        }
    }
}

static int32_t link_sources(int32_t count, mpd_hls_source_group *groups, mpd_hls_source_ref *sources,
    mpd_hls_source_scratch *scratch, bool grouped)
{
    int32_t group_count = 0;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t representative = grouped ? scratch[i].representative : i;
        if (representative == i) {
            groups[group_count] = (mpd_hls_source_group){i, 1};
            sources[i].group = group_count++;
            if (grouped)
                scratch[i].tail = i;
            continue;
        }

        const int32_t group_index = sources[representative].group;
        sources[i].group = group_index;
        mpd_hls_source_group *group = groups + group_index;
        const int32_t first = group->first_source;
        if (scratch[i].redundant.length == 0 && scratch[first].redundant.length > 0) {
            sources[i].next_source = first;
            group->first_source = i;
        } else {
            sources[scratch[representative].tail].next_source = i;
            scratch[representative].tail = i;
        }
        ++group->source_count;
    }
    return group_count;
}

static int32_t build_source_groups(const mpd_hls_streamed_master *master,
    const mpd_hls_url_workspace *urls, mpd_hls_live_text effective_url, mpd_hls_source_group *groups,
    mpd_hls_source_ref *sources, mpd_hls_source_scratch *scratch, int32_t capacity)
{
    if (!master || capacity < 0 || master->document.playlist.track_count < 0 ||
        master->document.url_count < 0 || (urls && master->document.url_count > urls->row_capacity) ||
        (!urls && master->document.url_count != 0))
        return MPD_HLS_INVALID;
    const mpd_hls_document *document = &master->document.playlist;
    const int32_t count = document->track_count;
    if (count > capacity)
        return MPD_HLS_CAPACITY;
    if (count == 0)
        return 0;
    if (!groups || !sources || !scratch || !master->tracks || !document->source || document->source_length <= 0 ||
        (master->document.url_count > 0 && (!urls || !urls->rows)))
        return MPD_HLS_INVALID;

    for (int32_t i = 0; i < count; ++i)
        sources[i] = (mpd_hls_source_ref){i, -1, -1};
    if (urls) {
        for (int32_t i = 0; i < master->document.url_count; ++i) {
            const mpd_hls_resolved_url *row = urls->rows + i;
            if (row->kind != MPD_HLS_URL_TRACK)
                continue;
            if (row->source_index < 0 || row->source_index >= count || sources[row->source_index].url_index >= 0)
                return MPD_HLS_INVALID;
            sources[row->source_index].url_index = i;
        }
    }

    const source_catalog catalog = {document->source, master->tracks, scratch, count};
    bool group = false;
    if (provider_url(effective_url)) {
        for (int32_t i = 0; i < count; ++i) {
            scratch[i] = (mpd_hls_source_scratch){.representative = i, .bucket = -1};
            if (!track_attributes(&catalog, i, document->source_length))
                return MPD_HLS_INVALID;
            group |= scratch[i].redundant.length > 0;
        }
    }
    if (group) {
        group_sources(&catalog, true);
        group_sources(&catalog, false);
    }
    return link_sources(count, groups, sources, scratch, group);
}

int32_t mpd_hls_group_yandex_sources_utf8(const mpd_hls_streamed_master *master,
    const mpd_hls_url_workspace *urls, mpd_hls_live_text effective_url, mpd_hls_source_group *groups,
    mpd_hls_source_ref *sources, mpd_hls_source_scratch *scratch, int32_t capacity)
{
    const int32_t count = build_source_groups(master, urls, effective_url, groups, sources, scratch, capacity);
    if (count < 0)
        return mpd_log_result(MPD_LOG_HLS, count, MPD_LOG_VERBOSE, "hls.master", "HLS source grouping");
    if (count < master->document.playlist.track_count)
        mpd_log_values(MPD_LOG_VERBOSE, "hls.master", "Grouped alternate HLS sources",
            "tracks", count, "sources", master->document.playlist.track_count);
    return count;
}

static bool fits_slice(mpd_hls_line line, int32_t length)
{
    return line.start >= 0 && line.start <= length && line.length >= 0 && line.length <= length - line.start;
}

static mpd_url_span source_uri(const mpd_hls_streamed_master *master, int32_t source)
{
    const mpd_hls_document *document = &master->document.playlist;
    if (!master->tracks || !document->source || source < 0 || source >= document->track_count)
        return (mpd_url_span){0};
    const mpd_hls_line uri = master->tracks[source].track.uri;
    if (!fits_slice(uri, document->source_length) || uri.length == 0)
        return (mpd_url_span){0};
    const uint8_t *begin = document->source + uri.start, *end = begin + uri.length;
    mpd_trim_utf8(&begin, &end);
    return (mpd_url_span){begin, (size_t)(end - begin)};
}

int32_t mpd_hls_prepare_source_urls_utf8(const mpd_hls_streamed_master *master, mpd_hls_live_text effective_url,
    const mpd_hls_source_group *groups, int32_t group_count, mpd_hls_source_url_template *templates,
    uint8_t *bytes, int32_t byte_capacity)
{
    if (!master || group_count < 0 || group_count > master->document.playlist.track_count ||
        (group_count && !groups) || effective_url.length < 0 || (effective_url.length && !effective_url.bytes) ||
        byte_capacity < 0 || (byte_capacity && !bytes) || (!templates && bytes))
        return MPD_HLS_INVALID;

    mpd_url_base base;
    mpd_url_prepare_base(&base, effective_url.bytes, (size_t)effective_url.length);
    int32_t used = 0;
    for (int32_t i = 0; i < group_count; ++i) {
        if (templates)
            templates[i] = (mpd_hls_source_url_template){0};
        if (groups[i].source_count == 1)
            continue;
        const mpd_url_span uri = source_uri(master, groups[i].first_source);
        // References without an explicit path may inherit the base query.
        if (!uri.length || uri.bytes[0] == '?' || uri.bytes[0] == '#')
            continue;

        if (templates && (!bytes || used >= byte_capacity))
            return MPD_HLS_CAPACITY;
        uint8_t *output = templates ? bytes + used : NULL;
        const int32_t length = mpd_url_resolve_from_base(&base, uri.bytes, (int32_t)uri.length,
            MPD_URL_HLS, output, templates ? byte_capacity - used : 0);
        if (length < 0)
            return length;
        if (length > INT32_MAX - used)
            return MPD_HLS_CAPACITY;
        if (templates) {
            const uint8_t *suffix = mpd_find_either_byte(uri.bytes, uri.bytes + uri.length, '?', '#');
            const size_t suffix_length = (size_t)(uri.bytes + uri.length - suffix);
            // Only reuse a resolved URL whose query and fragment were preserved.
            if (suffix_length <= (size_t)length && mpd_bytes_equal(suffix,
                output + (size_t)length - suffix_length, suffix_length)) {
                const mpd_hls_line omit = redundant_parameter((mpd_url_span){output, (size_t)length});
                templates[i] = (mpd_hls_source_url_template){{used, length}, omit};
            }
        }
        used += length;
    }
    return used;
}

// Copy a span of the representative after virtually removing its query member.
static void copy_shared_url(uint8_t *output, const uint8_t *base, mpd_hls_line omit, int32_t start, int32_t length)
{
    if (start < omit.start) {
        const int32_t before = omit.start - start;
        const int32_t head = before < length ? before : length;
        __builtin_memcpy(output, base + start, (size_t)head);
        output += head;
        start += head;
        length -= head;
    }
    if (length > 0)
        __builtin_memcpy(output, base + start + omit.length, (size_t)length);
}

int32_t mpd_hls_write_source_url_utf8(const mpd_hls_streamed_master *master, mpd_hls_live_text effective_url,
    int32_t source, const mpd_hls_source_url_template *entry, mpd_hls_live_text shared, uint8_t *output, int32_t capacity)
{
    if (!master || !entry || capacity < 0 || (!output && capacity) || !fits_slice(entry->url, shared.length) ||
        !fits_slice(entry->omit, entry->url.length) || (entry->url.length && !shared.bytes))
        return MPD_HLS_INVALID;
    const mpd_url_span uri = source_uri(master, source);
    if (!uri.length)
        return MPD_HLS_INVALID;
    if (entry->url.length == 0)
        return mpd_resolve_url_utf8(effective_url.bytes, effective_url.length, uri.bytes, (int32_t)uri.length,
            MPD_URL_HLS, output, capacity);

    const mpd_hls_line member = redundant_parameter(uri);
    const int32_t length = entry->url.length - entry->omit.length;
    const int32_t tail = (int32_t)uri.length - member.start - member.length;
    if (tail > length || member.length > INT32_MAX - length)
        return MPD_HLS_INVALID;
    const int32_t needed = length + member.length;
    if (!output)
        return needed;
    if (needed > capacity)
        return MPD_HLS_CAPACITY;

    const uint8_t *base = shared.bytes + entry->url.start;
    const int32_t head = length - tail;
    copy_shared_url(output, base, entry->omit, 0, head);
    if (member.length)
        __builtin_memcpy(output + head, uri.bytes + member.start, (size_t)member.length);
    copy_shared_url(output + head + member.length, base, entry->omit, head, tail);
    return needed;
}
