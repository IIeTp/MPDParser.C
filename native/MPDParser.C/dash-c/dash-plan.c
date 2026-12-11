#include "../mpd-dash-recipe.h"
#include "../mpd-bytes.h"
#include "../mpd-dash-live.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-log-internal.h"
#include "../mpd-url-internal.h"
#include "../mpd-url-numeric.h"
#include "../mpd-utf8.h"
#include "dash-template-internal.h"
#include "dash-timeline.h"
#include "dash-reference-selection.h"
#include "dash-live-internal.h"
#include "dash-plan-internal.h"
#include "dash-file.h"
#include "dash-compact-ranges.h"
#include "dash-list-anchors.h"
#include "dash-url-entropy.h"

#include <stdckdint.h>

enum { scratch_spans = 5, recipe_scratch_spans = 3, ticks_per_second = 10000000, minimum_bound_segments = 16 };

// A tagged layout stores the shared prefix in bits 0..15 and suffix in 16..30.
// Untagged rows keep the original full-width prefix representation.
#define LIST_SUFFIX_TAG UINT32_C(0x80000000)
#define LIST_ENTROPY_PACKET UINT32_C(0x80000001)
enum { list_prefix_max = UINT16_MAX, list_suffix_max = UINT16_MAX >> 1 };
enum { affix_list_encoding = 1u, entropy_list_encoding = 8u };

static_assert(sizeof(mpd_dash_compact_run) == 24, "Compact DASH run ABI");
static_assert(sizeof(mpd_dash_compact_run) == sizeof(mpd_dash_timeline_run) &&
    alignof(mpd_dash_compact_run) == alignof(mpd_dash_timeline_run), "Shared DASH compact run storage");

typedef struct {
    const uint8_t *text;
    int32_t length;
} slice;

typedef struct {
    const mpd_dash_recipe_workspace *work;
    mpd_dash_recipe_plan *result;
    const mpd_dash_compact_run *previous_runs;
    int32_t previous_run_count;
    bool *reused_runs;
    bool sequence;
} template_recipe;

typedef struct {
    int64_t period_bound;
    int32_t timeline, period, first, last, budget, max_references, max_declarations;
    bool clocked;
} prepared_timeline_key;

enum { cached_base_max = 512 };

typedef struct {
    uint8_t input[cached_base_max], resolved[cached_base_max];
    int32_t root, tokens[3], count, size, input_length, resolved_length;
    int64_t availability_offset;
    bool root_read, clocked, explicit_offset, declared;
    dash_base_selection selections[dash_shared_base_scope_count];
} prepared_base_url;

typedef struct {
    const mpd_xml_token *media, *timescale, *presentation_time_offset, *start_number, *duration;
    const mpd_xml_token *initialization, *index, *availability_time_offset;
} template_attributes;

typedef struct {
    template_attributes attributes;
    int64_t scale, offset, first_number, duration;
    int32_t element, related, inherited, timeline, scratch_capacity;
    bool clocked;
} prepared_template_scope;

enum { cached_template_bytes = 256, cached_template_parts = 8 };

typedef struct {
    const mpd_xml_token *token;
    uint8_t base[cached_template_bytes], source[cached_template_bytes];
    mpd_dash_template_part parts[cached_template_parts];
    int32_t base_length, length, part_count, scratch_size, timing;
    bool uses_time;
} prepared_template;

enum { cached_raw_timeline_rows = 64, minimum_periodic_timeline_rows = 4096 };

typedef struct {
    mpd_dash_timeline_run rows[cached_raw_timeline_rows];
    int32_t timeline, count, next_ordinal, following_ordinal, seed_count;
} prepared_raw_timeline;

typedef struct {
    prepared_timeline_key key;
    mpd_dash_live_timing timing;
    dash_timeline_window window;
    mpd_dash_live_range available;
    dash_addressing_cache addressing;
    dash_period_scan duration_scan, start_scan;
    prepared_base_url base_url;
    prepared_template_scope template_scope;
    prepared_template *compiled_templates;
    prepared_raw_timeline *raw_timeline;
    dash_timeline_index timeline_index;
} prepared_timeline;

typedef struct {
    mpd_dash_stream_list_slot *slots;
    int32_t slot_count;
    mpd_dash_segment_visitor callback;
    void *context;
    mpd_dash_stream_list_fragment_fn fragment;
} stream_list_visit;

typedef struct {
    const mpd_dash_stream_snapshot *snapshot;
    uint8_t *input;
    int32_t input_capacity;
    const stream_list_visit *visit;
} stream_list_input;

typedef struct {
    mpd_dash_packed_list_plan *result;
    const mpd_dash_compact_list_workspace *rows;
    mpd_dash_affine_list_plan *affine;
    dash_list_anchors *anchors;
    int32_t range_stride;
    bool share_suffix;
    const mpd_dash_dictionary_list_workspace *dictionary;
    uint16_t *dictionary_slots;
    int32_t *dictionary_count;
} packed_list_output;

typedef struct {
    uint8_t *url;
    int32_t capacity, emitted;
    mpd_dash_segment_visitor callback;
    void *context;
    const mpd_dash_stream_snapshot *source_snapshot;
    const mpd_dash_stream_workspace *stream;
} template_track_visit;

typedef struct {
    const mpd_dash_document *doc;
    const mpd_dash_snapshot *snapshot;
    const mpd_dash_plan_options *options;
    const mpd_dash_plan_workspace *work;
    const mpd_dash_list_plan_workspace *list;
    const mpd_dash_compact_workspace *compact;
    mpd_dash_compact_plan *compact_result;
    const template_recipe *recipe;
    const packed_list_output *packed_list;
    const stream_list_input *stream;
    template_track_visit *template_visit;
    prepared_timeline *prepared;
    mpd_dash_track_plan result;
    mpd_dash_track track;
    int32_t size;
    int32_t first, last;
    slice base;
    int64_t availability_offset;
    bool explicit_offset, reuse_base_scratch;
} plan;

static slice source_slice(const uint8_t *source, int32_t source_length, int32_t offset, int32_t length)
{
    if (!source || (uint32_t)offset > (uint32_t)source_length || (uint32_t)length > (uint32_t)(source_length - offset))
        return (slice){0};
    return (slice){source + offset, length};
}

static slice text_at(const plan *p, int32_t offset, int32_t length)
{
    return source_slice(p->doc->source, p->doc->source_length, offset, length);
}

static const mpd_xml_token *attribute(const plan *p, int32_t element, const char *name, int32_t length)
{
    if (element <= 0 || element >= p->doc->token_count)
        return NULL;
    for (int32_t i = element + 1; i < p->doc->token_count && p->snapshot->tokens[i].kind == MPD_XML_ATTRIBUTE; ++i) {
        const mpd_xml_resolved *resolved = p->snapshot->names + i;
        if (resolved->namespace_id == 0 &&
            dash_xml_local_is(p->doc->source, p->doc->source_length, resolved, name, length))
            return p->snapshot->tokens + i;
    }
    return NULL;
}

static inline int32_t child_end(const plan *p, int32_t element)
{
    return dash_xml_content_end(p->snapshot->tokens, p->snapshot->names, p->doc->token_count, element);
}

static int32_t child_kind(const plan *p, int32_t parent, int32_t kind)
{
    if (parent == 0)
        return 0;
    int32_t end = child_end(p, parent);
    if (end < 0)
        return end;
    for (int32_t i = parent + 1; i < end;) {
        if (p->snapshot->tokens[i].kind == MPD_XML_OPEN &&
            p->snapshot->names[i].namespace_id == 1 && p->snapshot->names[i].kind == kind)
            return i;
        i = dash_xml_next_child(p->snapshot->tokens, p->snapshot->names, i, end);
        if (i < 0)
            return i;
    }
    return 0;
}

static uint8_t *buffer(const plan *p, int index)
{
    return p->work->scratch + (size_t)p->size * (unsigned)index;
}

static inline bool needs_xml_attribute_decode(slice value)
{
    int32_t i = 0;
#if defined(__SSE2__)
    if (value.length >= 64) {
        const __m128i ampersand = _mm_set1_epi8('&');
        const __m128i carriage_return = _mm_set1_epi8('\r');
        const __m128i line_feed = _mm_set1_epi8('\n');
        const __m128i tab = _mm_set1_epi8('\t');
        do {
            const __m128i input = _mm_loadu_si128((const __m128i_u *)(value.text + i));
            const __m128i whitespace = _mm_or_si128(_mm_cmpeq_epi8(input, carriage_return),
                _mm_or_si128(_mm_cmpeq_epi8(input, line_feed), _mm_cmpeq_epi8(input, tab)));
            if (_mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi8(input, ampersand), whitespace)))
                return true;
            i += 16;
        } while (value.length - i >= 16);
    }
#endif
    for (; i < value.length; ++i) {
        const uint8_t ch = value.text[i];
        if (ch == '&' || ch == '\r' || ch == '\n' || ch == '\t')
            return true;
    }
    return false;
}

static slice token_bytes(const plan *p, const mpd_xml_token *token)
{
    if (!token)
        return (slice){0};
    slice raw = text_at(p, token->offset, token->length);
    return raw.text ? raw : (slice){.length = -1};
}

static int32_t decode_bytes_into(slice raw, uint8_t *dest, int32_t capacity, slice *value)
{
    if (raw.length < 0)
        return MPD_DASH_INVALID;
    if (needs_xml_attribute_decode(raw)) {
        int32_t size = mpd_decode_dash_xml_value_utf8(raw.text, raw.length, dest, capacity, 1);
        if (size < 0)
            return size;
        raw = (slice){dest, size};
    }
    *value = raw;
    return 0;
}

static int32_t decode_bytes(const plan *p, slice raw, uint8_t *dest, slice *value)
{
    return decode_bytes_into(raw, dest, p->size, value);
}

static int32_t decode(const plan *p, const mpd_xml_token *token, uint8_t *dest, slice *value)
{
    return decode_bytes(p, token_bytes(p, token), dest, value);
}

static slice trim(slice value)
{
    if (value.length > 0) {
        const uint8_t *end = value.text + value.length;
        mpd_trim_utf8(&value.text, &end);
        value.length = (int32_t)(end - value.text);
    }
    return value;
}

static int32_t element_text(const plan *p, int32_t element, uint8_t *dest, slice *text)
{
    int32_t end = child_end(p, element);
    if (end < 0)
        return end;
    int32_t used = 0;
    for (int32_t i = element + 1; i < end; ++i) {
        const mpd_xml_token *token = p->snapshot->tokens + i;
        if (token->kind == MPD_XML_OPEN)
            return MPD_DASH_INVALID;
        if (token->kind != MPD_XML_TEXT && token->kind != MPD_XML_CDATA)
            continue;
        int32_t cdata = token->kind == MPD_XML_CDATA;
        slice raw = text_at(p, token->offset, token->length);
        if (!raw.text || (cdata && raw.length < 12))
            return MPD_DASH_INVALID;
        int32_t count = mpd_decode_dash_xml_value_utf8(raw.text + (cdata ? 9 : 0), raw.length - (cdata ? 12 : 0),
            dest + used, p->size - used, cdata ? 2 : 0);
        if (count < 0)
            return count;
        used += count;
    }
    *text = trim((slice){dest, used});
    return 0;
}

static int32_t save_url(plan *p, slice url, mpd_dash_location *location)
{
    if (url.length > p->work->url_capacity - p->result.url_bytes)
        return MPD_DASH_CAPACITY;
    int32_t offset = p->result.url_bytes;
    if (url.length > 0)
        __builtin_memcpy(p->work->urls + offset, url.text, (size_t)url.length);
    p->result.url_bytes += url.length;
    *location = (mpd_dash_location){.offset = offset, .length = url.length};
    return 0;
}

static int32_t resolved_url(plan *p, const mpd_url_base *base, slice source, mpd_dash_location *location)
{
    if (source.length == 0) {
        *location = p->result.base_url;
        return 0;
    }

    int32_t used = p->result.url_bytes;
    int32_t available = p->work->url_capacity - used;
    uint8_t *output = available > 0 ? p->work->urls + used : NULL;
    int32_t count = base
        ? mpd_url_resolve_from_base(base, source.text, source.length, MPD_URL_DASH, output, available)
        : mpd_resolve_url_utf8(p->base.text, p->base.length, source.text, source.length, MPD_URL_DASH, output, available);
    if (count < 0)
        return count;
    if (count > available)
        return MPD_DASH_CAPACITY;
    *location = (mpd_dash_location){.offset = used, .length = count};
    p->result.url_bytes += count;
    return 0;
}

static void accumulate_offset(plan *p, int64_t offset)
{
    if (p->availability_offset == INT64_MAX || offset == INT64_MAX) {
        p->availability_offset = INT64_MAX;
    } else if (p->availability_offset == INT64_MIN || offset == INT64_MIN) {
        p->availability_offset = INT64_MIN;
    } else {
        int64_t sum;
        p->availability_offset = ckd_add(&sum, p->availability_offset, offset)
            ? (offset < 0 ? INT64_MIN + 1 : INT64_MAX - 1) : sum;
    }
}

static int32_t add_offset(plan *p, const mpd_xml_token *token)
{
    slice raw;
    int32_t status = decode(p, token, buffer(p, 2), &raw);
    if (status < 0)
        return status;
    int64_t flags;
    if (mpd_dash_parse_availability_offset_utf8(raw.text, raw.length, &flags)) {
        accumulate_offset(p, flags);
        p->explicit_offset = true;
    }
    return 0;
}

[[gnu::always_inline]] static inline int32_t resolve_base(plan *p, dash_xml_view view,
    const int32_t *first_base_urls, bool *declared, prepared_base_url *cache)
{
    int32_t selected[4];
    int32_t count = 0;
    if (first_base_urls) {
        const int32_t root = cache && cache->root_read ? cache->root :
            dash_xml_find_child(view, p->doc->root, MPD_DASH_BASEURL);
        if (root < 0)
            return root;
        if (cache) {
            cache->root = root;
            cache->root_read = true;
        }
        if (root > 0)
            selected[count++] = root;
        for (int32_t i = 0; i < 3; ++i) {
            const int32_t child = first_base_urls[i];
            if (child < 0)
                return child;
            if (child > 0)
                selected[count++] = child;
        }
    } else {
        const mpd_dash_track track = p->track;
        const int32_t scopes[4] = {p->doc->root, track.period, track.adaptation, track.representation};
        const int32_t scope_count = track.representation > 0 ? 4 : 3;
        count = cache ? dash_select_base_urls_cached(view, scopes, scope_count,
            p->options->alternative, selected, cache->selections) :
            mpd_dash_select_base_urls_utf8(view.text, view.text_length, view.tokens, view.names,
                view.token_count, scopes, scope_count, p->options->alternative, selected);
        if (count < 0)
            return count;
    }
    p->base = (slice){p->options->effective_url, p->options->effective_url_length};
    const slice input = p->base;
    const bool clocked = p->options->now_utc_ticks > 0;
    const int32_t rep = p->track.representation;
    int32_t prefix = 0, index = 0;
    if (cache && count > 0 && input.length <= cached_base_max) {
        // A Representation-local BaseURL remains specific to its track.
        prefix = count;
        const int32_t last = selected[count - 1];
        if (rep > 0 && last > rep && last < view.names[rep].after_token)
            --prefix;

        if (prefix > 0 && cache->count == prefix && cache->size == p->size && cache->clocked == clocked &&
            cache->input_length == input.length &&
            mpd_matching_prefix(cache->input, input.text, (size_t)input.length) == (size_t)input.length &&
            mpd_matching_prefix((const uint8_t *)cache->tokens, (const uint8_t *)selected,
                (size_t)prefix * sizeof(*selected)) == (size_t)prefix * sizeof(*selected)) {
            p->base = (slice){cache->resolved, cache->resolved_length};
            p->availability_offset = cache->availability_offset;
            p->explicit_offset = cache->explicit_offset;
            *declared = cache->declared;
            index = prefix;
        }
    }
    int active = 0;
    for (int32_t i = index; i < count; ++i) {
        slice reference;
        int32_t status = element_text(p, selected[i], buffer(p, 2), &reference);
        if (status < 0)
            return status;
        if (reference.length > 0) {
            uint8_t *dest = buffer(p, active);
            int32_t length = mpd_resolve_url_utf8(p->base.text, p->base.length, reference.text, reference.length,
                                                 MPD_URL_DASH, dest, p->size);
            if (length < 0)
                return length;
            p->base = (slice){dest, length};
            active ^= 1;
            *declared = true;
        }

        if (clocked) {
            const mpd_xml_token *offset = attribute(p, selected[i], "availabilityTimeOffset", 22);
            if (offset && (status = add_offset(p, offset)) < 0)
                return status;
        }
        if (i + 1 == prefix && p->base.length <= cached_base_max) {
            // Keep owned bytes so later requests can reuse caller scratch and URL storage.
            if (input.length > 0)
                __builtin_memcpy(cache->input, input.text, (size_t)input.length);
            if (p->base.length > 0)
                __builtin_memcpy(cache->resolved, p->base.text, (size_t)p->base.length);
            __builtin_memcpy(cache->tokens, selected, (size_t)prefix * sizeof(*selected));
            cache->count = prefix;
            cache->size = p->size;
            cache->input_length = input.length;
            cache->resolved_length = p->base.length;
            cache->availability_offset = p->availability_offset;
            cache->clocked = clocked;
            cache->explicit_offset = p->explicit_offset;
            cache->declared = *declared;
        }
    }
    return save_url(p, p->base, &p->result.base_url);
}

static int32_t read_base(plan *p, dash_xml_view view, const int32_t *first_base_urls, bool *declared)
{
    return resolve_base(p, view, first_base_urls, declared, NULL);
}

static int32_t read_base_cached(plan *p, dash_xml_view view, const int32_t *first_base_urls, bool *declared)
{
    return resolve_base(p, view, first_base_urls, declared, &p->prepared->base_url);
}

static int64_t integer(slice value, int64_t fallback)
{
    value = trim(value);
    int64_t parsed;
    return value.length > 0 && mpd_read_decimal_i64(value.text, value.text + value.length, true, &parsed)
        ? parsed : fallback;
}

static int32_t attr_integer(const plan *p, const mpd_xml_token *token, int64_t fallback, int64_t *result)
{
    slice value;
    int32_t status = decode(p, token, buffer(p, 2), &value);
    if (status < 0)
        return status;
    *result = integer(value, fallback);
    return 0;
}

static int32_t attr_duration(const plan *p, const mpd_xml_token *token, int64_t *result)
{
    slice value;
    int32_t status = decode(p, token, buffer(p, 2), &value);
    if (status < 0)
        return status;

    *result = integer(value, 0);
    // Some encoders serialize an integer duration using decimal or scientific notation.
    if (*result == 0 && value.length > 0)
        mpd_parse_decimal_integer_utf8(value.text, value.text + value.length, result);
    return 0;
}

static inline void set_range(int64_t first, int64_t last, mpd_dash_location *location)
{
    if (first >= 0 && last >= first && last - first < INT64_MAX) {
        location->first_byte = first;
        location->last_byte = last;
        location->flags |= MPD_DASH_LOCATION_RANGE;
    }
}

static void read_range(slice range, mpd_dash_location *location)
{
    int64_t first, last;
    if (range.length >= 3 && mpd_parse_dash_range_utf8(range.text, range.length, &first, &last))
        set_range(first, last, location);
}

static int32_t read_location_values(const plan *p, slice media, slice range_token,
    slice *reference, slice *range)
{
    int32_t status = decode_bytes(p, media, buffer(p, 2), reference);
    if (status >= 0)
        status = decode_bytes(p, range_token, buffer(p, 3), range);
    if (status >= 0)
        *reference = trim(*reference);
    return status;
}

static int32_t save_location(plan *p, slice reference, slice range,
    bool require_value, const mpd_url_base *base, mpd_dash_location *location)
{
    if (require_value && reference.length == 0 && trim(range).length == 0)
        return 0;
    int32_t status = resolved_url(p, base, reference, location);
    if (status >= 0)
        read_range(range, location);
    return status;
}

static int32_t location_from_values(plan *p, slice media, slice range_token,
    bool require_value, const mpd_url_base *base, mpd_dash_location *location)
{
    slice reference, range;
    int32_t status = read_location_values(p, media, range_token, &reference, &range);
    return status < 0 ? status : save_location(p, reference, range, require_value, base, location);
}

static int32_t location_from_attributes(plan *p, int32_t element, const char *media, int32_t media_length,
    const char *range_name, int32_t range_length, bool require_value, const mpd_url_base *base, mpd_dash_location *location)
{
    if (element == 0)
        return 0;
    return location_from_values(p, token_bytes(p, attribute(p, element, media, media_length)),
        token_bytes(p, attribute(p, element, range_name, range_length)), require_value, base, location);
}

static int32_t base_plan(plan *p, const mpd_dash_addressing *address)
{
    p->result.media = p->result.base_url;
    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names, p->doc->source_length, p->doc->token_count};
    const int32_t scopes[] = {address->element,
        dash_xml_find_child(xml, p->track.adaptation, MPD_DASH_SEGMENTBASE),
        dash_xml_find_child(xml, p->track.period, MPD_DASH_SEGMENTBASE)};
    const mpd_xml_token *timescale = NULL, *offset = NULL, *index_range = NULL;
    int32_t init = 0, index = 0;
    for (size_t i = 0; i < sizeof scopes / sizeof *scopes; ++i) {
        const int32_t scope = scopes[i];
        if (scope < 0)
            return scope;
        if (!scope || (i > 0 && scope == address->element))
            continue;
        if (!timescale)
            timescale = attribute(p, scope, "timescale", 9);
        if (!offset)
            offset = attribute(p, scope, "presentationTimeOffset", 22);
        if (!init) {
            init = child_kind(p, scope, MPD_DASH_INITIALIZATION);
            if (init < 0)
                return init;
        }
        if (!index && !index_range) {
            index = i == 0 ? address->related : dash_xml_find_child(xml, scope, MPD_DASH_REPRESENTATIONINDEX);
            if (index < 0)
                return index;
            if (!index)
                index_range = attribute(p, scope, "indexRange", 10);
        }
    }

    int32_t status = attr_integer(p, timescale, 1, &p->result.timescale);
    if (status >= 0)
        status = attr_integer(p, offset, 0, &p->result.presentation_time_offset);
    if (status < 0)
        return status;
    if (p->result.timescale <= 0)
        p->result.timescale = 1;

    mpd_url_base prepared;
    const mpd_url_base *base = NULL;
    if (init != 0 && index) {
        slice reference, range;
        status = read_location_values(p, token_bytes(p, attribute(p, init, "sourceURL", 9)),
            token_bytes(p, attribute(p, init, "range", 5)), &reference, &range);
        if (status < 0)
            return status;
        if (reference.length > 0 && !mpd_url_has_scheme((mpd_url_span){reference.text, (size_t)reference.length})) {
            mpd_url_prepare_base(&prepared, p->base.text, (size_t)p->base.length);
            base = &prepared;
        }
        status = save_location(p, reference, range, true, base, &p->result.initialization);
    } else {
        status = location_from_attributes(p, init, "sourceURL", 9, "range", 5, true, NULL, &p->result.initialization);
    }
    if (status < 0)
        return status;
    if (index) {
        return location_from_attributes(p, index, "sourceURL", 9, "range", 5, false, base, &p->result.index);
    }

    slice range;
    status = decode(p, index_range, buffer(p, 2), &range);
    if (status < 0)
        return status;
    mpd_dash_location location = p->result.base_url;
    read_range(range, &location);
    if (location.flags)
        p->result.index = location;
    return 0;
}

static int32_t decode_list_range(const plan *p, slice raw, slice *range)
{
    const bool streamed_packed = p->stream && p->packed_list;
    return decode_bytes_into(raw, buffer(p, streamed_packed ? 2 : 3), p->size * (streamed_packed ? 3 : 1), range);
}

static int32_t read_list_range(const plan *p, slice raw, mpd_dash_location *location)
{
    if (raw.length == 0)
        return 0;
    int64_t first, last;
    // Two plain decimal endpoints cannot contain XML whitespace or a reference.
    if (dash_read_short_range_utf8(raw.text, raw.length, &first, &last)) {
        set_range(first, last, location);
        return 0;
    }
    slice range;
    const int32_t status = decode_list_range(p, raw, &range);
    if (status >= 0)
        read_range(range, location);
    return status;
}

static int32_t read_packed_list_values(const plan *p, slice media, slice range_token,
    int32_t literal, slice *reference, slice *range)
{
    if (!p->stream || !p->packed_list)
        return read_location_values(p, media, range_token, reference, range);
    // The previous raw URL has already been compared. Reuse its two spans
    // for normalization, while the range may use all three later spans.
    int32_t status = 0;
    if (literal == media.length && literal >= 0) {
        *reference = media;
    } else if (literal > 0) {
        if (literal > 2 * p->size)
            return MPD_DASH_CAPACITY;
        uint8_t *destination = buffer(p, 0);
        const int32_t suffix = mpd_decode_dash_xml_value_utf8(media.text + literal, media.length - literal,
            destination + literal, 2 * p->size - literal, 1);
        if (suffix < 0)
            return suffix;
        __builtin_memcpy(destination, media.text, (size_t)literal);
        *reference = (slice){destination, literal + suffix};
    } else {
        status = decode_bytes_into(media, buffer(p, 0), 2 * p->size, reference);
    }
    if (status >= 0)
        status = decode_list_range(p, range_token, range);
    if (status >= 0)
        *reference = trim(*reference);
    return status;
}

static int32_t validate_list_url_length(const mpd_url_base *base, slice reference)
{
    // In sizing mode the resolver can fail only when the URI exceeds INT32_MAX.
    // It borrows from the base and reference, with room here for an added scheme and slash.
    if (reference.length == 0 || (uint64_t)base->raw.length + (uint32_t)reference.length + 8 <= INT32_MAX)
        return 0;
    return mpd_url_resolve_from_base(base, reference.text, reference.length, MPD_URL_DASH, NULL, 0);
}

static int32_t validate_list_tail(const plan *p, const mpd_url_base *base, slice media, slice range_token, int32_t literal)
{
    slice reference, range;
    int32_t status = read_packed_list_values(p, media, range_token, literal, &reference, &range);
    return status < 0 ? status : validate_list_url_length(base, reference);
}

static void list_row_attributes(const plan *p, int32_t element, const mpd_xml_token **media,
    const mpd_xml_token **range)
{
    const mpd_xml_token *tokens = p->snapshot->tokens;
    for (int32_t i = element + 1; i < p->doc->token_count && tokens[i].kind == MPD_XML_ATTRIBUTE; ++i) {
        const mpd_xml_resolved *name = p->snapshot->names + i;
        if (name->namespace_id != 0)
            continue;
        if (!*media && name->local_length == 5 &&
            dash_xml_local_is(p->doc->source, p->doc->source_length, name, "media", 5))
            *media = tokens + i;
        else if (!*range && name->local_length == 10 &&
            dash_xml_local_is(p->doc->source, p->doc->source_length, name, "mediaRange", 10))
            *range = tokens + i;
        if (*media && *range)
            break;
    }
}

typedef struct {
    int32_t child, end;
    int32_t run_position, run_end;
    dash_stream_cursor replay;
    int32_t replay_end, run_index, literal;
    slice replay_notes;
    slice replay_prefix;
    int32_t owned_media_run;
    bool replay_common_media_prefix, replay_literal, replay_equal_media, reused_media;
} list_row_cursor;

static int32_t first_list_run(const plan *p, int32_t element)
{
    if (!p->stream)
        return 0;
    const mpd_dash_stream_snapshot *snapshot = p->stream->snapshot;
    const int32_t offset = p->snapshot->tokens[element].offset;
    int32_t first = 0, last = snapshot->run_count;
    // The projected snapshot associates these runs with XML tokens in order.
    while (first < last) {
        const int32_t middle = first + (last - first) / 2;
        if (snapshot->runs[middle].xml_offset <= offset)
            first = middle + 1;
        else
            last = middle;
    }
    return first;
}

static slice list_attribute_bytes(const uint8_t *source, const mpd_xml_token *token)
{
    return token->kind == MPD_XML_ATTRIBUTE ? (slice){source + token->offset, token->length} : (slice){0};
}

static slice list_replay_notes(const plan *p, int32_t child, const mpd_dash_stream_list_run *run)
{
    const slice notes = token_bytes(p, attribute(p, child, DASH_REPLAY_ATTRIBUTE,
        sizeof DASH_REPLAY_ATTRIBUTE - 1));
    return notes.length > 1 && (notes.length - 1) % dash_replay_record_bytes == 0 &&
        (notes.length - 1) / dash_replay_record_bytes == run->rows ? notes : (slice){0};
}

static unsigned list_replay_flags(slice notes)
{
    const int flags = notes.length ? mpd_ascii_hex_value(notes.text[0]) : 0;
    return flags < 0 ? 0u : (unsigned)flags;
}

[[clang::always_inline]] static inline int32_t next_list_row_at(const plan *p, const uint8_t *source,
    list_row_cursor *cursor, slice *media, slice *range, bool use_notes, int32_t *source_row)
{
    const mpd_xml_token *tokens = p->snapshot->tokens;
    const mpd_xml_resolved *names = p->snapshot->names;
    const stream_list_input *stream = p->stream;
    if (use_notes) {
        cursor->literal = -1;
        cursor->reused_media = false;
    }
    if (source_row)
        cursor->literal = -1;
    for (;;) {
        if (stream && cursor->replay.position < cursor->replay_end) {
            mpd_xml_token media_token, range_token;
            int32_t status = 0;
            if (use_notes && cursor->replay_notes.length >= dash_replay_record_bytes) {
                const bool reuse = cursor->replay_equal_media && cursor->owned_media_run == cursor->replay_end;
                status = dash_stream_noted_list_row(&cursor->replay, &stream->snapshot->source,
                    stream->input, stream->input_capacity, cursor->replay_end, cursor->replay_notes.text, reuse,
                    &media_token, &range_token, &cursor->literal);
                cursor->reused_media = reuse && status > 0;
                cursor->replay_notes.text += dash_replay_record_bytes;
                cursor->replay_notes.length -= dash_replay_record_bytes;
            }
            if (status == 0) {
                if (use_notes) {
                    cursor->replay_notes = (slice){0};
                    cursor->replay_common_media_prefix = cursor->replay_equal_media = false;
                }
                status = dash_stream_list_row(&cursor->replay, &stream->snapshot->source,
                    stream->input, stream->input_capacity, cursor->replay_end, cursor->replay_prefix.text,
                    cursor->replay_prefix.length, &media_token, &range_token,
                    (source_row || (use_notes && cursor->replay_literal)) ? &cursor->literal : NULL);
            }
            if (status <= 0)
                return status < 0 ? status : MPD_DASH_INVALID;
            *media = list_attribute_bytes(stream->input, &media_token);
            *range = list_attribute_bytes(stream->input, &range_token);
            // A negative row identifies the original file, a nonnegative one a projected token.
            if (source_row)
                *source_row = ~(cursor->replay.position - status);
            return 1;
        }
        if (cursor->run_position < cursor->run_end) {
            if (source_row)
                return MPD_DASH_INVALID;
            int32_t position = cursor->run_position;
            while (position < cursor->run_end && mpd_xml_space(source[position]))
                ++position;
            mpd_xml_token media_token, range_token;
            const int32_t next = dash_scan_buffered_list_row(source, cursor->run_end, position,
                cursor->replay_prefix.text, cursor->replay_prefix.length, &media_token, &range_token);
            if (next <= position || next > cursor->run_end)
                return MPD_DASH_INVALID;
            cursor->run_position = next;
            *media = list_attribute_bytes(source, &media_token);
            *range = list_attribute_bytes(source, &range_token);
            return 1;
        }
        if (cursor->child == cursor->end)
            return 0;
        const int32_t child = cursor->child;
        cursor->child = dash_xml_next_child(tokens, names, child, cursor->end);
        if (cursor->child < 0)
            return cursor->child;
        if (tokens[child].kind != MPD_XML_OPEN || names[child].namespace_id != 1 ||
            names[child].kind != MPD_DASH_SEGMENTURL)
            continue;
        if (tokens[child].flags & MPD_XML_DASH_LIST_RUN) {
            const int32_t name_length = tokens[child].name_length;
            cursor->replay_prefix = (slice){0};
            if (name_length >= 12) {
                const slice prefix = source_slice(source, p->doc->source_length, tokens[child].name_offset,
                    name_length - 10);
                if (prefix.text && prefix.text[prefix.length - 1] == ':')
                    cursor->replay_prefix = prefix;
            }
            if (p->snapshot->live.reserved & dash_stream_snapshot_tag) {
                if (!stream)
                    return MPD_DASH_COMPACT_UNSUPPORTED;
                const mpd_dash_stream_snapshot *snapshot = stream->snapshot;
                const int32_t offset = tokens[child].offset;
                while (cursor->run_index < snapshot->run_count &&
                    snapshot->runs[cursor->run_index].xml_offset < offset)
                    ++cursor->run_index;
                if (cursor->run_index == snapshot->run_count)
                    return MPD_DASH_INVALID;
                const mpd_dash_stream_list_run *run = snapshot->runs + cursor->run_index++;
                if (run->xml_offset != offset)
                    return MPD_DASH_INVALID;
                if (name_length > 10 && cursor->replay_prefix.length == 0)
                    return MPD_DASH_INVALID;
                cursor->replay.position = run->source_first;
                cursor->replay_end = run->source_last;
                if (use_notes) {
                    const slice notes = cursor->replay_prefix.length ? ((slice){0}) : list_replay_notes(p, child, run);
                    cursor->replay_notes = notes.length ? (slice){notes.text + 1, notes.length - 1} : notes;
                    const unsigned flags = list_replay_flags(notes);
                    cursor->replay_common_media_prefix = (flags & dash_replay_common_media_prefix) != 0;
                    cursor->replay_equal_media = (flags & dash_replay_equal_media) != 0;
                    cursor->replay_literal = p->packed_list && run->longest_value_bytes >= 1024 &&
                        run->longest_value_bytes < MPD_DASH_STREAM_INITIAL_INPUT;
                }
                continue;
            }
            const int32_t offset = tokens[child].offset, length = tokens[child].length;
            const int32_t source_length = p->doc->source_length;
            if (length <= 0 || (uint32_t)offset > (uint32_t)source_length || length > source_length - offset)
                return MPD_DASH_INVALID;
            cursor->run_position = offset;
            cursor->run_end = offset + length;
            if (cursor->replay_prefix.length > 0) {
                const int32_t prefix = dash_buffered_list_prefix(source, cursor->run_end, cursor->run_position);
                cursor->replay_prefix = prefix == cursor->replay_prefix.length ?
                    (slice){source + offset + 1, prefix} : (slice){0};
            }
        } else {
            const mpd_xml_token *media_token = NULL, *range_token = NULL;
            list_row_attributes(p, child, &media_token, &range_token);
            *media = token_bytes(p, media_token);
            *range = token_bytes(p, range_token);
            if (source_row)
                *source_row = child;
            return 1;
        }
    }
}

[[clang::always_inline]] static inline int32_t next_list_row(const plan *p, const uint8_t *source,
    list_row_cursor *cursor, slice *media, slice *range, bool use_notes)
{
    return next_list_row_at(p, source, cursor, media, range, use_notes, NULL);
}

static bool is_list_initialization(const plan *p, slice url)
{
    const mpd_dash_location init = p->result.initialization;
    if (init.length <= 0 || init.flags || url.length != init.length)
        return false;
    // Resolution has normalized the authority. The remaining URL bytes are case-sensitive.
    const uint8_t *initialization = p->work->urls + init.offset;
    enum { suffix_bytes = 16 };
    if (url.length >= 2 * suffix_bytes) {
        const int32_t prefix = url.length - suffix_bytes;
        if (!mpd_bytes_equal(url.text + prefix, initialization + prefix, suffix_bytes))
            return false;
        url.length = prefix;
    }
    return mpd_bytes_equal(url.text, initialization, (size_t)url.length);
}

static int32_t resolve_list_media_into(const plan *p, const mpd_url_base *base, slice reference,
    uint8_t *scratch, int32_t capacity, slice *url)
{
    *url = p->base;
    if (reference.length == 0)
        return 0;
    int32_t length = mpd_url_resolve_from_base(base, reference.text, reference.length, MPD_URL_DASH, scratch, capacity);
    if (length < 0)
        return length;
    *url = (slice){scratch, length};
    return 0;
}

static int32_t resolve_list_media(const plan *p, const mpd_url_base *base, slice reference, slice *url)
{
    return resolve_list_media_into(p, base, reference, buffer(p, 4), p->size, url);
}

enum { affine_ranges_tag = 128, affine_range_slots = 32 };

typedef struct {
    int64_t first, last, first_step, last_step;
    int32_t origin;
    uint32_t period, present, reserved;
} affine_range_recipe;

static_assert(sizeof(affine_range_recipe) == 48, "Affine byte range recipe");

static bool affine_range_at(const affine_range_recipe *range, int64_t row, int64_t *first, int64_t *last)
{
    const int64_t index = row - range->origin;
    int64_t start_delta, end_delta;
    return !ckd_mul(&start_delta, range->first_step, index) && !ckd_mul(&end_delta, range->last_step, index) &&
        !ckd_add(first, range->first, start_delta) && !ckd_add(last, range->last, end_delta) &&
        *first >= 0 && *last >= *first && *last - *first < INT64_MAX;
}

static int32_t save_affine_list_recipe(plan *p, const mpd_url_numeric_recipe *recipe,
    const affine_range_recipe *ranges)
{
    mpd_dash_affine_list_plan *result = p->packed_list->affine;
    const size_t widths = (size_t)(recipe->field_count + 1) * sizeof(*recipe->literal_lengths);
    const size_t rules = (size_t)recipe->field_count * sizeof(*recipe->rules);
    const size_t bytes = 1 + (ranges ? sizeof(*ranges) : 0) + widths + rules + recipe->literal_bytes;
    const int32_t offset = p->result.url_bytes;
    if (bytes > (size_t)(p->work->url_capacity - offset))
        return MPD_DASH_CAPACITY;
    uint8_t *output = p->work->urls + offset;
    *output++ = recipe->field_count | (ranges ? affine_ranges_tag : 0);
    if (ranges) {
        __builtin_memcpy(output, ranges, sizeof *ranges);
        output += sizeof *ranges;
    }
    __builtin_memcpy(output, recipe->literal_lengths, widths);
    __builtin_memcpy(output + widths, recipe->rules, rules);
    __builtin_memcpy(output + widths + rules, recipe->literals, recipe->literal_bytes);
    result->recipe_offset = offset;
    result->recipe_bytes = (int32_t)bytes;
    p->result.url_bytes += (int32_t)bytes;
    return 0;
}

static int32_t finish_affine_list(plan *p, int32_t count, int32_t longest,
    const mpd_url_numeric_recipe *recipe, const affine_range_recipe *ranges)
{
    if (count < 2)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    int32_t last = count < p->last ? count : p->last;
    int32_t selected = last < p->first ? 0 : last - p->first + 1;
    if (selected > p->options->max_references)
        return MPD_DASH_ITEM_LIMIT;
    p->result.segment_count = selected;
    p->packed_list->affine->first_number = p->first;
    p->packed_list->affine->max_url_bytes = longest;
    return save_affine_list_recipe(p, recipe, ranges);
}

static bool safe_raw_affine_literals(const mpd_url_numeric_recipe *raw)
{
    if (raw->literal_lengths[0] && raw->literals[0] == '/')
        return false;
    const uint8_t *literal = raw->literals;
    bool tail = false;
    for (uint8_t field = 0; field <= raw->field_count; ++field) {
        const uint8_t *end = literal + raw->literal_lengths[field];
        while (literal < end) {
            const uint8_t ch = *literal++;
            tail |= ch == '?' || ch == '#';
            if (!tail) {
                if (!mpd_url_numeric_digit(ch) && (unsigned)((ch | 32) - 'a') > 25 &&
                    ch != '/' && ch != '.' && ch != '-' && ch != '_')
                    return false;
            } else if (ch == '&') {
                if (end - literal < 4 || mpd_matching_prefix(literal, (const uint8_t *)"amp;", 4) != 4)
                    return false;
                literal += 4;
            } else if (ch == '%') {
                if (end - literal < 2 || mpd_ascii_hex_value(literal[0]) < 0 || mpd_ascii_hex_value(literal[1]) < 0)
                    return false;
                literal += 2;
            } else if (ch < 0x21 || ch >= 0x7f) {
                return false;
            }
        }
    }
    return true;
}

static bool matching_raw_affine(const plan *p, mpd_url_numeric_recipe *raw, const mpd_url_numeric_recipe *canonical)
{
    mpd_url_numeric_fold_constants(raw);
    if (raw->field_count != canonical->field_count || !safe_raw_affine_literals(raw))
        return false;
    if (!p->result.initialization.flags && p->result.initialization.length >= canonical->literal_bytes + raw->field_count)
        return false;
    // Resolution preserves the digit runs in a simple relative path and its
    // query/fragment. Every percent triplet and XML entity stays literal.
    for (uint8_t field = 0; field < raw->field_count; ++field) {
        if (!mpd_url_numeric_same_rule(raw->rules + field, canonical->rules + field))
            return false;
    }
    return true;
}

static bool affine_frame_delimiters_valid(const mpd_url_numeric_recipe *raw)
{
    const uint8_t *end = raw->literals + raw->literal_bytes;
    return mpd_find_either_byte(raw->literals, end, '\'', '"') == end;
}

typedef struct {
    uint8_t bytes[mpd_url_numeric_max_digits];
    uint8_t expected[96];
    uint32_t row, expected_row;
    uint8_t width, expected_width;
    bool increment;
} affine_frame_digits;

[[clang::always_inline]] static inline int32_t match_resident_affine_frame(const plan *p, const list_row_cursor *cursor,
    const mpd_url_numeric_recipe *raw, const mpd_url_numeric_recipe *canonical, uint32_t row, int32_t fields,
    bool two_fields, affine_frame_digits *number, int32_t *url_length)
{
    static const uint8_t prefix[] = "<SegmentURL media=";
    enum { opener_bytes = sizeof prefix, closing_bytes = 3 };
    const int32_t position = cursor->replay.position;
    if (cursor->replay_prefix.length != 0 || position >= cursor->replay_end ||
        position < cursor->replay.buffer_offset)
        return 0;
    const int32_t offset = position - cursor->replay.buffer_offset;
    if (offset > cursor->replay.buffered)
        return 0;
    const int32_t buffered = cursor->replay.buffered - offset;
    const int32_t remaining = cursor->replay_end - position;
    const int32_t available = buffered < remaining ? buffered : remaining;
    if (available < opener_bytes + closing_bytes)
        return 0;

    const uint8_t *frame = p->stream->input + offset;
    const uint8_t quote = frame[opener_bytes - 1];
    const bool whole_frame = two_fields && number->increment;
    if ((quote != '\'' && quote != '"') || (!whole_frame && !mpd_bytes_equal(frame, prefix, opener_bytes - 1)))
        return 0;

    uint8_t *number_end = number->bytes + sizeof number->bytes;
    const bool incremented = number->increment && number->width != 0 &&
        row == number->row + 1 && number_end[-1] != '9';
    if (incremented) {
        ++number_end[-1];
    } else {
        const uint8_t *digits = mpd_url_numeric_render_rule(raw->rules, row, number_end);
        if (!digits)
            return 0;
        number->width = (uint8_t)(number_end - digits);
    }
    number->row = row;
    const int32_t width = number->width;
    const uint8_t *digits = number_end - width;
    const int32_t media_length = raw->literal_bytes + fields * width;
    const int32_t length = canonical->literal_bytes + fields * width;
    const int32_t bytes = opener_bytes + media_length + closing_bytes;
    if (bytes > available || media_length > p->size || media_length > mpd_url_numeric_bytes ||
        length > p->size || length > mpd_url_numeric_bytes)
        return 0;

    const uint16_t *spans = raw->literal_lengths;
    const uint8_t *literal = raw->literals;
    if (whole_frame && bytes <= (int32_t)sizeof number->expected) {
        uint8_t *expected = number->expected;
        uint8_t *first_number = expected + opener_bytes + spans[0];
        uint8_t *second_number = first_number + width + spans[1];
        const bool same_width = number->expected_width == width;
        if (!same_width) {
            __builtin_memcpy(expected, prefix, opener_bytes - 1);
            __builtin_memcpy(expected + opener_bytes, literal, spans[0]);
            __builtin_memcpy(first_number + width, literal + spans[0], spans[1]);
            __builtin_memcpy(second_number + width, literal + spans[0] + spans[1], spans[2]);
            expected[bytes - 2] = '/';
            expected[bytes - 1] = '>';
            number->expected_width = (uint8_t)width;
        }
        expected[opener_bytes - 1] = quote;
        expected[bytes - closing_bytes] = quote;
        if (incremented && same_width && row == number->expected_row + 1) {
            first_number[width - 1] = number_end[-1];
            second_number[width - 1] = number_end[-1];
        } else {
            __builtin_memcpy(first_number, digits, (size_t)width);
            __builtin_memcpy(second_number, digits, (size_t)width);
        }
        number->expected_row = row;
        if (!mpd_bytes_equal(frame, expected, (size_t)bytes))
            return 0;
        *url_length = length;
        return bytes;
    }

    if (whole_frame && !mpd_bytes_equal(frame, prefix, opener_bytes - 1))
        return 0;
    const uint8_t *close = frame + opener_bytes + media_length;
    if (close[0] != quote || close[1] != '/' || close[2] != '>')
        return 0;

    const uint8_t *media = frame + opener_bytes;
    if (two_fields) {
        const uint8_t *second = media + spans[0] + width;
        const uint8_t *last = second + spans[1] + width;
        if (!mpd_bytes_equal(media, literal, spans[0]) ||
            !mpd_bytes_equal(media + spans[0], digits, (size_t)width) ||
            !mpd_bytes_equal(second, literal + spans[0], spans[1]) ||
            !mpd_bytes_equal(second + spans[1], digits, (size_t)width) ||
            !mpd_bytes_equal(last, literal + spans[0] + spans[1], spans[2]))
            return 0;
    } else {
        for (int32_t i = 0; i < fields; ++i) {
            if (!mpd_bytes_equal(media, literal, spans[i]) ||
                !mpd_bytes_equal(media + spans[i], digits, (size_t)width))
                return 0;
            media += spans[i] + width;
            literal += spans[i];
        }
        if (!mpd_bytes_equal(media, literal, spans[fields]))
            return 0;
    }

    *url_length = length;
    return bytes;
}

[[gnu::noinline]] static int32_t match_resident_affine_fields(const plan *p, const list_row_cursor *cursor,
    const mpd_url_numeric_recipe *raw, const mpd_url_numeric_recipe *canonical, uint32_t row, int32_t fields,
    affine_frame_digits *number, int32_t *url_length)
{
    return match_resident_affine_frame(p, cursor, raw, canonical, row, fields, false, number, url_length);
}

[[gnu::noinline]] static int32_t affine_list_plan(plan *p, const mpd_url_base *base, int32_t element, int32_t end,
    int32_t first_run)
{
    mpd_url_numeric_recipe recipe, raw;
    bool try_raw;
    int32_t frame_fields = 0;
    affine_frame_digits number = {0};
    int32_t count = 0, longest = 0;
    const uint8_t *source = p->doc->source;
    list_row_cursor cursor = {.child = element + 1, .end = end, .run_index = first_run};
    slice media, range;
    int32_t status;
    for (;;) {
        int32_t bytes = 0;
        int32_t length;
        if (frame_fields == 2 && count < p->options->max_declarations)
            bytes = match_resident_affine_frame(p, &cursor, &raw, &recipe, (uint32_t)count, 2, true, &number, &length);
        else if (frame_fields != 0 && count < p->options->max_declarations)
            bytes = match_resident_affine_fields(p, &cursor, &raw, &recipe, (uint32_t)count, frame_fields, &number, &length);
        if (bytes > 0) {
            cursor.replay.position += bytes;
            if (length > longest)
                longest = length;
            ++count;
            continue;
        }
        status = next_list_row(p, source, &cursor, &media, &range, false);
        if (status <= 0)
            break;
        if (count == p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
        if (!media.text || range.text || media.length > mpd_url_numeric_bytes)
            return MPD_DASH_COMPACT_UNSUPPORTED;
        if (count > 1 && try_raw && media.length <= p->size &&
            mpd_url_numeric_matches(&raw, (uint32_t)count, media.text, (size_t)media.length)) {
            const int32_t url_length = media.length - raw.literal_bytes + recipe.literal_bytes;
            if (url_length <= p->size && url_length <= mpd_url_numeric_bytes) {
                if (url_length > longest)
                    longest = url_length;
                ++count;
                continue;
            }
        }
        slice reference;
        status = decode_bytes(p, media, buffer(p, 2), &reference);
        if (status < 0)
            return status;
        reference = trim(reference);
        if (reference.length == 0)
            return MPD_DASH_COMPACT_UNSUPPORTED;
        slice url;
        status = resolve_list_media(p, base, reference, &url);
        if (status < 0)
            return status;
        if (url.length == 0 || is_list_initialization(p, url))
            return MPD_DASH_COMPACT_UNSUPPORTED;
        if (count == 0) {
            if (!mpd_url_numeric_first(&recipe, url.text, (size_t)url.length))
                return MPD_DASH_COMPACT_UNSUPPORTED;
            try_raw = mpd_url_numeric_first(&raw, media.text, (size_t)media.length);
        } else if (count == 1) {
            if (!mpd_url_numeric_next(&recipe, url.text, (size_t)url.length))
                return MPD_DASH_COMPACT_UNSUPPORTED;
            // Freezing at the second URL makes every retained rule linear.
            // A changing field then proves uniqueness for the whole list.
            mpd_url_numeric_fold_constants(&recipe);
            if (recipe.field_count == 0)
                return MPD_DASH_COMPACT_UNSUPPORTED;
            try_raw = try_raw && mpd_url_numeric_next(&raw, media.text, (size_t)media.length) &&
                matching_raw_affine(p, &raw, &recipe);
            if (p->stream && try_raw && affine_frame_delimiters_valid(&raw) &&
                mpd_url_numeric_identical_rules(raw.rules, raw.field_count)) {
                frame_fields = raw.field_count;
                const mpd_url_numeric_rule *rule = raw.rules;
                // Every attempted frame has count < max_declarations.
                number.increment = rule->mode == MPD_URL_NUMERIC_LINEAR && rule->step == 1 &&
                    !rule->descending && rule->first <= UINT64_MAX - (uint32_t)(p->options->max_declarations - 1);
            }
        } else if (!mpd_url_numeric_matches(&recipe, (uint32_t)count, url.text, (size_t)url.length)) {
            return MPD_DASH_COMPACT_UNSUPPORTED;
        }
        if (url.length > longest)
            longest = url.length;
        ++count;
    }
    if (status < 0)
        return status;

    return finish_affine_list(p, count, longest, &recipe, NULL);
}

static bool canonical_query_head(slice media)
{
    int32_t host = 0;
    if (mpd_matching_prefix(media.text, (const uint8_t *)"https://", 8) == 8)
        host = 8;
    else if (mpd_matching_prefix(media.text, (const uint8_t *)"http://", 7) == 7)
        host = 7;
    if (!host)
        return false;
    const int32_t limit = 128;
    int32_t i = host;
    while (i < limit) {
        const unsigned byte = media.text[i];
        if (!((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '.' || byte == '-'))
            break;
        ++i;
    }
    if (i == limit || i == host || media.text[i] != '/')
        return false;
    int32_t part = ++i;
    while (i < limit) {
        const unsigned byte = media.text[i];
        if (byte == '/' || byte == '?') {
            const int32_t count = i - part;
            if ((count == 1 || count == 2) && media.text[part] == '.' &&
                (count == 1 || media.text[part + 1] == '.'))
                return false;
            if (byte == '?')
                return true;
            part = i + 1;
        } else if ((byte | 32u) - 'a' > 25 && byte - '0' > 9 && byte != '.' && byte != '-' && byte != '_') {
            return false;
        }
        ++i;
    }
    return false;
}

static int32_t save_list_spans(plan *p, slice head, slice tail, int32_t start, int32_t length,
    mpd_dash_location *location)
{
    const int32_t used = p->result.url_bytes;
    if (length > p->work->url_capacity - used)
        return MPD_DASH_CAPACITY;
    int32_t head_bytes = start < head.length ? head.length - start : 0;
    if (head_bytes > length)
        head_bytes = length;
    if (head_bytes)
        __builtin_memcpy(p->work->urls + used, head.text + start, (size_t)head_bytes);
    if (head_bytes < length) {
        if (!tail.text)
            return MPD_DASH_INVALID;
        const int32_t tail_start = start > head.length ? start - head.length : 0;
        __builtin_memcpy(p->work->urls + used + head_bytes, tail.text + tail_start, (size_t)(length - head_bytes));
    }
    *location = (mpd_dash_location){.offset = used, .length = length};
    p->result.url_bytes += length;
    return 0;
}

static inline bool buffers_overlap(const void *first, size_t first_size, const void *second, size_t second_size)
{
    if (!first_size || !second_size)
        return false;
    const uintptr_t a = (uintptr_t)first, b = (uintptr_t)second;
    return a <= b ? b - a < first_size : a - b < second_size;
}

static bool can_borrow_list_url(const plan *p)
{
    const stream_list_input *stream = p->stream;
    const mpd_dash_plan_workspace *work = p->work;
    return stream &&
        !buffers_overlap(stream->input, (size_t)stream->input_capacity, work->scratch, (size_t)work->scratch_capacity) &&
        !buffers_overlap(stream->input, (size_t)stream->input_capacity, work->urls, (size_t)work->url_capacity) &&
        !buffers_overlap(work->scratch, (size_t)work->scratch_capacity, work->urls, (size_t)work->url_capacity);
}

static inline int32_t decode_canonical_query_tail(slice media, int32_t literal, uint8_t *decoded,
    int32_t capacity, slice *tail)
{
    const int32_t decoded_bytes = mpd_decode_dash_xml_value_utf8(media.text + literal, media.length - literal,
        decoded + 1, capacity - 1, 1);
    if (decoded_bytes < 0)
        return decoded_bytes;
    decoded[0] = '?';
    const uint8_t *first = decoded, *last = decoded + 1 + decoded_bytes;
    mpd_trim_utf8(&first, &last);
    *tail = (slice){decoded + 1, (int32_t)(last - decoded - 1)};
    return 0;
}

static inline int32_t save_packed_list_spans(plan *p, slice head, slice tail, int32_t checked_head,
    bool require_primary_anchor, mpd_dash_location *location)
{
    mpd_dash_packed_list_plan *packed = p->packed_list->result;
    const int32_t anchor_length = packed->prefix.length;
    const int32_t length = head.length + tail.length;
    const uint8_t *anchor = anchor_length ? p->work->urls + packed->prefix.offset : NULL;
    int32_t shared, suffix = 0;
    if (!anchor_length) {
        const int32_t status = save_list_spans(p, head, tail, 0, length, &packed->prefix);
        if (status < 0)
            return status;
        shared = length;
    } else {
        const int32_t maximum = anchor_length < length ? anchor_length : length;
        const int32_t head_prefix = maximum < head.length ? maximum : head.length;
        shared = checked_head;
#if defined(__SSE2__)
        while (head_prefix - shared >= dash_list_anchor_key_bytes &&
            dash_list_anchor_key_equal(anchor + shared, head.text + shared))
            shared += dash_list_anchor_key_bytes;
#endif
        // Resolve the first differing byte or the partial block exactly.
        shared += (int32_t)mpd_matching_prefix(anchor + shared, head.text + shared, (size_t)(head_prefix - shared));
        if (shared == head.length && shared < maximum)
            shared += (int32_t)mpd_matching_prefix(anchor + shared, tail.text, (size_t)(maximum - shared));
        if (require_primary_anchor && p->packed_list->anchors && shared < dash_list_anchor_key_bytes)
            return 0;
        if (p->packed_list->share_suffix && shared <= list_prefix_max && shared < maximum) {
            const int32_t remaining = maximum - shared;
            const int32_t limit = remaining < list_suffix_max ? remaining : list_suffix_max;
            const int32_t tail_suffix = limit < tail.length ? limit : tail.length;
            suffix = (int32_t)mpd_matching_suffix(anchor + anchor_length, tail.text + tail.length, (size_t)tail_suffix);
            if (suffix == tail.length && suffix < limit)
                suffix += (int32_t)mpd_matching_suffix(anchor + anchor_length - suffix,
                    head.text + head.length, (size_t)(limit - suffix));
        }
    }
    const int32_t status = save_list_spans(p, head, tail, shared, length - shared - suffix, location);
    if (status < 0)
        return status;
    if (length > packed->max_url_bytes)
        packed->max_url_bytes = length;
    location->reserved = (uint32_t)shared | (suffix ? LIST_SUFFIX_TAG | ((uint32_t)suffix << 16) : 0u);
    return 1;
}

[[gnu::noinline]] static int32_t save_canonical_list_query(plan *p, slice media, slice range_token, int32_t literal,
    int32_t media_run, int32_t *anchor_media_run, mpd_dash_location *location)
{
    // The projected run certifies the path bytes shared with its first
    // canonical write. That write also checked the same workspace spans.
    const bool shared_head = media_run > 0 && media_run == *anchor_media_run;
    if (!shared_head && (!canonical_query_head(media) || !can_borrow_list_url(p)))
        return 0;
    mpd_dash_packed_list_plan *packed = p->packed_list ? p->packed_list->result : NULL;
    const int32_t anchor_length = packed ? packed->prefix.length : 0;
    const uint8_t *anchor = anchor_length ? p->work->urls + packed->prefix.offset : NULL;
    int32_t checked_head = 0;
    if (anchor_length && p->packed_list->anchors && !shared_head) {
        // The literal head is at least MPD_DASH_STREAM_INITIAL_INPUT bytes.
        if (anchor_length < dash_list_anchor_key_bytes || !dash_list_anchor_key_equal(anchor, media.text))
            return 0;
        checked_head = dash_list_anchor_key_bytes;
    }

    // The certified literal head stays in the source window. Only the
    // decoded suffix and its trim sentinel occupy the first two spans.
    slice tail;
    int32_t status = decode_canonical_query_tail(media, literal, buffer(p, 0), 2 * p->size, &tail);
    if (status < 0)
        return status;
    const slice head = {media.text, literal};
    const int32_t length = head.length + tail.length;
    if (length == p->result.initialization.length || (!tail.length && head.text[head.length - 1] == ' '))
        return 0;
    slice range;
    status = decode_list_range(p, range_token, &range);
    if (status < 0)
        return status;
    if (!packed) {
        status = save_list_spans(p, head, tail, 0, length, location);
        if (status < 0)
            return status;
        read_range(range, location);
        *anchor_media_run = media_run;
        return 1;
    }

    if (shared_head) {
        const int32_t head_prefix = anchor_length < literal ? anchor_length : literal;
        checked_head = head_prefix < dash_replay_common_prefix_bytes ? head_prefix : dash_replay_common_prefix_bytes;
    }
    status = save_packed_list_spans(p, head, tail, checked_head, false, location);
    if (status <= 0)
        return status;
    // The first anchor starts with a row's raw literal bytes.
    if (!anchor_length)
        *anchor_media_run = media_run;
    read_range(range, location);
    return 1;
}

[[gnu::noinline]] static int32_t pack_canonical_list_query(plan *p, slice media, slice range, int32_t literal,
    dash_base64url_pack_fn pack, mpd_dash_location *location)
{
    int64_t first = -1, last = -1;
    if ((range.length && !dash_read_short_range_utf8(range.text, range.length, &first, &last)) ||
        !can_borrow_list_url(p) ||
        !mpd_url_absolute_query_unchanged((mpd_url_span){media.text, (size_t)literal}))
        return 0;

    slice tail;
    const int32_t status = decode_canonical_query_tail(media, literal, buffer(p, 3), 2 * p->size, &tail);
    if (status < 0)
        return status;
    const int32_t length = literal + tail.length;
    const uint8_t edge = media.text[literal - 1];
    // A short, separate suffix cannot contribute another packed span.
    if (length == p->result.initialization.length || (!tail.length && edge == ' ') ||
        (tail.length && mpd_url_base64url_char(edge) && mpd_url_base64url_char(tail.text[0])))
        return 0;

    const int32_t offset = p->result.url_bytes;
    const int32_t available = p->work->url_capacity - offset;
    if (tail.length >= available)
        return MPD_DASH_CAPACITY;
    uint8_t *const destination = p->work->urls + offset;
    const int32_t stored = dash_url_store_entropy_with(media.text, literal, buffer(p, 0), 3 * p->size,
        destination, available - tail.length, pack);
    if (stored <= 0)
        return stored;
    if (tail.length)
        __builtin_memcpy(destination + stored, tail.text, (size_t)tail.length);
    mpd_dash_packed_list_plan *packed = p->packed_list->result;
    if (length > packed->max_url_bytes)
        packed->max_url_bytes = length;
    packed->prefix.reserved |= entropy_list_encoding;
    *location = (mpd_dash_location){.offset = offset, .length = stored + tail.length, .reserved = LIST_ENTROPY_PACKET};
    set_range(first, last, location);
    p->result.url_bytes += location->length;
    return 1;
}

[[gnu::noinline]] static int32_t save_relative_list_url(plan *p, const mpd_url_base *base, slice media,
    mpd_dash_location *location)
{
    if (!can_borrow_list_url(p))
        return 0;
    const mpd_url_span directory = mpd_url_shared_directory(base);
    if (!directory.length)
        return 0;
    media = trim(media);
    const size_t length = directory.length + (size_t)media.length;
    if (length > INT32_MAX || length == (size_t)p->result.initialization.length ||
        !mpd_url_relative_path_unchanged((mpd_url_span){media.text, (size_t)media.length}))
        return 0;

    return save_packed_list_spans(p, (slice){directory.bytes, (int32_t)directory.length}, media, 0, true, location);
}

static int32_t packed_list_location(plan *p, const mpd_url_base *base, slice media, slice range_token,
    int32_t literal, int32_t media_run, int32_t *anchor_media_run, dash_base64url_pack_fn pack,
    mpd_dash_location *location)
{
    if (literal >= 1024 && literal < media.length) {
        int32_t status = 0;
        if (pack && media.length - literal < dash_url_entropy_min_chars)
            status = pack_canonical_list_query(p, media, range_token, literal, pack, location);
        else if (!pack && literal >= MPD_DASH_STREAM_INITIAL_INPUT)
            status = save_canonical_list_query(p, media, range_token, literal, media_run, anchor_media_run, location);
        if (status != 0)
            return status < 0 ? status : 0;
    } else if (!pack && literal >= MPD_DASH_STREAM_INITIAL_INPUT && literal == media.length && !range_token.length) {
        const int32_t status = save_relative_list_url(p, base, media, location);
        if (status != 0)
            return status < 0 ? status : 0;
    }
    // Media decoding can overwrite a range that overlaps the caller's scratch.
    const uintptr_t raw = (uintptr_t)range_token.text, scratch = (uintptr_t)p->work->scratch;
    int64_t first, last;
    const bool short_range = range_token.length >= 3 &&
        (raw >= scratch ? raw - scratch >= (size_t)p->work->scratch_capacity :
            scratch - raw >= (size_t)range_token.length) &&
        dash_read_short_range_utf8(range_token.text, range_token.length, &first, &last);
    slice reference, range;
    int32_t status = read_packed_list_values(p, media, short_range ? ((slice){0}) : range_token,
        literal, &reference, &range);
    if (status < 0 || (reference.length == 0 && !short_range && trim(range).length == 0))
        return status;

    // The range's decoded bytes are dead before resolution writes the URL.
    mpd_dash_location range_location = {0};
    if (short_range)
        set_range(first, last, &range_location);
    else
        read_range(range, &range_location);
    const bool streamed = p->stream != NULL;
    slice url;
    status = resolve_list_media_into(p, base, reference, buffer(p, streamed ? 3 : 4),
        p->size * (streamed ? 2 : 1), &url);
    if (status < 0)
        return status;
    if (url.length == 0 || is_list_initialization(p, url))
        return 0;

    mpd_dash_packed_list_plan *packed = p->packed_list->result;
    if (url.length > packed->max_url_bytes)
        packed->max_url_bytes = url.length;
    if (pack) {
        const int32_t offset = p->result.url_bytes;
        const int32_t available = p->work->url_capacity - offset;
        // Resolution has consumed the decoded media. The saved BaseURL
        // and the resolved URL occupy neither of the reused spans.
        const int32_t stored = dash_url_store_entropy_with(url.text, url.length, buffer(p, streamed ? 0 : 1),
            p->size * (streamed ? 3 : 1), available > 0 ? p->work->urls + offset : NULL, available, pack);
        if (stored < 0)
            return stored;
        if (stored > 0) {
            packed->prefix.reserved |= entropy_list_encoding;
            *location = (mpd_dash_location){.offset = offset, .length = stored, .reserved = LIST_ENTROPY_PACKET};
            p->result.url_bytes += stored;
        } else {
            status = save_url(p, url, location);
            if (status < 0)
                return status;
        }
        goto append_range;
    }
    if (p->packed_list->anchors && packed->prefix.length > 0 && url.length >= dash_list_anchor_threshold &&
        (packed->prefix.length < dash_list_anchor_key_bytes ||
            !dash_list_anchor_key_equal(p->work->urls + packed->prefix.offset, url.text))) {
        status = dash_list_store_anchored_url(p->packed_list->anchors, url.text, url.length, p->work->urls,
            p->work->url_capacity, &p->result.url_bytes, location);
        if (status != 0) {
            if (status < 0)
                return status;
            goto append_range;
        }
    }
    int32_t shared;
    int32_t suffix = 0;
    if (packed->prefix.length == 0) {
        status = save_url(p, url, &packed->prefix);
        if (status < 0)
            return status;
        shared = url.length;
    } else {
        const uint8_t *anchor = p->work->urls + packed->prefix.offset;
        const int32_t maximum = packed->prefix.length < url.length ? packed->prefix.length : url.length;
        shared = (int32_t)mpd_matching_prefix(anchor, url.text, (size_t)maximum);
        if (p->packed_list->share_suffix && shared <= list_prefix_max && shared < maximum) {
            const int32_t remaining = maximum - shared;
            const int32_t limit = remaining < list_suffix_max ? remaining : list_suffix_max;
            suffix = (int32_t)mpd_matching_suffix(anchor + packed->prefix.length, url.text + url.length, (size_t)limit);
        }
    }
    status = save_url(p, (slice){url.text + shared, url.length - shared - suffix}, location);
    if (status < 0)
        return status;
    location->reserved = (uint32_t)shared | (suffix ? LIST_SUFFIX_TAG | ((uint32_t)suffix << 16) : 0u);

append_range:
    location->first_byte = range_location.first_byte;
    location->last_byte = range_location.last_byte;
    location->flags |= range_location.flags;
    return 0;
}

static inline slice remember_list_media(slice raw, uint8_t *cache, int32_t capacity)
{
    if (!cache)
        return raw;
    if (raw.length < 0 || raw.length > capacity)
        return (slice){0};
    if (raw.length > 0)
        __builtin_memcpy(cache, raw.text, (size_t)raw.length);
    return (slice){cache, raw.length};
}

static bool same_list_media_after_prefix(slice raw, slice previous, size_t checked)
{
    if (raw.length <= 0 || raw.length != previous.length)
        return false;
    const size_t length = (size_t)raw.length;
    enum { tail_bytes = 16 };
    if (length < tail_bytes)
        return raw.text[length - 1] == previous.text[length - 1] &&
            mpd_matching_prefix(raw.text, previous.text, length - 1) == length - 1;

    // Numbered or signed URLs commonly differ near the end. Once the suffix
    // matches, only the part preceding it remains to be checked.
    const size_t prefix_bytes = length - tail_bytes;
    if (mpd_matching_prefix(raw.text + prefix_bytes, previous.text + prefix_bytes, tail_bytes) != tail_bytes)
        return false;

    if (checked > prefix_bytes)
        checked = prefix_bytes;
#if defined(__SSE2__)
    while (prefix_bytes - checked >= dash_list_anchor_key_bytes) {
        if (!dash_list_anchor_key_equal(raw.text + checked, previous.text + checked))
            return false;
        checked += dash_list_anchor_key_bytes;
    }
#endif
    const size_t remaining = prefix_bytes - checked;
    return mpd_matching_prefix(raw.text + checked, previous.text + checked, remaining) == remaining;
}

static inline bool same_list_media(slice raw, slice previous)
{
    return same_list_media_after_prefix(raw, previous, 0);
}

static bool train_affine_range(affine_range_recipe *range, int32_t row, int32_t observed,
    const mpd_dash_location *location, int32_t previous_row, const mpd_dash_location *previous)
{
    if (observed == 0) {
        range->first = location->first_byte;
        range->last = location->last_byte;
        range->origin = row;
    } else if (observed == 1) {
        const int64_t stride = row - range->origin;
        const int64_t first_delta = location->first_byte - range->first;
        const int64_t last_delta = location->last_byte - range->last;
        if (first_delta % stride || last_delta % stride)
            return false;
        range->first_step = first_delta / stride;
        range->last_step = last_delta / stride;
    } else {
        int64_t first, last;
        if (row - previous_row == 1) {
            // Matching nonnegative endpoints prove that the total delta from the origin also fits.
            if (ckd_add(&first, previous->first_byte, range->first_step) ||
                ckd_add(&last, previous->last_byte, range->last_step))
                return false;
        } else if (!affine_range_at(range, row, &first, &last)) {
            return false;
        }
        return first == location->first_byte && last == location->last_byte;
    }
    return true;
}

static int32_t affine_ranged_list_plan(plan *p, const mpd_url_base *base, int32_t element, int32_t end,
    int32_t first_run)
{
    const uint8_t *source = p->doc->source;
    list_row_cursor cursor = {.child = element + 1, .end = end, .run_index = first_run};
    mpd_url_numeric_recipe urls;
    affine_range_recipe ranges = {0};
    slice media, range, previous_raw = {0}, previous_url = {0};
    int32_t rows = 0, groups = 0, group_start = 0, observed = 0, longest = 0;
    int32_t previous_range_row = 0;
    mpd_dash_location previous_range = {0};
    bool numeric = false, missing = false;
    int32_t status;
    while ((status = next_list_row(p, source, &cursor, &media, &range, false)) > 0) {
        if (rows == p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
        if (!media.text || media.length > mpd_url_numeric_bytes)
            return MPD_DASH_COMPACT_UNSUPPORTED;

        if (!same_list_media(media, previous_raw)) {
            slice reference, url;
            status = decode_bytes(p, media, buffer(p, 2), &reference);
            if (status < 0)
                return status;
            reference = trim(reference);
            if (reference.length == 0)
                return MPD_DASH_COMPACT_UNSUPPORTED;
            status = resolve_list_media(p, base, reference, &url);
            if (status < 0)
                return status;
            if (url.length == 0 || url.length > mpd_url_numeric_bytes || is_list_initialization(p, url))
                return MPD_DASH_COMPACT_UNSUPPORTED;
            if (!same_list_media(url, previous_url)) {
                if (groups == 0) {
                    numeric = mpd_url_numeric_first(&urls, url.text, (size_t)url.length);
                } else if (groups == 1) {
                    if (rows > affine_range_slots || !numeric ||
                        !mpd_url_numeric_next(&urls, url.text, (size_t)url.length))
                        return MPD_DASH_COMPACT_UNSUPPORTED;
                    ranges.period = (uint32_t)rows;
                    mpd_url_numeric_fold_constants(&urls);
                    if (urls.field_count == 0)
                        return MPD_DASH_COMPACT_UNSUPPORTED;
                } else if ((uint32_t)(rows - group_start) != ranges.period ||
                    !mpd_url_numeric_matches(&urls, (uint32_t)groups, url.text, (size_t)url.length)) {
                    return MPD_DASH_COMPACT_UNSUPPORTED;
                }
                ++groups;
                group_start = rows;
                missing = false;
                if (url.length > longest)
                    longest = url.length;
                previous_url = remember_list_media(url, buffer(p, 1), p->size);
            }
            previous_raw = remember_list_media(media, buffer(p, 0), p->size);
        }

        mpd_dash_location location = {0};
        if (range.text) {
            slice value;
            status = decode_bytes(p, range, buffer(p, 3), &value);
            if (status < 0)
                return status;
            read_range(value, &location);
        }
        const bool present = (location.flags & MPD_DASH_LOCATION_RANGE) != 0;
        const uint32_t slot = (uint32_t)(rows - group_start);
        if (groups == 1) {
            if (present && slot < affine_range_slots)
                ranges.present |= UINT32_C(1) << slot;
        } else if (slot >= ranges.period || present != ((ranges.present >> slot & 1u) != 0)) {
            return MPD_DASH_COMPACT_UNSUPPORTED;
        }
        if (present) {
            if (!train_affine_range(&ranges, rows, observed, &location, previous_range_row, &previous_range))
                return MPD_DASH_COMPACT_UNSUPPORTED;
            ++observed;
            previous_range_row = rows;
            previous_range = location;
        } else if (missing) {
            // Two unranged rows for this URL would need the normal deduplication path.
            return MPD_DASH_COMPACT_UNSUPPORTED;
        } else {
            missing = true;
        }
        ++rows;
    }
    if (status < 0)
        return status;
    if (observed == 0)
        return MPD_DASH_COMPACT_UNSUPPORTED;

    int32_t ranges_per_group = (int32_t)__builtin_popcount(ranges.present);
    if (groups == 1) {
        if (missing && rows > affine_range_slots)
            return MPD_DASH_COMPACT_UNSUPPORTED;
        ranges.period = missing ? (uint32_t)rows : 1u;
        if (!missing)
            ranges.present = 1;
        ranges_per_group = observed;
        urls.field_count = 0;
        urls.literal_bytes = urls.literal_lengths[0] = (uint16_t)previous_url.length;
        __builtin_memcpy(urls.literals, previous_url.text, urls.literal_bytes);
    }
    // Different groups have distinct URL numbers. Within a group, a changing
    // endpoint gives each present range a distinct coordinate.
    if (ranges_per_group > 1 && ranges.first_step == 0 && ranges.last_step == 0)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    return finish_affine_list(p, rows, longest, &urls, &ranges);
}

static bool pack_independent_list_urls(const plan *p, int32_t first_run, int32_t end)
{
    const packed_list_output *packed = p->packed_list;
    if (!packed || !packed->anchors || !p->stream)
        return false;
    const mpd_dash_stream_snapshot *snapshot = p->stream->snapshot;
    const int32_t stop = end < p->doc->token_count ? p->snapshot->tokens[end].offset : p->doc->source_length;
    bool found = false;
    for (int32_t i = first_run; i < snapshot->run_count; ++i) {
        const mpd_dash_stream_list_run *run = &snapshot->runs[i];
        if (run->xml_offset >= stop)
            break;
        if (run->longest_value_bytes < dash_list_anchor_threshold)
            continue;
        // A shared long prefix is smaller than independently packed text.
        if (run->long_prefixes <= dash_list_anchor_count + 1 && run->long_prefixes != run->rows)
            return false;
        found = true;
    }
    return found;
}

static void move_list_window(void *buffer, int32_t first, int32_t count, size_t stride)
{
    uint8_t *destination = buffer;
    const size_t gap = (size_t)first * stride;
    const uint8_t *source = destination + gap;
    size_t bytes = (size_t)count * stride;
    // Small gaps make per-chunk calls more expensive than forward loads.
    if (gap < 128) {
        for (size_t i = 0; i < bytes; ++i)
            destination[i] = source[i];
        return;
    }
    // Each copy stays within the gap, and moving forward preserves unread rows.
    while (bytes > gap) {
        __builtin_memcpy(destination, source, gap);
        destination += gap;
        source += gap;
        bytes -= gap;
    }
    __builtin_memcpy(destination, source, bytes);
}

enum { list_url_cache_slots = 128 };

static slice distinct_list_notes(const plan *p, int32_t element, int32_t end, int32_t first_run)
{
    if (!p->stream || first_run >= p->stream->snapshot->run_count)
        return (slice){0};
    const mpd_dash_stream_list_run *run = p->stream->snapshot->runs + first_run;
    if (run->longest_value_bytes < MPD_DASH_STREAM_INITIAL_INPUT)
        return (slice){0};
    const mpd_xml_token *tokens = p->snapshot->tokens;
    const mpd_xml_resolved *names = p->snapshot->names;
    int32_t found = 0;
    for (int32_t child = element + 1; child < end;) {
        if (tokens[child].kind == MPD_XML_OPEN && names[child].namespace_id == 1 &&
            names[child].kind == MPD_DASH_SEGMENTURL) {
            if (found || tokens[child].offset != run->xml_offset || !(tokens[child].flags & MPD_XML_DASH_LIST_RUN))
                return (slice){0};
            found = child;
        }
        child = dash_xml_next_child(tokens, names, child, end);
        if (child < 0)
            return (slice){0};
    }
    const slice notes = found ? list_replay_notes(p, found, run) : (slice){0};
    return (list_replay_flags(notes) & dash_replay_distinct_tails) ? notes : (slice){0};
}

static uint32_t list_url_cache_hash(const uint8_t *text, const mpd_dash_location *location)
{
    const uint8_t *key = text + location->offset;
    uint32_t hash = location->reserved * UINT32_C(0x9e3779b9) ^ (uint32_t)location->length;
    for (int32_t i = 0; i < location->length; ++i)
        hash = (hash ^ key[i]) * UINT32_C(16777619);
    return hash ^ (hash >> 16);
}

static int32_t list_url_ordinal(plan *p, mpd_dash_location *resource, uint32_t hash, int32_t used, int32_t *count)
{
    const packed_list_output *packed = p->packed_list;
    mpd_dash_list_url *const urls = packed->dictionary->urls;
    uint16_t *const slots = packed->dictionary_slots;
    const uint8_t *arena = p->work->urls;
    uint32_t slot = hash & (dash_list_dictionary_slots - 1);
    while (slots[slot]) {
        const int32_t index = (int32_t)slots[slot] - 1;
        const mpd_dash_list_url key = urls[index];
        if (key.length == resource->length && key.prefix_bytes == resource->reserved &&
            mpd_matching_prefix(arena + key.offset, arena + resource->offset, (size_t)key.length) == (size_t)key.length) {
            resource->offset = key.offset;
            p->result.url_bytes = used;
            return index;
        }
        slot = (slot + 1) & (dash_list_dictionary_slots - 1);
    }
    if (*count == packed->dictionary->url_capacity)
        return *count == dash_list_dictionary_entries ? MPD_DASH_COMPACT_UNSUPPORTED : MPD_DASH_CAPACITY;
    const int32_t index = (*count)++;
    urls[index] = (mpd_dash_list_url){resource->offset, resource->length, resource->reserved};
    slots[slot] = (uint16_t)(index + 1);
    return index;
}

static int32_t inherited_list_child(const plan *p, int32_t list, int32_t kind)
{
    int32_t child = child_kind(p, list, kind);
    if (child != 0)
        return child;

    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names, p->doc->source_length, p->doc->token_count};
    const int32_t scopes[] = {p->track.adaptation, p->track.period};
    for (size_t i = 0; i < sizeof scopes / sizeof *scopes; ++i) {
        const int32_t parent = dash_xml_find_child(xml, scopes[i], MPD_DASH_SEGMENTLIST);
        if (parent < 0)
            return parent;
        if (parent != list) {
            child = child_kind(p, parent, kind);
            if (child != 0)
                return child;
        }
    }
    return 0;
}

static slice read_noted_literal_media(const stream_list_input *stream, const mpd_dash_stream_list_run *run,
    const uint8_t *note)
{
    dash_stream_cursor replay = {.position = run->source_first};
    mpd_xml_token media, range;
    int32_t literal;
    const int32_t status = dash_stream_noted_list_row(&replay, &stream->snapshot->source,
        stream->input, stream->input_capacity, run->source_last, note, false, &media, &range, &literal);
    if (status <= 0 || range.kind || literal != media.length)
        return (slice){0};
    return list_attribute_bytes(stream->input, &media);
}

[[gnu::noinline]] static bool seed_wide_list_prefix(plan *p, const mpd_url_base *base, slice notes, int32_t first_run)
{
    enum { max_unshared_end = 24, min_extra_prefix_bytes = 16 * 1024 };
    const mpd_dash_stream_list_run *run = p->stream->snapshot->runs + first_run;
    const uint8_t *first = notes.text + 1, *longest = NULL, *second = NULL;
    const int32_t first_length = dash_replay_record_int32(first + 3 * dash_replay_field_bytes);
    int32_t longest_length = 0, second_length = 0;
    for (int32_t row = 1; row < run->rows; ++row) {
        const uint8_t *record = first + row * dash_replay_record_bytes;
        const int32_t length = dash_replay_record_int32(record + 3 * dash_replay_field_bytes);
        if (length > longest_length) {
            second = longest;
            second_length = longest_length;
            longest = record;
            longest_length = length;
        } else if (length > second_length) {
            second = record;
            second_length = length;
        }
    }
    if (first_length < MPD_DASH_STREAM_INITIAL_INPUT || second_length - first_length < min_extra_prefix_bytes ||
        longest_length - second_length > max_unshared_end)
        return false;

    const int32_t used = p->result.url_bytes;
    mpd_dash_packed_list_plan *packed = p->packed_list->result;
    const int32_t max_url_bytes = packed->max_url_bytes;
    const slice anchor = read_noted_literal_media(p->stream, run, longest);
    mpd_dash_location ignored;
    if (anchor.length != longest_length || trim(anchor).length != anchor.length ||
        save_relative_list_url(p, base, anchor, &ignored) <= 0)
        return false;
    const uint8_t *body = p->work->urls + packed->prefix.offset + packed->prefix.length - anchor.length;
    const slice first_url = read_noted_literal_media(p->stream, run, first);
    const size_t first_prefix = (size_t)(first_length - max_unshared_end);
    if (first_url.length == first_length && mpd_matching_prefix(body, first_url.text, first_prefix) == first_prefix) {
        const slice witness = read_noted_literal_media(p->stream, run, second);
        const size_t long_prefix = (size_t)(second_length - max_unshared_end);
        if (witness.length == second_length && mpd_matching_prefix(body, witness.text, long_prefix) == long_prefix)
            return true;
    }

    p->result.url_bytes = used;
    packed->prefix = (mpd_dash_location){0};
    packed->max_url_bytes = max_url_bytes;
    return false;
}

static int32_t list_plan_rows(plan *p, const mpd_dash_addressing *address, int32_t first_run, bool *seeded)
{
    const bool streamed = p->stream != NULL;
    if (streamed && p->base.length > 0)
        p->base.text = p->work->urls + p->result.base_url.offset;
    int32_t init = inherited_list_child(p, address->element, MPD_DASH_INITIALIZATION);
    if (init < 0)
        return init;
    mpd_url_base base;
    mpd_url_prepare_base(&base, p->base.text, (size_t)p->base.length);
    int32_t status = location_from_attributes(p, init, "sourceURL", 9, "range", 5, true, &base, &p->result.initialization);
    if (status < 0)
        return status;
    const bool packed = p->packed_list != NULL;
    int32_t end = child_end(p, address->element);
    if (end < 0)
        return end;
    if (packed && p->packed_list->affine) {
        if (streamed) {
            for (int32_t i = address->element + 1; i < end; ++i) {
                if (p->snapshot->tokens[i].kind == MPD_XML_OPEN &&
                    (p->snapshot->tokens[i].flags & (MPD_XML_DASH_LIST_RUN | MPD_XML_DASH_LIST_RANGE)) ==
                        (MPD_XML_DASH_LIST_RUN | MPD_XML_DASH_LIST_RANGE))
                    return affine_ranged_list_plan(p, &base, address->element, end, first_run);
            }
        }
        return affine_list_plan(p, &base, address->element, end, first_run);
    }
    const mpd_dash_compact_list_workspace *compact = packed ? p->packed_list->rows : NULL;
    const bool entropy = pack_independent_list_urls(p, first_run, end);
    const dash_base64url_pack_fn pack = entropy ? dash_base64url_pack_writer() : NULL;
    slice notes = {0};
    if (!entropy)
        notes = distinct_list_notes(p, address->element, end, first_run);
    const bool distinct_media = notes.length > 0;
    const int32_t range_stride = compact ? p->packed_list->range_stride : dash_range_stride_full;
    const bool dictionary = compact && p->packed_list->dictionary_slots;
    int32_t dictionary_count = 0, previous_dictionary_id = 0;
    const bool cache_urls = streamed && compact && compact->ranges && !entropy && !dictionary;
    mpd_dash_list_url url_cache[list_url_cache_slots];
    if (cache_urls)
        __builtin_memset(url_cache, 0, sizeof url_cache);
    if (packed) {
        const int32_t base_length = p->result.base_url.length, init_length = p->result.initialization.length;
        p->packed_list->result->max_url_bytes = base_length > init_length ? base_length : init_length;
        if (seeded && distinct_media)
            *seeded = seed_wide_list_prefix(p, &base, notes, first_run);
    }

    const mpd_dash_list_plan_workspace *list = p->list;
    const bool in_place = list && !list->references;
    const int32_t output_capacity = compact ? compact->row_capacity : p->work->segment_capacity;
    const int32_t reference_capacity = !list ? 0 : in_place ? output_capacity : list->reference_capacity;
    const int64_t limit = (int64_t)p->first + p->options->max_references;
    const int32_t last = limit < p->last ? (int32_t)limit : p->last;
    const int32_t declaration_limit = p->options->max_declarations;
    const int32_t full_limit = declaration_limit < last ? declaration_limit : last;
    const bool full_inline = !packed && p->options->last == 0 && p->first == 1 && list &&
        declaration_limit <= reference_capacity && full_limit <= list->hash_capacity / 2;
    const bool bounded = packed || full_inline || (p->options->last != 0 && list && last <= reference_capacity &&
        last <= list->hash_capacity / 2);
    int32_t keep = full_inline ? full_limit : last;
    if (packed) {
        if (keep > reference_capacity)
            keep = reference_capacity;
        if (keep > list->hash_capacity / 2)
            keep = list->hash_capacity / 2;
    }
    dash_list_selector selector;
    if (bounded && keep > 0) {
        int32_t slots = 2;
        while (slots / 2 < keep)
            slots *= 2;
        dash_list_selector_begin(&selector, p->work->urls, list->references, p->work->segments, compact,
            list->hash, slots, keep, range_stride);
        if (dictionary)
            selector.ordinals = p->packed_list->dictionary->ordinals;
    }
    int32_t declared = 0, count = 0;
    slice previous_media = {0};
    int32_t previous_media_run = 0;
    int32_t anchor_media_run = 0;
    mpd_dash_location previous_url = {0};
    uint32_t previous_packet_hash = 0;
    const uint8_t *source = p->doc->source;
    list_row_cursor cursor = {.child = address->element + 1, .end = end, .run_index = first_run};
    slice raw, range_token;
    // The streamed plan reads its base from the URL arena, freeing this span for replay.
    uint8_t *previous_cache = streamed && !entropy ? buffer(p, 0) : NULL;
    const int32_t previous_capacity = p->size * (streamed && packed && !entropy ? 2 : 1);
    const bool may_cache_tail = packed && !entropy && !distinct_media && can_borrow_list_url(p);
    while ((status = next_list_row(p, source, &cursor, &raw, &range_token, true)) > 0) {
        if (++declared > p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
        int32_t used = p->result.url_bytes;
        mpd_dash_location resource = {0};
        // A shared run prefix is usable only for two rows read through its notes.
        const int32_t media_run = cursor.literal >= dash_replay_common_prefix_bytes && cursor.replay_common_media_prefix
            ? cursor.replay_end : 0;
        const size_t checked = media_run > 0 && media_run == previous_media_run ? dash_replay_common_prefix_bytes : 0;
        // A final certified run has no later row that could need the cached prefix.
        const bool cache_tail = may_cache_tail && media_run > 0 && cursor.child == end;
        const slice cache_media = cache_tail ? (slice){raw.text + dash_replay_common_prefix_bytes,
            raw.length - dash_replay_common_prefix_bytes} : raw;
        const bool compare_tail = cache_tail && checked;
        const slice compare_media = compare_tail ? cache_media : raw;
        const bool same_media = cursor.reused_media ||
            (compare_tail && !compare_media.length ? previous_media.text && !previous_media.length :
                same_list_media_after_prefix(compare_media, previous_media, compare_tail ? 0 : checked));
        if (bounded && !full_inline && count == last) {
            slice range;
            status = same_media ? decode_list_range(p, range_token, &range) :
                validate_list_tail(p, &base, raw, range_token, cursor.literal);
            if (status < 0)
                return status;
            if (!same_media && !entropy && !distinct_media) {
                previous_media = remember_list_media(cache_media, previous_cache, previous_capacity);
                previous_media_run = media_run;
            }
            continue;
        }
        if (same_media) {
            resource = previous_url;
            status = read_list_range(p, range_token, &resource);
        } else if (packed) {
            if (streamed)
                previous_media = (slice){0};
            status = packed_list_location(p, &base, raw, range_token, cursor.literal, media_run, &anchor_media_run,
                pack, &resource);
        } else {
            status = 0;
            // Distinct replay rows do not need space for the prior raw URL.
            if (distinct_media && cursor.literal >= MPD_DASH_STREAM_INITIAL_INPUT && cursor.literal < raw.length)
                status = save_canonical_list_query(p, raw, range_token, cursor.literal, media_run, &anchor_media_run,
                    &resource);
            if (status == 0)
                status = location_from_values(p, raw, range_token, true, &base, &resource);
        }
        if (status < 0)
            return status;
        if (resource.length > 0 || resource.reserved > 0) {
            if (!packed && is_list_initialization(p, (slice){p->work->urls + resource.offset, resource.length})) {
                p->result.url_bytes = used;
            } else {
                if (count == reference_capacity || (packed && count == keep) ||
                    (compact && !compact->ranges && resource.flags))
                    return MPD_DASH_CAPACITY;
                mpd_dash_list_url *url_slot = NULL;
                const uint32_t packet_hash = (cache_urls || dictionary) && !same_media ?
                    list_url_cache_hash(p->work->urls, &resource) : previous_packet_hash;
                if (cache_urls && !same_media && resource.length > 0 && resource.offset == used) {
                    const uint8_t *urls = p->work->urls;
                    url_slot = url_cache + (packet_hash & (list_url_cache_slots - 1));
                    if (url_slot->length == resource.length && url_slot->prefix_bytes == resource.reserved &&
                        mpd_matching_prefix(urls + url_slot->offset, urls + used, (size_t)resource.length) ==
                            (size_t)resource.length) {
                        resource.offset = url_slot->offset;
                        p->result.url_bytes = used;
                        url_slot = NULL;
                    }
                }
                int32_t identifier = previous_dictionary_id;
                if (dictionary && !same_media) {
                    identifier = list_url_ordinal(p, &resource, packet_hash, used, &dictionary_count);
                    if (identifier < 0)
                        return identifier;
                }
                const mpd_dash_list_row entry = {dictionary ? 0 : resource.offset, dictionary ? 0 : resource.length,
                    resource.flags ? resource.first_byte : -1, resource.flags ? resource.last_byte : -1};
                if (!dash_range_fits(range_stride, entry.start, entry.end))
                    return MPD_DASH_RANGE_STORAGE_UNSUPPORTED;
                const bool keep_row = !bounded ||
                    ((!full_inline || count < last) && dash_list_selector_keep(&selector, &entry, dictionary ? (uint32_t)identifier : resource.reserved,
                        cache_urls || dictionary ? &packet_hash : NULL));
                if (!keep_row && !full_inline) {
                    p->result.url_bytes = used;
                    continue;
                }
                if (url_slot)
                    *url_slot = (mpd_dash_list_url){resource.offset, resource.length, resource.reserved};
                previous_packet_hash = packet_hash;
                previous_dictionary_id = identifier;
                // Kept rows can share URL bytes while preserving their own ranges.
                if (!same_media && !entropy && !distinct_media) {
                    previous_media = remember_list_media(cache_media, previous_cache, previous_capacity);
                    previous_media_run = media_run;
                }
                previous_url = (mpd_dash_location){
                    .offset = resource.offset, .length = resource.length, .reserved = resource.reserved};
                if (packed && keep_row && media_run > 0 && cursor.replay_equal_media && cursor.owned_media_run != media_run &&
                    mpd_url_has_scheme((mpd_url_span){raw.text, (size_t)raw.length}))
                    cursor.owned_media_run = media_run;
                // A full expanded plan retains provisional URL bytes even
                // when the selector discards their rows.
                if (!keep_row)
                    continue;
                if (bounded) {
                    if (!in_place && count >= p->first - 1 && count - (p->first - 1) < p->work->segment_capacity)
                        p->work->segments[count - (p->first - 1)] = (mpd_dash_plan_segment){
                            .resource = resource, .number = (int64_t)count + 1};
                } else if (in_place) {
                    p->work->segments[count] = (mpd_dash_plan_segment){.resource = resource};
                } else {
                    list->references[count] = entry;
                }
                ++count;
            }
        }
    }
    if (status < 0)
        return status;

    if (dictionary)
        *p->packed_list->dictionary_count = dictionary_count;

    if (count == 0) {
        p->result.media = p->result.base_url;
        return 0;
    }

    int32_t to_hash = count < last ? count : last;
    if (to_hash < p->first)
        return 0;
    if (to_hash > list->hash_capacity / 2)
        return MPD_DASH_CAPACITY;

    int32_t selected;
    if (bounded) {
        selected = count - (p->first - 1);
        if (in_place && p->first > 1) {
            const int32_t skip = p->first - 1;
            if (compact) {
                if (dictionary)
                    move_list_window(p->packed_list->dictionary->ordinals, skip, selected, 1);
                else
                    move_list_window(compact->rows, skip, selected, sizeof(*compact->rows));
                if (compact->ranges)
                    move_list_window(compact->ranges, skip, selected, (size_t)range_stride);
            } else {
                move_list_window(p->work->segments, skip, selected, sizeof(*p->work->segments));
            }
        }
    } else {
        selected = mpd_select_dash_list_segments(p->work->urls, list->references, count,
            p->first, last, list->hash, list->hash_capacity, p->work->segments, p->work->segment_capacity);
    }
    if (selected < 0)
        return selected;
    if (selected > p->options->max_references)
        return MPD_DASH_ITEM_LIMIT;
    if (selected > output_capacity)
        return MPD_DASH_CAPACITY;

    p->result.segment_count = selected;
    return 0;
}

static int32_t stream_list_decode(const plan *p, slice raw, uint8_t *input, int32_t literal, int32_t span, slice *value)
{
    if (!input || raw.length <= 0)
        return decode_bytes(p, raw, buffer(p, span), value);
    uint8_t *const bytes = input + (raw.text - input);
    if (literal < 0)
        return decode_bytes_into(raw, bytes, raw.length, value);
    const int32_t suffix = raw.length - literal;
    const int32_t decoded = suffix ?
        mpd_decode_dash_xml_value_utf8(raw.text + literal, suffix, bytes + literal, suffix, 1) : 0;
    if (decoded < 0)
        return decoded;
    *value = (slice){raw.text, literal + decoded};
    return 0;
}

static int32_t stream_list_values(const plan *p, slice media, slice raw_range, uint8_t *input,
    int32_t literal, slice *reference, slice *range)
{
    int32_t status = stream_list_decode(p, media, input, literal, 2, reference);
    if (status >= 0)
        status = stream_list_decode(p, raw_range, input, -1, 3, range);
    if (status >= 0)
        *reference = trim(*reference);
    return status;
}

static bool borrow_relative_stream_url(const plan *p, const mpd_url_base *base, slice reference, slice range,
    dash_stream_cursor *cursor, mpd_dash_location *location, slice *url)
{
    const mpd_url_span directory = mpd_url_shared_directory(base);
    uint8_t *const input = p->stream->input;
    const int32_t available = p->stream->input_capacity - reference.length;
    if (!directory.length || directory.length > (size_t)available)
        return false;
    const int32_t prefix = (int32_t)directory.length;
    const int32_t length = prefix + reference.length;
    const int32_t offset = (int32_t)(reference.text - input);
    // Keep the existing arena route when borrowing would need to move the
    // input and the complete URL fits in the caller's arena.
    if ((offset < prefix && length <= p->work->url_capacity - p->result.url_bytes) ||
        !mpd_url_relative_path_unchanged((mpd_url_span){reference.text, (size_t)reference.length}))
        return false;

    *location = (mpd_dash_location){.length = length};
    read_range(range, location);
    uint8_t *const start = input + (offset >= prefix ? offset - prefix : 0);
    if (offset < prefix) {
        const int32_t consumed = cursor->position - cursor->buffer_offset;
        if (length > consumed) {
            const int32_t shift = length - consumed;
            const int32_t limit = p->stream->input_capacity - shift;
            const int32_t kept = cursor->buffered < limit ? cursor->buffered : limit;
            // Preserve the unread suffix that the resolved URL would overwrite.
            for (int32_t i = kept; i > consumed; --i)
                input[i - 1 + shift] = input[i - 1];
            cursor->buffer_offset -= shift;
            cursor->buffered = kept + shift;
        }
        uint8_t *const dest = input + prefix;
        for (int32_t i = reference.length; i > 0; --i)
            dest[i - 1] = reference.text[i - 1];
    }
    // The row is already consumed. Its markup can hold the resolved prefix.
    __builtin_memcpy(start, directory.bytes, directory.length);
    *url = (slice){start, length};
    return true;
}

static int32_t stream_list_location(plan *p, const mpd_url_base *base, slice reference, slice range,
    bool from_input, dash_stream_cursor *cursor, mpd_dash_location *location, slice *url)
{
    enum { borrow_min_bytes = 2048 };
    if (from_input && reference.length >= borrow_min_bytes) {
        if (canonical_query_head(reference)) {
            *location = (mpd_dash_location){.length = reference.length};
            read_range(range, location);
            *url = reference;
            return 1;
        }
        if (cursor && borrow_relative_stream_url(p, base, reference, range, cursor, location, url))
            return 1;
    }

    const int32_t status = save_location(p, reference, range, true, base, location);
    *url = location->length > 0 ? (slice){p->work->urls + location->offset, location->length} : (slice){0};
    return status;
}

[[gnu::noinline]] static int32_t stream_list_slot_equals(plan *p, const mpd_url_base *base, list_row_cursor *cursor,
    const mpd_dash_stream_list_slot *slot, const mpd_dash_location *current, slice *current_url, bool *borrowed)
{
    slice media, range;
    uint8_t short_row[256], *input = NULL;
    if (slot->row < 0) {
        const stream_list_input *stream = p->stream;
        const mpd_dash_source *source = &stream->snapshot->source;
        mpd_xml_token media_token, range_token;
        input = short_row;
        int32_t status = dash_read_stream_list_row_at(source, ~slot->row, input, sizeof short_row,
            &media_token, &range_token);
        if (status == MPD_DASH_CAPACITY) {
            if (*borrowed) {
                mpd_dash_location saved;
                status = save_url(p, *current_url, &saved);
                if (status < 0)
                    return status;
                current_url->text = p->work->urls + saved.offset;
                *borrowed = false;
            }
            cursor->replay.buffered = 0;
            input = stream->input;
            status = dash_read_stream_list_row_at(source, ~slot->row, input, stream->input_capacity,
                &media_token, &range_token);
        }
        if (status < 0)
            return status;
        media = list_attribute_bytes(input, &media_token);
        range = list_attribute_bytes(input, &range_token);
    } else {
        const mpd_xml_token *media_token = NULL, *range_token = NULL;
        list_row_attributes(p, slot->row, &media_token, &range_token);
        media = token_bytes(p, media_token);
        range = token_bytes(p, range_token);
    }
    slice reference, byte_range;
    int32_t status = stream_list_values(p, media, range, input, -1, &reference, &byte_range);
    if (status < 0)
        return status;
    mpd_dash_location prior = {0};
    const int32_t used = p->result.url_bytes;
    slice prior_url;
    status = stream_list_location(p, base, reference, byte_range, input != NULL, NULL, &prior, &prior_url);
    p->result.url_bytes = used;
    if (status < 0)
        return status;
    return current->length == prior.length && current->flags == prior.flags &&
        current->first_byte == prior.first_byte && current->last_byte == prior.last_byte &&
        mpd_bytes_equal(current_url->text, prior_url.text, (size_t)current->length);
}

static int32_t stream_list_keep(plan *p, const mpd_url_base *base, list_row_cursor *cursor,
    const mpd_dash_location *location, slice *url, int32_t source_row, bool borrowed)
{
    const stream_list_visit *visit = p->stream->visit;
    const uint32_t mask = (uint32_t)visit->slot_count - 1;
    uint32_t hash = dash_list_location_hash(url->text, location);
    if (!hash)
        hash = 1;
    uint32_t position = hash & mask;
    for (int32_t probe = 0; probe < visit->slot_count; ++probe, position = (position + 1) & mask) {
        mpd_dash_stream_list_slot *slot = visit->slots + position;
        if (!slot->hash) {
            *slot = (mpd_dash_stream_list_slot){hash, source_row};
            return 1;
        }
        if (slot->hash == hash) {
            int32_t status = stream_list_slot_equals(p, base, cursor, slot, location, url, &borrowed);
            if (status != 0)
                return status > 0 ? 0 : status;
        }
    }
    return MPD_DASH_CAPACITY;
}

static bool uses_ordered_stream_run(const plan *p, int32_t element, int32_t end, int32_t first_run)
{
    const mpd_dash_stream_snapshot *snapshot = p->stream->snapshot;
    if (!(snapshot->snapshot.live.reserved & dash_stream_ordered_run_tag) || first_run != 0 || snapshot->run_count != 1)
        return false;
    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names,
        p->doc->source_length, p->doc->token_count};
    bool found = false;
    for (int32_t child = element + 1; child < end;) {
        if (dash_xml_element_kind(xml, child) == MPD_DASH_SEGMENTURL) {
            const mpd_xml_token *token = xml.tokens + child;
            if (found || !(token->flags & MPD_XML_DASH_LIST_RUN) || token->offset != snapshot->runs[0].xml_offset)
                return false;
            found = true;
        }
        child = dash_xml_next_child(xml.tokens, xml.names, child, end);
        if (child < 0)
            return false;
    }
    return found;
}

[[gnu::noinline]] static int32_t prove_stream_list_order(const plan *p, int32_t element, int32_t end, int32_t first_run)
{
    list_row_cursor cursor = {.child = element + 1, .end = end, .run_index = first_run};
    int32_t status, count = 0;
    uint64_t previous = 0;
    slice media, range;
    const uint8_t *const source = p->doc->source;
    while ((status = next_list_row(p, source, &cursor, &media, &range, false)) > 0) {
        if (count == p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
        uint64_t number;
        if (!dash_stream_list_number(media.text, media.length, &number) || (count && number <= previous))
            return MPD_DASH_COMPACT_UNSUPPORTED;
        previous = number;
        ++count;
    }
    return status;
}

#include "dash-list-fragments.h"

[[gnu::noinline]] static int32_t visit_stream_list(plan *p, const mpd_dash_addressing *address)
{
    const int32_t end = child_end(p, address->element);
    const int32_t init = inherited_list_child(p, address->element, MPD_DASH_INITIALIZATION);
    if (end < 0 || init < 0)
        return end < 0 ? end : init;
    if (p->base.length > 0)
        p->base.text = p->work->urls + p->result.base_url.offset;
    mpd_url_base base;
    mpd_url_prepare_base(&base, p->base.text, (size_t)p->base.length);
    int32_t status = location_from_attributes(p, init, "sourceURL", 9, "range", 5, true, &base,
        &p->result.initialization);
    if (status < 0)
        return status;

    const stream_list_visit *visit = p->stream->visit;
    if (visit->fragment)
        return visit_literal_stream_list(p, address->element, end, &base);
    const int32_t first_run = first_list_run(p, address->element);
    const bool ordered = uses_ordered_stream_run(p, address->element, end, first_run);
    if (ordered) {
        if (!visit->slots && p->stream->snapshot->runs[0].rows > p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
    } else if (visit->slots) {
        __builtin_memset(visit->slots, 0, (size_t)visit->slot_count * sizeof(*visit->slots));
    } else {
        status = prove_stream_list_order(p, address->element, end, first_run);
        if (status < 0)
            return status;
    }
    const int32_t retained = p->result.url_bytes;
    const uint8_t *const source = p->doc->source;
    list_row_cursor cursor = {.child = address->element + 1, .end = end, .run_index = first_run};
    int32_t declared = 0, unique = 0;
    slice media, range;
    int32_t source_row;
    while ((status = next_list_row_at(p, source, &cursor, &media, &range, true, &source_row)) > 0) {
        if (declared == p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
        ++declared;
        uint8_t *const input = source_row < 0 ? p->stream->input : NULL;
        slice reference, byte_range;
        status = stream_list_values(p, media, range, input, cursor.literal, &reference, &byte_range);
        if (status < 0)
            return status;
        if (unique == p->last) {
            status = validate_list_url_length(&base, reference);
            if (status < 0)
                return status;
            continue;
        }
        mpd_dash_plan_segment segment = {0};
        slice url;
        status = stream_list_location(p, &base, reference, byte_range, input != NULL, &cursor.replay, &segment.resource, &url);
        if (status < 0)
            return status;
        const bool borrowed = status > 0;
        status = 0;
        if (url.length && !is_list_initialization(p, url)) {
            status = visit->slots && !ordered ?
                stream_list_keep(p, &base, &cursor, &segment.resource, &url, source_row, borrowed) : 1;
        }
        p->result.url_bytes = retained;
        if (status < 0)
            return status;
        if (!status || ++unique < p->first)
            continue;
        if (p->result.segment_count == p->options->max_references)
            return MPD_DASH_ITEM_LIMIT;
        segment.number = unique;
        segment.resource.offset = 0;
        if (!visit->callback(visit->context, p->result.segment_count++, &segment, url.text, url.length))
            return 0;
    }
    if (unique == 0)
        p->result.media = p->result.base_url;
    return status;
}

static int32_t list_plan(plan *p, const mpd_dash_addressing *address)
{
    if (p->stream && p->stream->visit)
        return visit_stream_list(p, address);
    const int32_t first_run = first_list_run(p, address->element);
    if (!p->stream || !p->packed_list || !p->packed_list->anchors || p->packed_list->dictionary ||
        p->first != 1 || p->options->last != 0 ||
        first_run >= p->stream->snapshot->run_count)
        return list_plan_rows(p, address, first_run, NULL);
    const mpd_dash_stream_list_run *run = p->stream->snapshot->runs + first_run;
    if (run->has_range || run->rows < 4 || run->rows > p->options->max_references ||
        run->rows > p->options->max_declarations || run->long_prefixes != 1 ||
        run->longest_value_bytes != UINT16_MAX || !can_borrow_list_url(p))
        return list_plan_rows(p, address, first_run, NULL);

    const plan initial = *p;
    const mpd_dash_packed_list_plan initial_packed = *p->packed_list->result;
    const dash_list_anchors initial_anchors = *p->packed_list->anchors;
    bool seeded = false;
    const int32_t status = list_plan_rows(p, address, first_run, &seeded);
    if (status != MPD_DASH_CAPACITY || !seeded)
        return status;
    *p = initial;
    *p->packed_list->result = initial_packed;
    *p->packed_list->anchors = initial_anchors;
    return list_plan_rows(p, address, first_run, NULL);
}

static int32_t set_ordered_list_timing(plan *p, int32_t element, int32_t count);

static int32_t ordered_list_plan(plan *p, const mpd_dash_addressing *address)
{
    const uint8_t *source = p->doc->source;
    if (!source)
        return MPD_DASH_INVALID;
    const int32_t element = address->element;
    const int32_t end = child_end(p, element);
    const int32_t init = inherited_list_child(p, element, MPD_DASH_INITIALIZATION);
    if (end < 0 || init < 0)
        return end < 0 ? end : init;

    int64_t start_number, scale;
    int32_t status = attr_integer(p, attribute(p, element, "startNumber", 11), 1, &start_number);
    if (status >= 0)
        status = attr_integer(p, attribute(p, element, "timescale", 9), 1, &scale);
    if (status >= 0)
        status = attr_integer(p, attribute(p, element, "presentationTimeOffset", 22), 0,
            &p->result.presentation_time_offset);
    if (status < 0)
        return status;
    start_number = start_number >= 0 ? start_number : 1;
    p->result.timescale = scale > 0 ? scale : 1;

    mpd_url_base base;
    mpd_url_prepare_base(&base, p->base.text, (size_t)p->base.length);
    status = location_from_attributes(p, init, "sourceURL", 9, "range", 5, true, &base, &p->result.initialization);
    if (status < 0)
        return status;

    list_row_cursor cursor = {.child = element + 1, .end = end, .run_index = first_list_run(p, element)};
    int32_t position = 0;
    int32_t count = 0;
    slice media, range;
    while ((status = next_list_row(p, source, &cursor, &media, &range, true)) > 0) {
        if (position == p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
        ++position;
        if (position < p->first || position > p->last)
            continue;

        if (count == p->options->max_references)
            return MPD_DASH_ITEM_LIMIT;
        if (count == p->work->segment_capacity)
            return MPD_DASH_CAPACITY;

        mpd_dash_plan_segment segment = {0};
        if (ckd_add(&segment.number, start_number, (int64_t)position - 1))
            return MPD_DASH_ITEM_LIMIT;
        status = location_from_values(p, media, range, false, &base, &segment.resource);
        if (status < 0)
            return status;
        p->work->segments[count++] = segment;
    }
    if (status < 0)
        return status;

    p->result.segment_count = count;
    return count == 0 ? 0 : set_ordered_list_timing(p, element, count);
}

static template_attributes read_template_attributes(const plan *p, const mpd_dash_addressing *address)
{
    const dash_xml_view view = {p->doc->source, p->snapshot->tokens, p->snapshot->names,
        p->doc->source_length, p->doc->token_count};
    const int32_t scopes[] = {address->element, address->related};
    const bool read_live_offset = p->options->now_utc_ticks > 0;
    template_attributes result = {0};

    for (unsigned scope = 0; scope < 2; ++scope) {
        int32_t element = scopes[scope];
        if (element <= 0 || element >= view.token_count)
            continue;

        for (int32_t a = element + 1; a < view.token_count && view.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
            if (view.names[a].namespace_id != 0)
                continue;

            const mpd_xml_token **slot = NULL;
            switch (view.names[a].local_length) {
            case 5:
                if (dash_xml_name_is(view, a, "media", 5))
                    slot = &result.media;
                else if (dash_xml_name_is(view, a, "index", 5))
                    slot = &result.index;
                break;
            case 8:
                if (dash_xml_name_is(view, a, "duration", 8))
                    slot = &result.duration;
                break;
            case 9:
                if (dash_xml_name_is(view, a, "timescale", 9))
                    slot = &result.timescale;
                break;
            case 11:
                if (dash_xml_name_is(view, a, "startNumber", 11))
                    slot = &result.start_number;
                break;
            case 14:
                if (dash_xml_name_is(view, a, "initialization", 14))
                    slot = &result.initialization;
                break;
            case 22:
                if (dash_xml_name_is(view, a, "presentationTimeOffset", 22))
                    slot = &result.presentation_time_offset;
                else if (read_live_offset && dash_xml_name_is(view, a, "availabilityTimeOffset", 22))
                    slot = &result.availability_time_offset;
                break;
            }

            // Presence, including an empty value, in the primary scope shadows the inherited attribute.
            if (slot && !*slot)
                *slot = view.tokens + a;
        }
    }

    return result;
}

[[gnu::noinline]] static int32_t inherit_period_template(const plan *p, const mpd_dash_addressing *address,
    template_attributes *attributes)
{
    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names,
        p->doc->source_length, p->doc->token_count};
    int32_t period = dash_xml_find_child(xml, p->track.period, MPD_DASH_SEGMENTTEMPLATE);
    if (period <= 0)
        return period;
    if (period == address->element || period == address->related)
        return 0;

    const mpd_dash_addressing ancestor = {.element = period};
    const template_attributes inherited = read_template_attributes(p, &ancestor);
    if (!inherited.media)
        return 0;
    attributes->media = inherited.media;
    if (!attributes->timescale)
        attributes->timescale = inherited.timescale;
    if (!attributes->presentation_time_offset)
        attributes->presentation_time_offset = inherited.presentation_time_offset;
    if (!attributes->start_number)
        attributes->start_number = inherited.start_number;
    if (!attributes->duration)
        attributes->duration = inherited.duration;
    if (!attributes->initialization)
        attributes->initialization = inherited.initialization;
    if (!attributes->index)
        attributes->index = inherited.index;
    if (!attributes->availability_time_offset)
        attributes->availability_time_offset = inherited.availability_time_offset;
    return period;
}

static int64_t period_last_start(int64_t ticks, int64_t scale, int64_t offset)
{
    if (ticks < 0)
        return INT64_MIN;
    int64_t remainder = ticks % ticks_per_second;
    int64_t tail = remainder * (scale % ticks_per_second);
    _BitInt(128) end = (_BitInt(128))(ticks / ticks_per_second) * scale
        + (_BitInt(128))remainder * (scale / ticks_per_second)
        + (tail + ticks_per_second - 1) / ticks_per_second + offset - 1;
    return end > INT64_MAX ? INT64_MAX : end < INT64_MIN ? INT64_MIN : (int64_t)end;
}

static int32_t set_ordered_list_timing(plan *p, int32_t element, int32_t count)
{
    const int32_t skip = p->first - 1;
    mpd_dash_plan_segment *segments = p->work->segments;
    const mpd_xml_token *duration_token = attribute(p, element, "duration", 8);
    if (duration_token) {
        int64_t duration;
        int32_t status = attr_duration(p, duration_token, &duration);
        if (status < 0)
            return status;
        if (duration <= 0)
            return MPD_DASH_INVALID;

        const _BitInt(128) first = (_BitInt(128))skip * duration + p->result.presentation_time_offset;
        if (first + (_BitInt(128))(count - 1) * duration > INT64_MAX)
            return MPD_DASH_ITEM_LIMIT;
        int64_t time = (int64_t)first;
        for (int32_t i = 0;;) {
            segments[i].time = time;
            segments[i].duration = duration;
            if (++i == count)
                break;
            time += duration;
        }
        return 0;
    }

    const int32_t timeline = child_kind(p, element, MPD_DASH_SEGMENTTIMELINE);
    if (timeline <= 0)
        return timeline;

    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names, p->doc->source_length, p->doc->token_count};
    int32_t needed;
    int64_t period_ticks;
    int32_t status = dash_resolve_period_timing(xml, p->doc->root, p->track.period, buffer(p, 2), p->size,
        &needed, &period_ticks, NULL);
    if (status < 0)
        return status;
    const int64_t bound = status > 0 ? period_last_start(period_ticks, p->result.timescale,
        p->result.presentation_time_offset) : INT64_MIN;
    const uint32_t flags = p->snapshot->live.reserved;
    const bool projected = (flags & dash_stream_snapshot_tag) != 0;
    const bool certified_sparse = (flags & (sparse_snapshot_tag | timeline_snapshot_tag | buffered_sparse_tag)) != 0 ||
        (projected && p->options->last != 0);
    if (!p->work->runs) {
        if (p->work->run_capacity != 0)
            return MPD_DASH_INVALID;
        return dash_write_ordered_list_timeline(xml, timeline, bound, skip, count, p->options->max_declarations,
            segments, certified_sparse, projected);
    }

    dash_timeline_window window;
    status = mpd_plan_dash_timeline_window(xml, timeline, bound, skip, skip + count, p->options->max_declarations,
        p->work->runs, p->work->run_capacity, &window, certified_sparse, NULL, projected);
    if (status < 0)
        return status;
    if (window.segments != skip + count)
        return MPD_DASH_INVALID;
    if (window.run_count > p->work->run_capacity)
        return MPD_DASH_CAPACITY;

    int32_t written = 0;
    int32_t leading = window.leading_skip;
    for (int32_t i = 0; i < window.run_count; ++i) {
        written = dash_write_ordered_timing_run(segments, count, written, p->work->runs[i], leading);
        if (written < 0)
            return written;
        leading = 0;
    }
    return written == count ? 0 : MPD_DASH_INVALID;
}

static int32_t prepare_template(plan *p, const mpd_xml_token *token, slice input, slice id, int64_t bandwidth,
    bool media, mpd_url_base *base, bool *base_ready,
    mpd_dash_render_request *request, int32_t *timing, bool *uses_time)
{
    prepared_template *cache = p->prepared ? p->prepared->compiled_templates : NULL;
    if (cache && media)
        ++cache;
    uint8_t *source = buffer(p, p->reuse_base_scratch ? 0 : 3);
    if (cache && p->work->part_capacity > 0) {
        const uintptr_t text = (uintptr_t)source, parts = (uintptr_t)p->work->parts;
        const size_t part_bytes = (size_t)p->work->part_capacity * sizeof(*p->work->parts);
        if (text <= parts ? parts - text < (size_t)p->size : text - parts < part_bytes)
            cache = NULL;
    }
    int32_t count, parts;
    if (cache && cache->token == token && cache->base_length == p->base.length &&
        cache->scratch_size == p->size &&
        cache->part_count <= p->work->part_capacity &&
        (!p->base.length || mpd_matching_prefix(cache->base, p->base.text, (size_t)p->base.length) ==
            (size_t)p->base.length)) {
        count = cache->length;
        parts = cache->part_count;
        __builtin_memcpy(source, cache->source, (size_t)count);
        if (parts)
            __builtin_memcpy(p->work->parts, cache->parts, (size_t)parts * sizeof(*p->work->parts));
        *timing = cache->timing;
        *uses_time = cache->uses_time;
    } else {
        if (base && !*base_ready && !media) {
            const slice relative = trim(input);
            if (relative.length && !mpd_url_has_scheme((mpd_url_span){relative.text, (size_t)relative.length})) {
                mpd_url_prepare_base(base, p->base.text, (size_t)p->base.length);
                *base_ready = true;
            }
        }
        count = *base_ready
            ? mpd_url_resolve_from_base(base, input.text, input.length, MPD_URL_DASH, source, p->size)
            : mpd_resolve_url_utf8(p->base.text, p->base.length, input.text, input.length, MPD_URL_DASH, source, p->size);
        if (count < 0)
            return count;
        mpd_dash_template_info info;
        parts = dash_compile_template(source, count, media,
            p->work->parts, p->work->part_capacity, &info, timing);
        if (parts < 0) {
            if (parts != MPD_DASH_UNSUPPORTED_DECLARATION || !p->recipe || !p->recipe->sequence)
                return parts;
            // Save the resolved media source and parent runs. The sequence visitor
            // compiles the complete part template after the parent recipe is saved.
            parts = mpd_compile_dash_template_utf8(source, count, media,
                p->work->parts, p->work->part_capacity, &info);
            if (parts < 0)
                return parts;
            *timing = DASH_TEMPLATE_MULTIPLE_TIMING;
        }
        if (parts > p->work->part_capacity)
            return MPD_DASH_CAPACITY;
        *uses_time = (info.flags & DASH_TEMPLATE_USES_TIME) != 0;
        if (cache && count <= cached_template_bytes && p->base.length <= cached_template_bytes &&
            parts <= cached_template_parts) {
            cache->token = token;
            cache->base_length = p->base.length;
            cache->length = count;
            cache->part_count = parts;
            cache->scratch_size = p->size;
            cache->timing = *timing;
            cache->uses_time = *uses_time;
            if (p->base.length)
                __builtin_memcpy(cache->base, p->base.text, (size_t)p->base.length);
            __builtin_memcpy(cache->source, source, (size_t)count);
            if (parts)
                __builtin_memcpy(cache->parts, p->work->parts, (size_t)parts * sizeof(*p->work->parts));
        }
    }
    *request = (mpd_dash_render_request){
        .source = source, .representation = id.text, .parts = p->work->parts, .bandwidth = bandwidth,
        .source_length = count, .representation_length = id.length, .part_count = parts
    };
    return 0;
}

static inline int32_t render_url_at(plan *p, const mpd_dash_render_request *request,
    const dash_bound_template *bound, int64_t number, int64_t time, mpd_dash_location *location)
{
    int32_t offset = p->result.url_bytes;
    int32_t available = p->work->url_capacity - offset;
    uint8_t *destination = available > 0 ? p->work->urls + offset : NULL;
    // prepare_template validated the fixed request fields before the first URL.
    int32_t size = bound
        ? dash_render_bound_template(bound, number, time, destination, available)
        : dash_render_template(request, number, time, destination, available);
    if (size < 0)
        return size;
    if (size > available)
        return MPD_DASH_CAPACITY;
    p->result.url_bytes += size;
    if (location)
        *location = (mpd_dash_location){.offset = offset, .length = size};
    return 0;
}

static int32_t render_url(plan *p, const mpd_dash_render_request *request, mpd_dash_location *location)
{
    if (request->part_count == 0)
        return save_url(p, (slice){request->source, request->source_length}, location);
    return render_url_at(p, request, NULL, request->number, request->time, location);
}

[[gnu::noinline]] static int32_t render_index_template(plan *p, const mpd_xml_token *index, slice id,
    int64_t bandwidth, mpd_url_base *base, bool *base_ready)
{
    slice value;
    int32_t status = decode(p, index, buffer(p, 2), &value);
    if (status < 0 || value.length == 0)
        return status;

    // Test the decoded attribute before demanding parts or arena space for a singleton.
    mpd_dash_template_info info;
    int32_t timing;
    status = dash_compile_template(value.text, value.length, true, NULL, 0, &info, &timing);
    if (status < 0)
        return status;
    if (timing != DASH_TEMPLATE_NO_TIMING) {
        p->result.index.flags = MPD_DASH_LOCATION_PER_SEGMENT_INDEX;
        return 0;
    }

    mpd_dash_render_request request;
    bool uses_time;
    status = prepare_template(p, index, value, id, bandwidth, false, base, base_ready, &request, &timing, &uses_time);
    return status < 0 ? status : render_url(p, &request, &p->result.index);
}

static inline mpd_dash_timeline_run *timeline_source(const plan *p)
{
    return p->work->source_runs ? p->work->source_runs : p->work->runs;
}

static int32_t template_timeline_element(const plan *p, const mpd_dash_addressing *address)
{
    int32_t element = child_kind(p, address->element, MPD_DASH_SEGMENTTIMELINE);
    if (element == 0)
        element = child_kind(p, address->related, MPD_DASH_SEGMENTTIMELINE);
    return element;
}

static int32_t read_template_timeline(const plan *p, int32_t element, mpd_dash_timeline_run *source, int32_t capacity)
{
    int32_t required = 0;
    int32_t read = mpd_dash_read_timeline_rows_utf8(p->doc->source, p->doc->source_length,
        p->snapshot->tokens, p->snapshot->names, p->doc->token_count, element, source, capacity, &required);
    if (required > p->options->max_declarations)
        return MPD_DASH_ITEM_LIMIT;
    return read;
}

static bool uses_raw_timeline(const plan *p, dash_xml_view xml, mpd_dash_track track, int32_t timeline)
{
    mpd_dash_addressing address;
    return dash_select_track_addressing(xml, track, NULL, p->snapshot->live.reserved, &address) == 0 &&
        address.kind == MPD_DASH_ADDRESS_TEMPLATE && template_timeline_element(p, &address) == timeline;
}

[[gnu::noinline]] static int32_t periodic_timeline_seed(const plan *p, int32_t timeline, mpd_dash_track next,
    const mpd_dash_timeline_run *source, int32_t count)
{
    const int32_t following_ordinal = p->prepared->raw_timeline->following_ordinal;
    if (following_ordinal < 0 || following_ordinal >= p->doc->track_count)
        return 0;
    const mpd_dash_track following = p->snapshot->tracks[following_ordinal];
    if (following.adaptation != p->track.adaptation)
        return 0;

    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names,
        p->doc->source_length, p->doc->token_count};
    // Choose a candidate in a bounded prefix. Only an exact full-row match certifies it.
    const uint8_t *bytes = (const uint8_t *)source;
    for (int32_t seed = 1; seed <= cached_raw_timeline_rows / 2; ++seed) {
        const uint8_t *shifted = (const uint8_t *)(source + seed);
        const size_t prefix_bytes = (size_t)(cached_raw_timeline_rows - seed) * sizeof(*source);
        if (mpd_bytes_equal(bytes, shifted, prefix_bytes)) {
            const uint8_t *tail = (const uint8_t *)(source + count - seed);
            const uint8_t *previous = (const uint8_t *)(source + count - 2 * seed);
            if (!mpd_bytes_equal(previous, tail, (size_t)seed * sizeof(*source)) ||
                !uses_raw_timeline(p, xml, next, timeline) || !uses_raw_timeline(p, xml, following, timeline))
                return 0;

            const size_t total_bytes = (size_t)(count - seed) * sizeof(*source);
            return mpd_bytes_equal(bytes, shifted, total_bytes) ? seed : 0;
        }
    }
    return 0;
}

[[gnu::noinline]] static void replay_periodic_timeline(const prepared_raw_timeline *cache,
    mpd_dash_timeline_run *source, int32_t count)
{
    int32_t written = cache->seed_count;
    __builtin_memcpy(source, cache->rows, (size_t)written * sizeof(*source));
    while (written < count) {
        const int32_t left = count - written;
        const int32_t copied = written < left ? written : left;
        __builtin_memcpy(source + written, source, (size_t)copied * sizeof(*source));
        written += copied;
    }
}

static int32_t read_explicit_timeline(const plan *p, int32_t timeline)
{
    mpd_dash_timeline_run *source = p->work->source_runs;
    const int32_t capacity = p->work->run_capacity;
    prepared_raw_timeline *cache = p->prepared ? p->prepared->raw_timeline : NULL;
    if (cache && cache->timeline == timeline) {
        const int32_t count = cache->count;
        const int32_t copied = count < capacity ? count : capacity;
        // The raw prefix is written before the declaration or capacity error.
        if (copied > cache->seed_count)
            replay_periodic_timeline(cache, source, copied);
        else if (copied > 0)
            __builtin_memcpy(source, cache->rows, (size_t)copied * sizeof(*source));
        if (count > p->options->max_declarations)
            return MPD_DASH_ITEM_LIMIT;
        return count <= capacity ? count : MPD_DASH_CAPACITY;
    }

    const int32_t count = read_template_timeline(p, timeline, source, capacity);
    if (cache && count > 0 && cache->next_ordinal >= 0 && cache->next_ordinal < p->doc->track_count) {
        const mpd_dash_track next = p->snapshot->tracks[cache->next_ordinal];
        if (next.adaptation != p->track.adaptation)
            return count;
        int32_t seed = count;
        if (count > cached_raw_timeline_rows) {
            if (count < minimum_periodic_timeline_rows)
                return count;
            seed = periodic_timeline_seed(p, timeline, next, source, count);
            if (seed == 0)
                return count;
        }

        // Dense planning can overwrite even the same source array later.
        __builtin_memcpy(cache->rows, source, (size_t)seed * sizeof(*source));
        cache->timeline = timeline;
        cache->count = count;
        cache->seed_count = seed;
    }
    return count;
}

static int32_t template_timing_error(const plan *p, int32_t streamed_timeline, int32_t error, bool raw_capacity)
{
    if (streamed_timeline > 0) {
        // Timeline input errors preceded period and number errors in the array path.
        int32_t read = read_template_timeline(p, streamed_timeline, raw_capacity ? p->work->runs : NULL,
            raw_capacity ? p->work->run_capacity : 0);
        if (read < 0 && (read != MPD_DASH_CAPACITY || raw_capacity))
            return read;
    }
    return error;
}

typedef struct {
    int64_t start, skip, first_number, time, duration;
    int32_t count, run_count;
} template_window;

typedef struct {
    _BitInt(128) first;
    int64_t duration;
    int32_t end;
} template_span;

static inline bool next_template_span(const plan *p, const template_window *window, int32_t *source,
    int32_t written, int64_t skip, template_span *span)
{
    int64_t time = window->time, duration = window->duration;
    int32_t end = window->count;
    if (window->run_count > 0) {
        while (*source < window->run_count && skip >= p->work->runs[*source].count)
            skip -= p->work->runs[(*source)++].count;
        if (*source == window->run_count)
            return false;

        const mpd_dash_timeline_run *run = p->work->runs + (*source)++;
        time = run->time;
        duration = run->duration;
        int64_t available = run->count - skip;
        if (available < end - written)
            end = written + (int32_t)available;
    }

    *span = (template_span){(_BitInt(128))skip * duration + time, duration, end};
    return true;
}

static int32_t save_recipe(plan *p, mpd_dash_render_request *request, int64_t last_number,
    int64_t min_time, int64_t max_time, bool timeline)
{
    const template_recipe *recipe = p->recipe;
    mpd_dash_recipe_plan *result = recipe->result;
    if (request->part_count > recipe->work->part_capacity)
        return MPD_DASH_CAPACITY;

    // Number is nonnegative and increases. For the time token the largest
    // decimal width occurs at one of the extrema of the selected runs.
    request->number = last_number;
    request->time = min_time;
    int32_t minimum = mpd_render_dash_template_utf8(request, NULL, 0);
    int32_t maximum = minimum;
    if (max_time != min_time) {
        request->time = max_time;
        maximum = mpd_render_dash_template_utf8(request, NULL, 0);
    }
    if (minimum < 0 || maximum < 0)
        return MPD_DASH_COMPACT_UNSUPPORTED;

    mpd_dash_location source, representation;
    int32_t status = save_url(p, (slice){request->source, request->source_length}, &source);
    if (status >= 0)
        status = save_url(p, (slice){request->representation, request->representation_length}, &representation);
    if (status < 0)
        return status;
    if (recipe->work->parts != request->parts)
        __builtin_memcpy(recipe->work->parts, request->parts, (size_t)request->part_count * sizeof(*request->parts));

    result->source_offset = source.offset;
    result->source_length = source.length;
    result->representation_offset = representation.offset;
    result->representation_length = representation.length;
    result->part_count = request->part_count;
    result->bandwidth = request->bandwidth;
    result->max_url_bytes = minimum > maximum ? minimum : maximum;
    result->flags = timeline ? MPD_DASH_RECIPE_TIMELINE : 0;
    return 0;
}

typedef struct {
    int64_t first_time;
    uint16_t durations[dash_cycle_max_period];
    int32_t period, reserved;
} dash_recipe_cycle;

static_assert(sizeof(dash_recipe_cycle) == 24, "DASH recipe timing cycle");

static int64_t recipe_cycle_ticks(const dash_recipe_cycle *cycle, int32_t position)
{
    const int32_t remainder = position % cycle->period;
    int32_t prefix = 0, span = 0;
    for (int32_t i = 0; i < cycle->period; ++i) {
        const int32_t duration = cycle->durations[i];
        span += duration;
        if (i < remainder)
            prefix += duration;
    }
    return (int64_t)(position / cycle->period) * span + prefix;
}

[[gnu::noinline]] static int32_t write_cycle_recipe(plan *p, const dash_duration_cycle *source, int32_t start,
    int32_t count, int64_t first_number, mpd_dash_render_request *request, bool variable, mpd_dash_location constant,
    bool uses_time)
{
    mpd_dash_recipe_plan *recipe = p->recipe->result;
    mpd_dash_compact_plan *timing = p->compact_result;
    int64_t last_number;
    if (ckd_add(&timing->first_number, first_number, start) ||
        ckd_add(&last_number, timing->first_number, count - 1))
        return MPD_DASH_ITEM_LIMIT;

    dash_recipe_cycle original = {.period = source->period};
    uint64_t packed = source->durations;
    for (int32_t i = 0; i < source->period; ++i) {
        original.durations[i] = (uint16_t)(packed & ((1u << dash_cycle_digit_bits) - 1u));
        packed >>= dash_cycle_digit_bits;
    }
    dash_recipe_cycle cycle = {.first_time = recipe_cycle_ticks(&original, start), .period = source->period};
    int32_t phase = start % source->period;
    for (int32_t i = 0; i < source->period; ++i) {
        cycle.durations[i] = original.durations[phase];
        if (++phase == source->period)
            phase = 0;
    }
    timing->constant_url = constant;
    if (variable) {
        const int64_t last_time = uses_time ? recipe_cycle_ticks(&original, start + count - 1) : 0;
        const int32_t status = save_recipe(p, request, last_number, 0, last_time, true);
        if (status < 0)
            return status;
    } else {
        recipe->max_url_bytes = constant.length;
    }
    const int32_t status = save_url(p, (slice){(const uint8_t *)&cycle, sizeof cycle}, &(mpd_dash_location){0});
    if (status < 0)
        return status;
    recipe->flags |= MPD_DASH_RECIPE_DURATION_CYCLE;
    p->result.segment_count = count;
    return 0;
}

static inline bool retain_template_run(const mpd_dash_compact_workspace *work, const template_recipe *recipe,
    int32_t index, mpd_dash_compact_run run, bool final, bool *matching)
{
    if (*matching && index < recipe->previous_run_count && (!final || index + 1 == recipe->previous_run_count)) {
        const mpd_dash_compact_run *expected = recipe->previous_runs + index;
        if (run.time == expected->time && run.duration == expected->duration && run.end == expected->end)
            return true;
    }

    if (index >= work->run_capacity)
        return false;
    if (*matching) {
        // The prefix already matched and no output space was used for it.
        if (index > 0)
            __builtin_memcpy(work->runs, recipe->previous_runs, (size_t)index * sizeof(*work->runs));
        *matching = false;
    }
    work->runs[index] = run;
    return true;
}

static int32_t render_compact_fixed_number_span(const plan *p, const dash_bound_template *bound,
    int32_t first, int32_t end, int64_t number)
{
    if (!bound || bound->kind != DASH_TEMPLATE_NUMBER || bound->width <= 0 || end - first < 2)
        return 0;

    const mpd_dash_plan_workspace *workspace = p->work;
    const mpd_dash_compact_workspace *compact = p->compact;
    const int32_t offset = p->result.url_bytes;
    const int32_t available = workspace->url_capacity - offset;
    if (available <= 0)
        return 0;

    uint8_t *destination = workspace->urls + offset;
    int32_t *ends = compact->url_ends + first;
    const size_t end_bytes = (size_t)(end - first) * sizeof(*ends);
    // Only hoist the arena and end-array fields when writes cannot change either workspace.
    if (buffers_overlap(destination, (size_t)available, workspace, sizeof(*workspace)) ||
        buffers_overlap(destination, (size_t)available, compact, sizeof(*compact)) ||
        buffers_overlap(ends, end_bytes, workspace, sizeof(*workspace)) ||
        buffers_overlap(ends, end_bytes, compact, sizeof(*compact)))
        return 0;

    return dash_render_fixed_number_span(bound, number, end - first, destination, offset, available, ends);
}

static inline bool disjoint_time_output(const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_workspace *compact, const uint8_t *urls, size_t available, const void *rows, size_t row_bytes)
{
    // Keep the old write/reload order for overlapping caller storage.
    return !buffers_overlap(urls, available, workspace, sizeof(*workspace)) &&
        !buffers_overlap(rows, row_bytes, workspace, sizeof(*workspace)) &&
        !buffers_overlap(rows, row_bytes, urls, available) &&
        (!compact || (!buffers_overlap(urls, available, compact, sizeof(*compact)) &&
                      !buffers_overlap(rows, row_bytes, compact, sizeof(*compact))));
}

static inline bool can_scale_time_digits(int64_t time, int64_t duration)
{
    return time >= 0 && duration > 0 && ((time | duration) & 3) == 0 && time % 100 == 0 && duration % 100 == 0;
}

[[gnu::noinline]] static int32_t render_compact_bound_time_span(plan *p, const dash_bound_template *bound,
    int32_t first, int32_t end, int64_t time, int64_t duration)
{
    const mpd_dash_plan_workspace *workspace = p->work;
    const mpd_dash_compact_workspace *compact = p->compact;
    const int32_t start = p->result.url_bytes;
    const int32_t available = workspace->url_capacity - start;
    if (available <= 0)
        return MPD_DASH_CAPACITY;

    uint8_t *urls = workspace->urls + start;
    int32_t *ends = compact->url_ends + first;
    if (disjoint_time_output(workspace, compact, urls, (size_t)available, ends, (size_t)(end - first) * sizeof(*ends))) {
        const int32_t bytes = can_scale_time_digits(time, duration) ?
            dash_render_compact_scaled_time_span(bound, time, duration, end - first, urls, start, available, ends) :
            dash_render_compact_time_span(bound, time, duration, end - first, urls, start, available, ends);
        if (bytes < 0)
            return bytes;
        p->result.url_bytes = start + bytes;
        return 0;
    }

    for (int32_t i = first;;) {
        const int32_t offset = p->result.url_bytes;
        const int32_t remaining = workspace->url_capacity - offset;
        // A successfully bound Time template always emits at least one digit.
        if (remaining <= 0)
            return MPD_DASH_CAPACITY;
        const int32_t length = dash_render_bound_template(bound, 0, time, workspace->urls + offset, remaining);
        if (length < 0)
            return length;

        p->result.url_bytes = offset + length;
        compact->url_ends[i] = p->result.url_bytes;
        if (++i == end)
            return 0;
        time += duration;
    }
}

static int32_t write_compact_template(plan *p, const template_window *window, mpd_dash_render_request *request,
    bool variable, mpd_dash_location constant, bool uses_time, const dash_bound_template *bound)
{
    const mpd_dash_compact_workspace *work = p->compact;
    mpd_dash_compact_plan *result = p->compact_result;
    if (variable && !p->recipe && window->count > work->url_end_capacity)
        return MPD_DASH_CAPACITY;

    int64_t last_number;
    if (ckd_add(&result->first_number, window->first_number, window->start) ||
        ckd_add(&last_number, result->first_number, window->count - 1))
        return MPD_DASH_ITEM_LIMIT;
    result->constant_url = constant;
    result->media_url_start = p->result.url_bytes;
    result->flags = variable ? MPD_DASH_COMPACT_VARIABLE_URLS : 0;

    int64_t min_time = 0, max_time = 0;
    int64_t skip = window->skip;
    int32_t written = 0, source = 0;
    int64_t previous_last = 0;
    mpd_dash_compact_run run = {0};
    bool matching = p->recipe && p->recipe->previous_run_count > 0;
    while (written < window->count) {
        template_span span;
        if (!next_template_span(p, window, &source, written, skip, &span))
            return MPD_DASH_INVALID;

        const int32_t end = span.end;
        const _BitInt(128) first = span.first;
        const _BitInt(128) last = first + (_BitInt(128))(end - written - 1) * span.duration;
        const int64_t first_time = (int64_t)first, last_time = (int64_t)last;
        // Planned timeline strides are nonnegative, so only the last segment's end has to fit.
        if (first != first_time || last != last_time ||
            (window->run_count > 0 && last_time > INT64_MAX - span.duration))
            return MPD_DASH_ITEM_LIMIT;

        // Direct compact and recipe planning may share scratch. Output stores
        // replace only slots already consumed by the forward input cursor.
        const int32_t runs = result->run_count;
        int64_t next_time;
        if (runs > 0 && run.duration == span.duration &&
            !ckd_add(&next_time, previous_last, span.duration) && next_time == (int64_t)first) {
            run.end = end;
        } else {
            if (runs > 0 && !retain_template_run(work, p->recipe, runs - 1, run, false, &matching))
                return MPD_DASH_CAPACITY;
            if (!matching && runs >= work->run_capacity)
                return MPD_DASH_CAPACITY;
            run = (mpd_dash_compact_run){(int64_t)first, span.duration, end};
            result->run_count = runs + 1;
        }
        previous_last = (int64_t)last;

        if (variable && p->recipe) {
            if (uses_time) {
                // The timeline planner clamps negative durations to zero.
                const int64_t low = (int64_t)first, high = (int64_t)last;
                if (low < min_time)
                    min_time = low;
                if (high > max_time)
                    max_time = high;
            }
        } else if (variable) {
            const int32_t bytes = render_compact_fixed_number_span(p, bound, written, end,
                result->first_number + written);
            if (bytes > 0) {
                p->result.url_bytes += bytes;
            } else if (bound && bound->kind == DASH_TEMPLATE_TIME && end - written >= minimum_bound_segments) {
                const int32_t status = render_compact_bound_time_span(p, bound, written, end, (int64_t)first, span.duration);
                if (status < 0)
                    return status;
            } else {
                int64_t time = (int64_t)first;
                for (int32_t i = written; i < end; ++i) {
                    int32_t status = render_url_at(p, request, bound, result->first_number + i, time, NULL);
                    if (status < 0)
                        return status;
                    work->url_ends[i] = p->result.url_bytes;
                    if (i + 1 < end)
                        time += span.duration;
                }
            }
        }

        written = end;
        skip = 0;
    }

    if (!retain_template_run(work, p->recipe, result->run_count - 1, run, true, &matching))
        return MPD_DASH_CAPACITY;
    if (p->recipe) {
        if (variable) {
            int32_t status = save_recipe(p, request, last_number, min_time, max_time, window->run_count > 0);
            if (status < 0)
                return status;
        } else {
            p->recipe->result->max_url_bytes = result->constant_url.length;
        }
        *p->recipe->reused_runs = matching;
    }

    p->result.segment_count = window->count;
    return 0;
}

static int32_t write_expanded_number_span(const plan *p, const dash_bound_template *bound, int32_t first,
    int32_t end, int64_t number, int64_t time, int64_t duration)
{
    if (!bound || bound->kind != DASH_TEMPLATE_NUMBER || bound->width <= 0 || end - first < 2)
        return 0;

    const mpd_dash_plan_workspace *work = p->work;
    int32_t offset = p->result.url_bytes;
    const int32_t available = work->url_capacity - offset;
    if (available <= 0)
        return 0;

    uint8_t digits[DASH_TEMPLATE_MAX_WIDTH];
    const int32_t count = end - first;
    const int32_t stride = dash_prepare_expanded_number_span(bound, number, count, available, digits);
    if (!stride)
        return 0;

    const int32_t bytes = count * stride;
    uint8_t *destination = work->urls + offset;
    mpd_dash_plan_segment *segments = work->segments + first;
    // Hoist workspace fields only when URL and segment stores cannot change them.
    if (buffers_overlap(destination, (size_t)bytes, work, sizeof(*work)) ||
        buffers_overlap(segments, (size_t)count * sizeof(*segments), work, sizeof(*work)))
        return 0;

    for (int32_t i = 0;;) {
        dash_write_expanded_number_url(bound, digits, destination);
        mpd_dash_plan_segment *segment = segments + i;
        segment->resource = (mpd_dash_location){.offset = offset, .length = stride};
        segment->number = number;
        segment->time = time;
        segment->duration = duration;
        if (++i == count)
            return bytes;

        // The next number fits, so the carry always stops within the local digits.
        uint8_t *digit = digits + bound->width - 1;
        while (*digit == '9') {
            *digit = '0';
            --digit;
        }
        ++*digit;
        ++number;
        time += duration;
        offset += stride;
        destination += stride;
    }
}

static int32_t write_expanded_time_span(const plan *p, const dash_bound_template *bound, int32_t first,
    int32_t end, int64_t number, int64_t time, int64_t duration)
{
    if (!bound || bound->kind != DASH_TEMPLATE_TIME || end - first < minimum_bound_segments)
        return 0;

    const mpd_dash_plan_workspace *work = p->work;
    const int32_t offset = p->result.url_bytes;
    const int32_t available = work->url_capacity - offset;
    if (available <= 0)
        return MPD_DASH_CAPACITY;

    uint8_t *urls = work->urls + offset;
    mpd_dash_plan_segment *segments = work->segments + first;
    if (!disjoint_time_output(work, NULL, urls, (size_t)available, segments, (size_t)(end - first) * sizeof(*segments)))
        return 0;

    return can_scale_time_digits(time, duration) ?
        dash_render_expanded_scaled_time_span(bound, number, time, duration, end - first, urls, offset, available, segments) :
        dash_render_expanded_time_span(bound, number, time, duration, end - first, urls, offset, available, segments);
}

static int32_t write_expanded_template(plan *p, const template_window *window, const mpd_dash_render_request *request,
    bool variable, mpd_dash_location constant, const dash_bound_template *bound)
{
    int32_t written = 0, source = 0;
    int64_t skip = window->skip;
    while (written < window->count) {
        template_span span;
        if (!next_template_span(p, window, &source, written, skip, &span))
            return MPD_DASH_INVALID;
        const int64_t last_start_limit = window->run_count > 0 ? INT64_MAX - span.duration : INT64_MAX;
        if (span.first < INT64_MIN || span.first > last_start_limit)
            return MPD_DASH_ITEM_LIMIT;

        int64_t number;
        if (ckd_add(&number, window->first_number, window->start + written))
            return MPD_DASH_ITEM_LIMIT;
        int64_t time = (int64_t)span.first;
        int32_t steps = span.end - written - 1;
        if (number > INT64_MAX - steps)
            steps = (int32_t)(INT64_MAX - number);
        if (steps > 0) {
            const _BitInt(128) last_time = span.first + (_BitInt(128))steps * span.duration;
            if (last_time < INT64_MIN || last_time > last_start_limit) {
                // A failed endpoint proves a nonzero stride and a quotient below steps.
                const uint64_t distance = span.duration > 0
                    ? (uint64_t)last_start_limit - (uint64_t)time
                    : (uint64_t)time - (uint64_t)INT64_MIN;
                const uint64_t stride = span.duration > 0
                    ? (uint64_t)span.duration
                    : UINT64_C(0) - (uint64_t)span.duration;
                steps = (int32_t)(distance / stride);
            }
        }
        // Emit the representable prefix first. A URL capacity failure there must
        // still win over a later number or time overflow.
        const int32_t end = written + steps + 1;
        int32_t bytes = write_expanded_number_span(p, bound, written, end, number, time, span.duration);
        if (bytes == 0)
            bytes = write_expanded_time_span(p, bound, written, end, number, time, span.duration);
        if (bytes < 0)
            return bytes;
        if (bytes > 0) {
            p->result.url_bytes += bytes;
            if (end < span.end)
                return MPD_DASH_ITEM_LIMIT;
            written = span.end;
            skip = 0;
            continue;
        }
        for (int32_t i = written;; ++i) {
            mpd_dash_plan_segment *segment;
            if (variable) {
                const int32_t offset = p->result.url_bytes;
                int32_t status = render_url_at(p, request, bound, number, time, NULL);
                if (status < 0)
                    return status;
                segment = p->work->segments + i;
                segment->resource = (mpd_dash_location){.offset = offset, .length = p->result.url_bytes - offset};
            } else {
                segment = p->work->segments + i;
                segment->resource = constant;
            }
            segment->number = number;
            segment->time = time;
            segment->duration = span.duration;
            if (i + 1 == end)
                break;
            ++number;
            time += span.duration;
        }
        if (end < span.end)
            return MPD_DASH_ITEM_LIMIT;
        written = span.end;
        skip = 0;
    }
    p->result.segment_count = window->count;
    return 0;
}

static bool scratch_overlaps(const plan *p, const void *other, size_t length)
{
    return buffers_overlap(buffer(p, 2), (size_t)p->size, other, length);
}

static bool can_bind_template(const plan *p, const mpd_dash_render_request *request, const template_window *window)
{
    // This span held the decoded media attribute. Compiled parts reference
    // span 3 and the representation references span 4 for the rest of the plan.
    if (scratch_overlaps(p, p->work->urls, (size_t)p->work->url_capacity) ||
        scratch_overlaps(p, request->parts, (size_t)request->part_count * sizeof(*request->parts)) ||
        scratch_overlaps(p, p->work->runs, (size_t)window->run_count * sizeof(*p->work->runs)))
        return false;
    if (!p->compact)
        return !scratch_overlaps(p, p->work->segments, (size_t)window->count * sizeof(*p->work->segments));
    return !scratch_overlaps(p, p->compact->runs, (size_t)p->compact->run_capacity * sizeof(*p->compact->runs)) &&
        !scratch_overlaps(p, p->compact->url_ends, (size_t)window->count * sizeof(*p->compact->url_ends));
}

static bool matching_timeline(const prepared_timeline_key *a, const prepared_timeline_key *b)
{
    return a->timeline == b->timeline && a->period == b->period && a->period_bound == b->period_bound &&
        a->first == b->first && a->last == b->last && a->budget == b->budget &&
        a->max_references == b->max_references && a->max_declarations == b->max_declarations &&
        a->clocked == b->clocked;
}

static bool matching_timeline_timing(const mpd_dash_live_timing *t, const mpd_dash_live_timing *u)
{
    return t->now_utc_ticks == u->now_utc_ticks &&
        t->period_start_ticks == u->period_start_ticks && t->timescale == u->timescale &&
        t->presentation_time_offset == u->presentation_time_offset &&
        t->numbered_start_time == u->numbered_start_time && t->numbered_duration == u->numbered_duration &&
        t->numbered_count == u->numbered_count && t->availability_time_offset_ticks == u->availability_time_offset_ticks &&
        t->flags == u->flags;
}

static bool sparse_timeline(const plan *p, bool projected)
{
    const uint32_t flags = p->snapshot->live.reserved;
    return (flags & (sparse_snapshot_tag | timeline_snapshot_tag | buffered_sparse_tag)) != 0 ||
        (projected && p->options->last != 0);
}

static int32_t plan_timeline_window(const plan *p, dash_xml_view xml, int32_t timeline, int64_t bound, int32_t budget,
    bool clocked, const mpd_dash_live_timing *timing, dash_timeline_window *window, mpd_dash_live_range *available)
{
    prepared_timeline *cache = p->prepared;
    if (cache) {
        const prepared_timeline_key key = {
            .period_bound = bound, .timeline = timeline, .period = p->track.period,
            .first = p->first, .last = p->last, .budget = budget, .max_references = p->options->max_references,
            .max_declarations = p->options->max_declarations, .clocked = clocked
        };
        if (matching_timeline(&cache->key, &key) && (!clocked || matching_timeline_timing(&cache->timing, timing))) {
            *window = cache->window;
            *available = cache->available;
            return 0;
        }
        cache->key = key;
        if (clocked)
            cache->timing = *timing;
    }

    *available = (mpd_dash_live_range){0};
    dash_timeline_index *index = cache ? &cache->timeline_index : NULL;
    const uint32_t flags = p->snapshot->live.reserved;
    const bool projected = (flags & dash_stream_snapshot_tag) != 0;
    // A small projection may contain many certified repeat rows. Skip copies
    // after an explicit window fills without changing complete-window routing.
    const bool certified_sparse = sparse_timeline(p, projected);
    int32_t status = clocked
        ? mpd_plan_dash_live_timeline_window(xml, timeline, bound, p->first - 1, budget,
            p->options->max_declarations, p->work->runs, p->work->run_capacity,
            &p->snapshot->live, timing, certified_sparse, window, available, index)
        : mpd_plan_dash_timeline_window(xml, timeline, bound, p->first - 1, budget,
            p->options->max_declarations, p->work->runs, p->work->run_capacity, window, certified_sparse, index,
            projected);
    if (cache && status == 0) {
        cache->window = *window;
        cache->available = *available;
    }
    return status;
}

static int32_t prepare_media_template(plan *p, const mpd_xml_token *media, slice id, int64_t bandwidth,
    mpd_url_base *base, bool *base_ready, mpd_dash_render_request *request, int32_t *timing_part, bool *uses_time)
{
    slice value;
    int32_t status = decode(p, media, buffer(p, 2), &value);
    return status < 0 ? status : prepare_template(p, media, value, id, bandwidth, true, base,
        base_ready, request, timing_part, uses_time);
}

typedef struct {
    plan *owner;
    const mpd_xml_token *media;
    slice id;
    int64_t first_number, bandwidth;
    mpd_url_base *base;
    mpd_dash_render_request request;
    dash_bound_template bound;
    mpd_dash_location constant;
    bool base_ready, prepared, variable, bound_ready;
} timeline_template_visit;

static int32_t visit_template_run(void *data, const mpd_dash_timeline_run *run, int32_t position, int32_t leading)
{
    timeline_template_visit *visit = data;
    plan *p = visit->owner;
    template_track_visit *output = p->template_visit;
    if (!visit->prepared) {
        int32_t timing_part;
        bool uses_time;
        int32_t status = prepare_media_template(p, visit->media, visit->id, visit->bandwidth, visit->base,
            &visit->base_ready, &visit->request, &timing_part, &uses_time);
        if (status < 0)
            return status;
        visit->variable = timing_part != DASH_TEMPLATE_NO_TIMING;
        if (!visit->variable) {
            status = render_url(p, &visit->request, &visit->constant);
            if (status < 0)
                return status;
            p->result.media = visit->constant;
        } else if (timing_part >= 0) {
            visit->bound_ready = dash_bind_compiled_template(&visit->request, timing_part,
                buffer(p, 2), p->size, &visit->bound);
        }
        visit->prepared = true;
    }

    const int64_t limit = INT64_MAX - run->duration;
    int64_t time = run->time;
    if (leading) {
        const _BitInt(128) first = time + (_BitInt(128))leading * run->duration;
        if (first > limit)
            return output->emitted == p->options->max_references ? 0 : MPD_DASH_ITEM_LIMIT;
        time = (int64_t)first;
    }
    // Position is one-based and first_number is nonnegative. The signed
    // bounds below also guarantee each next time and unsigned number fit.
    uint64_t number = (uint64_t)visit->first_number + (uint32_t)(position - 1);
    for (int32_t i = leading; i < run->count; ++i, time += run->duration, ++number) {
        if (output->emitted == p->options->max_references)
            return 0;
        if (time > limit || number > INT64_MAX)
            return MPD_DASH_ITEM_LIMIT;
        const uint8_t *url = visit->constant.length ? p->work->urls + visit->constant.offset : NULL;
        int32_t length = visit->constant.length;
        if (visit->variable) {
            length = visit->bound_ready
                ? dash_render_bound_template(&visit->bound, (int64_t)number, time, output->url, output->capacity)
                : dash_render_template(&visit->request, (int64_t)number, time, output->url, output->capacity);
            if (length < 0)
                return length;
            if (length > output->capacity)
                return MPD_DASH_CAPACITY;
            url = output->url;
        }
        const mpd_dash_plan_segment segment = {.resource.length = length, .number = (int64_t)number,
            .time = time, .duration = run->duration};
        if (!output->callback(output->context, output->emitted++, &segment, url, length))
            return 0;
    }
    return 1;
}

static int32_t visit_template_timeline(plan *p, dash_xml_view xml, int32_t timeline, int64_t bound, int32_t budget,
    const mpd_dash_live_timing *timing, bool apply_clock, bool live_timeline, timeline_template_visit *visit)
{
    const mpd_dash_live_metadata *metadata = &p->snapshot->live;
    mpd_dash_live_range live;
    if (apply_clock && !live_timeline) {
        const int32_t status = mpd_dash_live_window(metadata, timing, NULL, 0, &live);
        if (status < 0)
            return status;
    }
    const bool projected = (metadata->reserved & dash_stream_snapshot_tag) != 0;
    const mpd_dash_stream_snapshot *source_snapshot = p->template_visit->source_snapshot;
    dash_source_timing_reader reader, *source = NULL;
    if (source_snapshot) {
        const int32_t offset = xml.tokens[timeline].offset;
        for (int32_t i = 0; i < source_snapshot->run_count; ++i) {
            const mpd_dash_stream_list_run *span = source_snapshot->runs + i;
            if (span->xml_offset != offset || span->long_prefixes != dash_source_timeline_span)
                continue;
            const mpd_dash_stream_workspace *stream = p->template_visit->stream;
            reader = (dash_source_timing_reader){.source = &source_snapshot->source, .input = stream->input,
                .capacity = stream->input_capacity, .end = span->source_last, .rows = span->rows,
                .cursor.position = span->source_first};
            source = &reader;
            break;
        }
    }
    dash_timeline_window selection;
    const int32_t status = dash_visit_timeline_runs(xml, timeline, bound, p->first - 1, budget,
        p->options->max_declarations, &selection, sparse_timeline(p, projected), projected,
        live_timeline ? metadata : NULL, timing, &live, source, visit_template_run, visit);
    if (status < 0)
        return status;
    if (selection.declarations == 0)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    int64_t first = p->first, last = selection.segments;
    if (live_timeline) {
        if (first < live.first)
            first = live.first;
        if (last > live.last)
            last = live.last;
    }
    const int64_t count = last < first ? 0 : last - first + 1;
    if (count > p->options->max_references)
        return MPD_DASH_ITEM_LIMIT;
    p->result.segment_count = (int32_t)count;
    return 0;
}

static int32_t template_plan(plan *p, const mpd_dash_addressing *address)
{
    const bool clocked = p->options->now_utc_ticks > 0;
    const bool visit = p->template_visit != NULL;
    prepared_template_scope *cache = p->prepared ? &p->prepared->template_scope : NULL;
    const prepared_template_scope *matched =
        cache && cache->element == address->element && cache->related == address->related &&
        cache->scratch_capacity == p->size && cache->clocked == clocked ? cache : NULL;
    template_attributes attributes = matched ? matched->attributes : read_template_attributes(p, address);
    const mpd_xml_token *media = attributes.media;
    int32_t inherited = matched ? matched->inherited : 0;
    if (!media || media->length == 0) {
        if (!media) {
            inherited = inherit_period_template(p, address, &attributes);
            if (inherited < 0)
                return inherited;
            media = attributes.media;
        }
        if (!media || media->length == 0) {
            if (visit)
                return MPD_DASH_COMPACT_UNSUPPORTED;
            p->result.kind = MPD_DASH_ADDRESS_SINGLE;
            p->result.media = p->result.base_url;
            return 0;
        }
    }

    int64_t scale, offset, first_number, duration, bandwidth;
    int32_t status = 0;
    if (matched) {
        scale = matched->scale;
        offset = matched->offset;
        first_number = matched->first_number;
        duration = matched->duration;
    } else {
        status = attr_integer(p, attributes.timescale, 1, &scale);
        if (status >= 0)
            status = attr_integer(p, attributes.presentation_time_offset, 0, &offset);
        if (status >= 0)
            status = attr_integer(p, attributes.start_number, 1, &first_number);
        if (status >= 0)
            status = attr_duration(p, attributes.duration, &duration);
        if (status < 0)
            return status;
        scale = scale > 0 ? scale : 1;
        first_number = first_number >= 0 ? first_number : 1;
    }

    status = attr_integer(p, attribute(p, p->track.representation, "bandwidth", 9), 0, &bandwidth);
    if (status < 0)
        return status;
    p->result.timescale = scale;
    p->result.presentation_time_offset = offset;

    int32_t timeline = matched ? matched->timeline : template_timeline_element(p, address);
    if (!matched && timeline == 0 && inherited)
        timeline = child_kind(p, inherited, MPD_DASH_SEGMENTTIMELINE);
    if (timeline < 0)
        return timeline;
    if (cache && !matched) {
        *cache = (prepared_template_scope){
            .attributes = attributes, .scale = scale, .offset = offset, .first_number = first_number,
            .duration = duration, .element = address->element, .related = address->related, .inherited = inherited,
            .timeline = timeline,
            .scratch_capacity = p->size, .clocked = clocked
        };
    }
    const mpd_dash_live_metadata *metadata = &p->snapshot->live;
    const uint32_t live_flags = MPD_DASH_LIVE_DYNAMIC | MPD_DASH_LIVE_AVAILABILITY_START;
    const bool clocked_live = clocked && (metadata->flags & live_flags) == live_flags;
    const bool stream = timeline > 0 && !p->work->source_runs;
    if (visit && !stream)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    const bool raw_capacity = stream && clocked && !clocked_live && !visit;
    int32_t run_count = 0;
    if (timeline > 0 && !stream) {
        run_count = read_explicit_timeline(p, timeline);
        if (run_count < 0)
            return run_count;
    }
    int64_t period_ticks = 0;
    int32_t needed = 0;
    dash_period_start inferred_start = {.status = DASH_PERIOD_START_UNREAD};
    const dash_xml_view xml = {p->doc->source, p->snapshot->tokens, p->snapshot->names, p->doc->source_length, p->doc->token_count};
    status = p->prepared
        ? dash_resolve_period_timing_cached(xml, p->doc->root, p->track.period, buffer(p, 2), p->size,
            &needed, &period_ticks, clocked ? &inferred_start : NULL, &p->prepared->duration_scan)
        : dash_resolve_period_timing(xml, p->doc->root, p->track.period, buffer(p, 2), p->size,
            &needed, &period_ticks, clocked ? &inferred_start : NULL);
    if (status < 0)
        return template_timing_error(p, stream ? timeline : 0, status, raw_capacity);
    bool bounded_period = status > 0;

    int64_t number_limit = address->last_segment_number;
    if (address->last_segment_element) {
        status = attr_integer(p, attribute(p, address->last_segment_element, "value", 5), 0, &number_limit);
        if (status < 0)
            return template_timing_error(p, stream ? timeline : 0, status, raw_capacity);
    }
    int64_t declared = 0;
    if (number_limit > 0 && first_number <= number_limit && ckd_add(&declared, number_limit - first_number, 1))
        declared = INT64_MAX;
    // A nonempty declaration list supplies the count, even if its window selects zero segments.
    int64_t total = number_limit > 0 ? declared : -1;
    int32_t timeline_budget = p->last;
    int64_t live_first = p->first, live_last = timeline_budget;
    int64_t bounded_budget = (int64_t)p->first + p->options->max_references;
    if (!clocked && bounded_budget < timeline_budget)
        timeline_budget = (int32_t)bounded_budget;
    if (declared > 0 && declared < timeline_budget)
        timeline_budget = (int32_t)declared;

    int64_t period_start = inferred_start.ticks;
    bool apply_clock = false;
    if (clocked) {
        const mpd_xml_token *ato = attributes.availability_time_offset;
        if (ato && (status = add_offset(p, ato)) < 0)
            return template_timing_error(p, stream ? timeline : 0, status, raw_capacity);

        // Evaluate the saved status at the same point as the standalone start reader.
        status = inferred_start.status;
        if (status == DASH_PERIOD_START_UNREAD)
            status = p->prepared
                ? dash_read_period_start_cached(p->doc, p->snapshot->tokens, p->snapshot->names, p->track.period,
                    &period_start, &p->prepared->start_scan)
                : mpd_dash_read_period_start_utf8(p->doc, p->snapshot->tokens, p->snapshot->names, p->track.period,
                    &period_start);
        if (status < 0)
            return template_timing_error(p, stream ? timeline : 0, status, raw_capacity);
        apply_clock = status > 0;
    }

    int64_t period_bound = INT64_MIN;
    if (stream || run_count > 0) {
        if (bounded_period) {
            period_bound = period_last_start(period_ticks, scale, offset);
        } else if (apply_clock && clocked_live) {
            _BitInt(128) horizon = (_BitInt(128))p->options->now_utc_ticks - metadata->availability_start_utc_ticks - period_start;
            int64_t available_offset = p->explicit_offset ? p->availability_offset :
                (metadata->flags & MPD_DASH_LIVE_OFFSET) ? metadata->availability_time_offset_ticks : 0;
            if (available_offset != INT64_MIN && available_offset != INT64_MAX)
                horizon += available_offset;
            if (horizon >= 0)
                period_bound = period_last_start(horizon > INT64_MAX ? INT64_MAX : (int64_t)horizon, scale, offset);
        }
    }

    mpd_dash_live_timing timing = {
        .now_utc_ticks = p->options->now_utc_ticks, .period_start_ticks = period_start, .timescale = scale,
        .presentation_time_offset = offset, .numbered_start_time = offset, .numbered_duration = duration,
        .availability_time_offset_ticks = p->availability_offset,
        .flags = p->explicit_offset ? MPD_DASH_LIVE_EFFECTIVE_OFFSET : 0
    };
    const bool live_timeline = stream && apply_clock && clocked_live;
    int32_t leading_skip = 0;
    dash_duration_cycle cycle = {0};
    int64_t count = 0;
    if (!visit) {
        mpd_dash_live_range live;
        bool filtered = false;
        bool untimed_segments = false;
        if (stream && !clocked && p->recipe && !p->recipe->sequence && !p->recipe->previous_run_count &&
            !p->work->run_capacity && !p->recipe->work->run_capacity &&
            (p->snapshot->live.reserved & dash_stream_snapshot_tag) &&
            dash_read_projected_duration_cycle(xml, timeline, &cycle)) {
            if (cycle.count > p->options->max_declarations)
                return MPD_DASH_ITEM_LIMIT;
            total = cycle.count < timeline_budget ? cycle.count : timeline_budget;
        } else if (stream) {
            dash_timeline_window selected;
            status = plan_timeline_window(p, xml, timeline, period_bound, timeline_budget, live_timeline,
                &timing, &selected, &live);
            if (status < 0)
                return status;
            if (raw_capacity && selected.declarations > p->work->run_capacity)
                return MPD_DASH_CAPACITY;
            if (selected.declarations > 0) {
                total = selected.segments;
                run_count = selected.run_count;
                leading_skip = selected.leading_skip;
                filtered = live_timeline && total > 0;
                untimed_segments = raw_capacity && total > 0;
            }
        } else if (run_count > 0) {
            total = mpd_plan_dash_timeline_dense(timeline_source(p), &run_count, period_bound, timeline_budget, p->work->runs);
        }

        if (total < 0)
            total = mpd_count_dash_duration_segments(period_ticks, scale, duration);
        if (apply_clock && !filtered && (run_count > 0 || duration > 0 || untimed_segments)) {
            timing.numbered_count = !bounded_period && number_limit <= 0 ? INT64_MAX : total;
            status = mpd_dash_live_window(metadata, &timing, p->work->runs, run_count, &live);
            if (status < 0)
                return status;
            filtered = status == 0;
            if (filtered && run_count == 0 && !bounded_period && number_limit <= 0)
                total = live.last;
        }
        if (filtered) {
            if (live.first > live_first)
                live_first = live.first;
            if (live.last < live_last)
                live_last = live.last;
        }

        if (total < live_last)
            live_last = total;
        count = live_last >= live_first ? live_last - live_first + 1 : 0;
        if (count > p->options->max_references)
            return MPD_DASH_ITEM_LIMIT;
        if (stream && run_count > p->work->run_capacity)
            return MPD_DASH_CAPACITY;
        if (!p->compact && count > p->work->segment_capacity)
            return MPD_DASH_CAPACITY;
    }

    slice id;
    status = decode(p, attribute(p, p->track.representation, "id", 2),
        buffer(p, p->reuse_base_scratch ? 1 : 4), &id);
    if (status < 0)
        return status;
    const mpd_xml_token *init = attributes.initialization;
    if (!init || init->length == 0) {
        int32_t child = child_kind(p, address->element, MPD_DASH_INITIALIZATION);
        if (child == 0)
            child = child_kind(p, address->related, MPD_DASH_INITIALIZATION);
        if (child == 0 && inherited)
            child = child_kind(p, inherited, MPD_DASH_INITIALIZATION);
        if (child < 0)
            return child;
        init = attribute(p, child, "sourceURL", 9);
    }

    mpd_dash_render_request request;
    int32_t timing_part;
    bool uses_time;
    mpd_url_base template_base;
    bool base_ready = false;
    mpd_url_base *const url_base = count > 0 || visit ? &template_base : NULL;
    slice value;
    status = decode(p, init, buffer(p, 2), &value);
    if (status < 0)
        return status;
    if (value.length > 0) {
        status = prepare_template(p, init, value, id, bandwidth, false, url_base,
            &base_ready, &request, &timing_part, &uses_time);
        if (status >= 0)
            status = render_url(p, &request, &p->result.initialization);
        if (status < 0)
            return status;
    }
    if (attributes.index && attributes.index->length > 0) {
        status = render_index_template(p, attributes.index, id, bandwidth, url_base, &base_ready);
        if (status < 0)
            return status;
    }

    if (visit) {
        timeline_template_visit visitor = {.owner = p, .media = media, .id = id,
            .first_number = first_number, .bandwidth = bandwidth, .base = &template_base, .base_ready = base_ready};
        return visit_template_timeline(p, xml, timeline, period_bound, timeline_budget,
            &timing, apply_clock, live_timeline, &visitor);
    }
    if (count == 0)
        return 0;

    status = prepare_media_template(p, media, id, bandwidth, &template_base, &base_ready, &request,
        &timing_part, &uses_time);
    if (status < 0)
        return status;
    const bool variable = timing_part != DASH_TEMPLATE_NO_TIMING;
    mpd_dash_location constant = {0};
    if (!variable && (status = render_url(p, &request, &constant)) < 0)
        return status;

    const int64_t start = live_first - 1;
    if (cycle.period)
        return write_cycle_recipe(p, &cycle, (int32_t)start, (int32_t)count, first_number, &request,
            variable, constant, uses_time);
    const template_window window = {start, stream && run_count > 0 ? leading_skip : start, first_number,
        offset, duration, (int32_t)count, run_count};
    dash_bound_template storage;
    const dash_bound_template *bound = NULL;
    if (timing_part >= 0 && !p->recipe && count >= minimum_bound_segments &&
        can_bind_template(p, &request, &window) &&
        dash_bind_compiled_template(&request, timing_part, buffer(p, 2), p->size, &storage))
        bound = &storage;

    if (p->compact)
        return write_compact_template(p, &window, &request, variable, constant, uses_time, bound);
    return write_expanded_template(p, &window, &request, variable, constant, bound);
}

[[gnu::noinline]] static bool can_reuse_base_scratch(const mpd_dash_plan_workspace *workspace,
    const mpd_dash_recipe_workspace *recipe)
{
    const uint8_t *scratch = workspace->scratch;
    const size_t bytes = (size_t)workspace->scratch_capacity;
    const size_t run_bytes = (size_t)workspace->run_capacity * sizeof(*workspace->runs);
    return !buffers_overlap(scratch, bytes, workspace->urls, (size_t)workspace->url_capacity) &&
        !buffers_overlap(scratch, bytes, workspace->parts, (size_t)workspace->part_capacity * sizeof(*workspace->parts)) &&
        !buffers_overlap(scratch, bytes, workspace->runs, run_bytes) &&
        (!workspace->source_runs || !buffers_overlap(scratch, bytes, workspace->source_runs, run_bytes)) &&
        !buffers_overlap(scratch, bytes, recipe->parts, (size_t)recipe->part_capacity * sizeof(*recipe->parts)) &&
        !buffers_overlap(scratch, bytes, recipe->runs, (size_t)recipe->run_capacity * sizeof(*recipe->runs));
}

static int32_t plan_snapshot_impl(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_list_plan_workspace *list, const mpd_dash_compact_workspace *compact,
    mpd_dash_compact_plan *compact_result, const template_recipe *recipe, const packed_list_output *packed_list,
    const stream_list_input *stream, prepared_timeline *prepared, template_track_visit *template_visit,
    bool ordered_list, mpd_dash_track_plan *result)
{
    if (!snapshot || !result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_track_plan){0};
    const mpd_dash_document *document = &snapshot->document;
    if (!document->source || document->source_length <= 0 ||
        document->root < 0 || document->root >= document->token_count ||
        !snapshot->tokens || !snapshot->names || !snapshot->tracks ||
        ordinal < 0 || ordinal >= document->track_count || !options ||
        options->effective_url_length < 0 || (options->effective_url_length > 0 && !options->effective_url) ||
        options->first < 0 || options->last < 0 || (options->last && options->last < options->first) ||
        options->alternative < 0 || options->max_references <= 0 || options->max_declarations <= 0 ||
        options->now_utc_ticks < 0 || !workspace || !workspace->scratch || workspace->scratch_capacity < recipe_scratch_spans ||
        workspace->url_capacity < 0 || (workspace->url_capacity && !workspace->urls) ||
        workspace->segment_capacity < 0 || (workspace->segment_capacity && !workspace->segments) ||
        workspace->part_capacity < 0 || (workspace->part_capacity && !workspace->parts) ||
        workspace->run_capacity < 0 || (workspace->run_capacity && !workspace->runs) ||
        (list && (list->reference_capacity < 0 || (list->reference_capacity && !list->references) ||
            list->hash_capacity < 0 || (list->hash_capacity &&
                (!list->hash || (list->hash_capacity & (list->hash_capacity - 1)) != 0)))))
        return MPD_DASH_INVALID;

    const bool reuse_base_scratch = recipe && !recipe->sequence && can_reuse_base_scratch(workspace, recipe->work);
    const uint32_t scratch_capacity = (uint32_t)workspace->scratch_capacity;
    const int32_t span_size = reuse_base_scratch ? scratch_capacity / recipe_scratch_spans : scratch_capacity / scratch_spans;
    if (span_size == 0)
        return MPD_DASH_INVALID;
    plan p = {
        .doc = document, .snapshot = snapshot, .options = options, .work = workspace, .list = list,
        .compact = compact, .compact_result = compact_result, .recipe = recipe, .packed_list = packed_list,
        .stream = stream, .prepared = prepared, .template_visit = template_visit, .track = snapshot->tracks[ordinal],
        .size = span_size, .first = options->first ? options->first : 1,
        .reuse_base_scratch = reuse_base_scratch,
        .last = options->last ? options->last : INT32_MAX, .result = {.timescale = 1}
    };
    mpd_dash_addressing address;
    const dash_xml_view view = {document->source, snapshot->tokens, snapshot->names,
        document->source_length, document->token_count};
    int32_t first_base_urls[3] = {0};
    int32_t *selected = options->alternative == 0 ? first_base_urls : NULL;
    const uint32_t adaptation_flags = snapshot->live.reserved;
    if ((adaptation_flags & required_url_parameters_tag) &&
        dash_track_requires_url_parameters(view, document->root, p.track))
        return MPD_DASH_UNSUPPORTED_DECLARATION;
    int32_t status = prepared
        ? dash_select_track_addressing_cached(view, p.track, selected, &prepared->addressing, adaptation_flags, &address)
        : dash_select_track_addressing(view, p.track, selected, adaptation_flags, &address);
    if (status < 0)
        return status;
    if (((compact || template_visit) && address.kind != MPD_DASH_ADDRESS_TEMPLATE) ||
        ((packed_list || ordered_list || (stream && stream->visit)) && address.kind != MPD_DASH_ADDRESS_LIST))
        return MPD_DASH_COMPACT_UNSUPPORTED;

    bool declared = false;
    status = prepared ? read_base_cached(&p, view, selected, &declared) : read_base(&p, view, selected, &declared);
    if (status < 0)
        return status;
    // The recipe reads the saved BaseURL while its template and ID reuse the
    // two spans that resolved the BaseURL chain.
    if (reuse_base_scratch && p.base.length > 0)
        p.base.text = workspace->urls + p.result.base_url.offset;
    p.result.kind = address.kind;
    switch (address.kind) {
    case MPD_DASH_ADDRESS_SINGLE:
        if (declared)
            p.result.media = p.result.base_url;
        break;
    case MPD_DASH_ADDRESS_TEMPLATE: status = template_plan(&p, &address); break;
    case MPD_DASH_ADDRESS_LIST: status = ordered_list ? ordered_list_plan(&p, &address) : list_plan(&p, &address); break;
    case MPD_DASH_ADDRESS_BASE: status = base_plan(&p, &address); break;
    default: return MPD_DASH_INVALID;
    }

    if (status >= 0)
        *result = p.result;
    return status;
}

static int32_t log_track_plan(int32_t status, int32_t ordinal, const mpd_dash_track_plan *result)
{
    if (status == MPD_DASH_UNSUPPORTED_DECLARATION) {
        mpd_log_emit(MPD_LOG_ERROR, "dash.plan", "Unsupported DASH addressing or URL parameter declaration", status);
        return status;
    }
    if (status < 0)
        return mpd_log_result(MPD_LOG_DASH, status, MPD_LOG_DEBUG, "dash.plan", "DASH track plan");
    const char *description;
    switch (result->kind) {
    case MPD_DASH_ADDRESS_TEMPLATE: description = "Planned DASH SegmentTemplate"; break;
    case MPD_DASH_ADDRESS_LIST: description = "Planned DASH SegmentList"; break;
    case MPD_DASH_ADDRESS_BASE: description = "Planned DASH SegmentBase"; break;
    default: description = "Planned a single DASH media resource"; break;
    }
    mpd_log_values(MPD_LOG_DEBUG, "dash.plan", description, "track", ordinal, "segments", result->segment_count);
    return status;
}

int32_t mpd_dash_plan_snapshot_track_with_list_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_list_plan_workspace *list, mpd_dash_track_plan *result)
{
    const int32_t status = plan_snapshot_impl(snapshot, ordinal, options, workspace, list, NULL, NULL, NULL,
        NULL, NULL, NULL, NULL, false, result);
    return log_track_plan(status, ordinal, result);
}

int32_t mpd_dash_plan_ordered_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace, mpd_dash_track_plan *result)
{
    const int32_t status = plan_snapshot_impl(snapshot, ordinal, options, workspace, NULL, NULL, NULL, NULL,
        NULL, NULL, NULL, NULL, true, result);
    return log_track_plan(status, ordinal, result);
}

static int32_t visit_template_track(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    template_track_visit *visit, mpd_dash_track_plan *result)
{
    if (!result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_track_plan){0};
    const uint8_t *output = visit->url;
    const int32_t capacity = visit->capacity;
    if (!workspace || !visit->callback || capacity < 0 || (capacity && !output) ||
        workspace->scratch_capacity < 0 || workspace->url_capacity < 0 || workspace->part_capacity < 0 ||
        buffers_overlap(output, (size_t)capacity, workspace->scratch, (size_t)workspace->scratch_capacity) ||
        buffers_overlap(output, (size_t)capacity, workspace->urls, (size_t)workspace->url_capacity) ||
        buffers_overlap(output, (size_t)capacity, workspace->parts,
            (size_t)workspace->part_capacity * sizeof(*workspace->parts)))
        return MPD_DASH_INVALID;

    mpd_dash_plan_workspace work = *workspace;
    work.segments = NULL;
    work.segment_capacity = 0;
    work.source_runs = work.runs = NULL;
    work.run_capacity = 0;
    const int32_t status = plan_snapshot_impl(snapshot, ordinal, options, &work, NULL, NULL, NULL, NULL,
        NULL, NULL, NULL, visit, false, result);
    return status < 0 ? status : visit->emitted;
}

int32_t mpd_dash_visit_template_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *output, int32_t capacity, mpd_dash_segment_visitor visitor, void *context, mpd_dash_track_plan *result)
{
    template_track_visit visit = {.url = output, .capacity = capacity, .callback = visitor, .context = context};
    return visit_template_track(snapshot, ordinal, options, workspace, &visit, result);
}

int32_t mpd_dash_visit_source_template_track_utf8(const mpd_dash_source *source, int32_t max_items,
    const mpd_dash_stream_workspace *stream, const mpd_dash_workspace *parse, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *output, int32_t capacity, mpd_dash_segment_visitor visitor, void *context, mpd_dash_track_plan *result)
{
    if (!result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_track_plan){0};
    mpd_dash_stream_snapshot snapshot;
    const int32_t status = dash_read_template_source_snapshot(source, max_items, stream, parse, &snapshot);
    if (status < 0)
        return status;
    template_track_visit visit = {.url = output, .capacity = capacity, .callback = visitor, .context = context,
        .source_snapshot = &snapshot, .stream = stream};
    return visit_template_track(&snapshot.snapshot, ordinal, options, workspace, &visit, result);
}

static int32_t resolve_template_auxiliary(plan *p, dash_xml_view xml, const mpd_dash_addressing *address,
    int32_t kind, const mpd_dash_segment_values *timing, mpd_dash_location *location)
{
    const bool index = kind == MPD_DASH_AUX_INDEX;
    const char *name = index ? "index" : "bitstreamSwitching";
    const int32_t length = index ? 5 : 18;
    const mpd_xml_token *token = attribute(p, address->element, name, length);
    if (!token)
        token = attribute(p, address->related, name, length);
    if (!token) {
        const int32_t period = dash_xml_find_child(xml, p->track.period, MPD_DASH_SEGMENTTEMPLATE);
        if (period < 0)
            return period;
        token = attribute(p, period, name, length);
    }
    if (!token || token->length == 0)
        return 0;

    slice id, value;
    int64_t bandwidth;
    int32_t status = decode(p, attribute(p, p->track.representation, "id", 2), buffer(p, 4), &id);
    if (status < 0)
        return status;
    status = attr_integer(p, attribute(p, p->track.representation, "bandwidth", 9), 0, &bandwidth);
    if (status < 0)
        return status;
    status = decode(p, token, buffer(p, 2), &value);
    if (status < 0 || value.length == 0)
        return status;

    mpd_dash_render_request request;
    int32_t timing_part;
    bool base_ready = false, uses_time;
    status = prepare_template(p, token, value, id, bandwidth, true, NULL, &base_ready, &request, &timing_part, &uses_time);
    if (status < 0)
        return status;
    if (timing_part != DASH_TEMPLATE_NO_TIMING) {
        if (!timing)
            return MPD_DASH_UNSUPPORTED_DECLARATION;
        request.number = timing->number;
        request.time = timing->time;
    }
    return render_url(p, &request, location);
}

static int32_t find_list_index_row(dash_xml_view xml, int32_t element, int32_t position)
{
    const int32_t end = dash_xml_content_end(xml.tokens, xml.names, xml.token_count, element);
    if (end < 0)
        return end;
    for (int32_t child = element + 1; child < end;) {
        if (dash_xml_element_kind(xml, child) == MPD_DASH_SEGMENTURL) {
            const int32_t flags = xml.tokens[child].flags;
            if (flags & MPD_XML_DASH_LIST_RUN) {
                // Both resident and file projections accept only media and mediaRange in list runs.
                const int32_t rows = flags >> MPD_XML_DASH_LIST_RUN_SHIFT;
                if (rows <= 0)
                    return MPD_DASH_INVALID;
                if (position <= rows)
                    return 0;
                position -= rows;
            } else if (--position == 0) {
                return child;
            }
        }
        child = dash_xml_next_child(xml.tokens, xml.names, child, end);
        if (child < 0)
            return child;
    }
    return 0;
}

static int32_t resolve_list_index(plan *p, dash_xml_view xml, int32_t list, mpd_dash_location *location)
{
    const int32_t row = find_list_index_row(xml, list, p->first);
    if (row <= 0)
        return row;

    const mpd_xml_token *reference = attribute(p, row, "index", 5);
    const mpd_xml_token *range = attribute(p, row, "indexRange", 10);
    if (!reference && !range)
        return 0;
    if (!reference)
        reference = attribute(p, row, "media", 5);

    const int32_t status = location_from_values(p, token_bytes(p, reference), token_bytes(p, range), false, NULL, location);
    if (status >= 0 && range && !(location->flags & MPD_DASH_LOCATION_RANGE))
        return MPD_DASH_INVALID;
    return status;
}

int32_t mpd_dash_read_auxiliary_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace, int32_t kind,
    const mpd_dash_segment_values *timing, mpd_dash_location *location)
{
    if (!location)
        return MPD_DASH_INVALID;
    *location = (mpd_dash_location){0};
    if (!snapshot || !options || !workspace || (unsigned)kind > MPD_DASH_AUX_BITSTREAM_SWITCHING ||
        options->effective_url_length < 0 || (options->effective_url_length && !options->effective_url) ||
        options->first < 0 || options->alternative < 0 ||
        !workspace->scratch || workspace->scratch_capacity < scratch_spans ||
        workspace->url_capacity < 0 || (workspace->url_capacity && !workspace->urls) ||
        workspace->part_capacity < 0 || (workspace->part_capacity && !workspace->parts))
        return MPD_DASH_INVALID;
    const mpd_dash_document *document = &snapshot->document;
    if (!document->source || document->source_length <= 0 || document->root < 0 || document->root >= document->token_count ||
        !snapshot->tokens || !snapshot->names || !snapshot->tracks || ordinal < 0 || ordinal >= document->track_count)
        return MPD_DASH_INVALID;

    plan p = {.doc = document, .snapshot = snapshot, .options = options, .work = workspace,
        .track = snapshot->tracks[ordinal], .size = workspace->scratch_capacity / scratch_spans,
        .first = options->first ? options->first : 1};
    const dash_xml_view xml = {document->source, snapshot->tokens, snapshot->names, document->source_length, document->token_count};
    int32_t first_base_urls[3] = {0};
    int32_t *selected = options->alternative == 0 ? first_base_urls : NULL;
    mpd_dash_addressing address;
    int32_t status = dash_select_track_addressing(xml, p.track, selected, snapshot->live.reserved, &address);
    if (status < 0)
        return status;
    if (address.kind != MPD_DASH_ADDRESS_TEMPLATE && !(address.kind == MPD_DASH_ADDRESS_LIST && kind == MPD_DASH_AUX_INDEX))
        return 0;

    bool declared = false;
    status = read_base(&p, xml, selected, &declared);
    if (status < 0)
        return status;
    mpd_dash_location result = {0};
    status = address.kind == MPD_DASH_ADDRESS_TEMPLATE
        ? resolve_template_auxiliary(&p, xml, &address, kind, timing, &result)
        : resolve_list_index(&p, xml, address.element, &result);
    if (status >= 0)
        *location = result;
    return status;
}

static int32_t plan_affine_list_snapshot_track(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const stream_list_input *stream, mpd_dash_affine_list_plan *result)
{
    if (!result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_affine_list_plan){0};
    mpd_dash_affine_list_plan value = {0};
    const packed_list_output packed = {.affine = &value};
    int32_t status = plan_snapshot_impl(snapshot, ordinal, options, workspace, NULL, NULL, NULL, NULL, &packed,
        stream, NULL, NULL, false, &value.track);
    if (status >= 0)
        *result = value;
    return status;
}

int32_t mpd_dash_plan_affine_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace, mpd_dash_affine_list_plan *result)
{
    return plan_affine_list_snapshot_track(snapshot, ordinal, options, workspace, NULL, result);
}

static bool valid_stream_list_input(const mpd_dash_stream_snapshot *snapshot, const uint8_t *input,
    int32_t input_capacity, bool optional_without_runs)
{
    return snapshot && snapshot->source.read_at && snapshot->source.length > 0 &&
        snapshot->run_count >= 0 && (snapshot->run_count == 0 || snapshot->runs) &&
        (snapshot->snapshot.live.reserved & dash_stream_snapshot_tag) &&
        ((input && input_capacity >= MPD_DASH_STREAM_MIN_INPUT) ||
            (optional_without_runs && snapshot->run_count == 0 && !input && input_capacity == 0));
}

int32_t mpd_dash_visit_stream_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *input, int32_t input_capacity, mpd_dash_stream_list_slot *slots, int32_t slot_count,
    mpd_dash_segment_visitor visitor, void *context, mpd_dash_track_plan *result)
{
    if (!valid_stream_list_input(snapshot, input, input_capacity, true) || slot_count < 0 ||
        (slot_count & (slot_count - 1)) || ((slot_count == 0) != (slots == NULL)) || !visitor)
        return MPD_DASH_INVALID;
    const stream_list_visit visit = {.slots = slots, .slot_count = slot_count, .callback = visitor, .context = context};
    const stream_list_input stream = {snapshot, input, input_capacity, &visit};
    const int32_t status = plan_snapshot_impl(&snapshot->snapshot, ordinal, options, workspace, NULL, NULL, NULL,
        NULL, NULL, &stream, NULL, NULL, false, result);
    return status < 0 ? status : result->segment_count;
}

int32_t mpd_dash_visit_stream_list_fragments_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *input, int32_t input_capacity, mpd_dash_stream_list_slot *slots, int32_t slot_count,
    mpd_dash_stream_list_fragment_fn visitor, void *context, mpd_dash_track_plan *result)
{
    if (!valid_stream_list_input(snapshot, input, input_capacity, false) || slot_count < 0 ||
        (slot_count & (slot_count - 1)) || ((slot_count == 0) != (slots == NULL)) || !visitor)
        return MPD_DASH_INVALID;
    const stream_list_visit visit = {.slots = slots, .slot_count = slot_count, .context = context, .fragment = visitor};
    const stream_list_input stream = {snapshot, input, input_capacity, &visit};
    const int32_t status = plan_snapshot_impl(&snapshot->snapshot, ordinal, options, workspace, NULL, NULL, NULL,
        NULL, NULL, &stream, NULL, NULL, false, result);
    return status < 0 ? status : result->segment_count;
}

int32_t mpd_dash_plan_source_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_list_plan_workspace *list, uint8_t *input, int32_t input_capacity, mpd_dash_track_plan *result)
{
    if (!snapshot)
        return log_track_plan(MPD_DASH_INVALID, ordinal, result);
    if (!(snapshot->snapshot.live.reserved & dash_stream_snapshot_tag))
        return mpd_dash_plan_snapshot_track_with_list_utf8(&snapshot->snapshot, ordinal, options, workspace, list, result);
    if (!valid_stream_list_input(snapshot, input, input_capacity, true))
        return log_track_plan(MPD_DASH_INVALID, ordinal, result);
    const stream_list_input stream = {.snapshot = snapshot, .input = input, .input_capacity = input_capacity};
    const int32_t status = plan_snapshot_impl(&snapshot->snapshot, ordinal, options, workspace, list, NULL, NULL, NULL, NULL,
        &stream, NULL, NULL, false, result);
    return log_track_plan(status, ordinal, result);
}

int32_t mpd_dash_plan_stream_affine_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint8_t *input, int32_t input_capacity, mpd_dash_affine_list_plan *result)
{
    if (!valid_stream_list_input(snapshot, input, input_capacity, false))
        return MPD_DASH_INVALID;
    const stream_list_input stream = {.snapshot = snapshot, .input = input, .input_capacity = input_capacity};
    return plan_affine_list_snapshot_track(&snapshot->snapshot, ordinal, options, workspace, &stream, result);
}

typedef struct {
    mpd_url_numeric_rule rules[mpd_url_numeric_fields];
    uint16_t lengths[mpd_url_numeric_fields + 1];
    const uint8_t *literals;
    affine_range_recipe ranges;
    uint8_t fields;
} affine_url_recipe;

static bool read_affine_recipe(const mpd_dash_affine_list_plan *plan, const uint8_t *stored_urls,
    affine_url_recipe *result)
{
    if (!plan || !stored_urls || plan->track.kind != MPD_DASH_ADDRESS_LIST || plan->first_number <= 0 ||
        plan->recipe_offset < 0 || plan->recipe_offset > plan->track.url_bytes ||
        plan->recipe_bytes <= 0 || plan->recipe_bytes > plan->track.url_bytes - plan->recipe_offset)
        return false;
    const uint8_t *data = stored_urls + plan->recipe_offset;
    const uint8_t tag = *data++;
    const uint8_t fields = tag & ~affine_ranges_tag;
    size_t available = (size_t)plan->recipe_bytes - 1;
    result->ranges.period = 0;
    if (tag & affine_ranges_tag) {
        affine_range_recipe *ranges = &result->ranges;
        if (available < sizeof(*ranges) || plan->track.segment_count < 0 ||
            (int64_t)plan->first_number + plan->track.segment_count - 1 > INT32_MAX)
            return false;
        __builtin_memcpy(ranges, data, sizeof *ranges);
        if (ranges->period == 0 || ranges->period > affine_range_slots || ranges->present == 0 ||
            (ranges->period < affine_range_slots && (ranges->present >> ranges->period) != 0) ||
            ranges->origin < 0 || ranges->first < 0 || ranges->last < ranges->first)
            return false;
        available -= sizeof *ranges;
        data += sizeof *ranges;
    } else if (fields == 0) {
        return false;
    }
    if (fields > mpd_url_numeric_fields)
        return false;
    const size_t widths = (size_t)(fields + 1) * sizeof(*result->lengths);
    const size_t rules = (size_t)fields * sizeof(*result->rules);
    if (widths + rules > available)
        return false;
    __builtin_memcpy(result->lengths, data, widths);
    __builtin_memcpy(result->rules, data + widths, rules);
    size_t literals = 0;
    for (int32_t i = 0; i <= fields; ++i)
        literals += result->lengths[i];
    if (literals != available - widths - rules)
        return false;
    result->literals = data + widths + rules;
    result->fields = fields;
    return true;
}

static int32_t write_affine_row(const affine_url_recipe *recipe, int32_t first_number, int32_t position,
    uint8_t *output, int32_t capacity, uint8_t *previous_widths, mpd_dash_plan_segment *segment)
{
    const uint32_t number = (uint32_t)first_number + (uint32_t)position;
    const int32_t length = mpd_url_numeric_write(recipe->rules, recipe->lengths, recipe->fields,
        recipe->literals, number - 1, output, capacity, previous_widths);
    if (length >= 0 && segment)
        *segment = (mpd_dash_plan_segment){.resource = {.length = length}, .number = number};
    return length;
}

static bool affine_ranged_segment(const affine_range_recipe *range, uint32_t row, uint32_t slot,
    int32_t length, mpd_dash_plan_segment *segment)
{
    *segment = (mpd_dash_plan_segment){.resource = {.length = length}, .number = (int64_t)row + 1};
    if (!(range->present >> slot & 1u))
        return true;
    segment->resource.flags = MPD_DASH_LOCATION_RANGE;
    return affine_range_at(range, row, &segment->resource.first_byte, &segment->resource.last_byte);
}

int32_t mpd_dash_affine_list_segment_utf8(const mpd_dash_affine_list_plan *plan, const uint8_t *stored_urls,
    int32_t position, uint8_t *output, int32_t capacity, mpd_dash_plan_segment *segment)
{
    affine_url_recipe recipe;
    if (!plan || position < 0 || position >= plan->track.segment_count ||
        !read_affine_recipe(plan, stored_urls, &recipe))
        return MPD_DASH_INVALID;
    if (recipe.ranges.period) {
        const uint32_t row = (uint32_t)(plan->first_number - 1 + position);
        const uint32_t period = recipe.ranges.period;
        const int32_t length = mpd_url_numeric_write(recipe.rules, recipe.lengths, recipe.fields,
            recipe.literals, row / period, output, capacity, NULL);
        if (length >= 0 && segment && !affine_ranged_segment(&recipe.ranges, row, row % period, length, segment))
            return MPD_DASH_INVALID;
        return length;
    }
    return write_affine_row(&recipe, plan->first_number, position, output, capacity, NULL, segment);
}

static int32_t visit_affine_ranges(const affine_url_recipe *recipe, int32_t first_number, int32_t first,
    int32_t count, uint8_t *output, int32_t capacity, mpd_dash_segment_visitor visitor, void *context)
{
    const uint32_t period = recipe->ranges.period;
    uint32_t row = (uint32_t)(first_number - 1 + first);
    uint32_t group = row / period, slot = row % period;
    uint8_t widths[mpd_url_numeric_fields] = {0};
    int32_t length = 0;
    int64_t first_byte, last_byte, end_first, end_last;
    // Products, inclusive endpoints, and range length are affine. If both
    // extremes fit, every intermediate value fits as well.
    const bool step_ranges = count >= 4 &&
        affine_range_at(&recipe->ranges, row, &first_byte, &last_byte) &&
        affine_range_at(&recipe->ranges, (int64_t)row + count - 1, &end_first, &end_last);
    for (int32_t i = 0; i < count; ++i, ++row) {
        if (i == 0 || (slot == 0 && recipe->fields != 0)) {
            length = mpd_url_numeric_write(recipe->rules, recipe->lengths, recipe->fields, recipe->literals,
                group, output, capacity, recipe->fields ? widths : NULL);
            if (length < 0)
                return length;
        }
        mpd_dash_plan_segment segment;
        if (step_ranges) {
            segment = (mpd_dash_plan_segment){.resource = {.length = length}, .number = (int64_t)row + 1};
            if ((recipe->ranges.present >> slot & 1u) != 0) {
                segment.resource.first_byte = first_byte;
                segment.resource.last_byte = last_byte;
                segment.resource.flags = MPD_DASH_LOCATION_RANGE;
            }
            if (i + 1 < count) {
                first_byte += recipe->ranges.first_step;
                last_byte += recipe->ranges.last_step;
            }
        } else if (!affine_ranged_segment(&recipe->ranges, row, slot, length, &segment)) {
            return MPD_DASH_INVALID;
        }
        if (!visitor(context, first + i, &segment, output, length))
            return i + 1;
        if (++slot == period) {
            slot = 0;
            ++group;
        }
    }
    return count;
}

int32_t mpd_dash_visit_affine_list_segments_utf8(const mpd_dash_affine_list_plan *plan, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    affine_url_recipe recipe;
    if (!plan || !visitor || first < 0 || count < 0 || first > plan->track.segment_count ||
        count > plan->track.segment_count - first || capacity < 0 || (!output && capacity) ||
        !read_affine_recipe(plan, stored_urls, &recipe))
        return MPD_DASH_INVALID;
    if (recipe.ranges.period)
        return visit_affine_ranges(&recipe, plan->first_number, first, count, output, capacity, visitor, context);

    const mpd_url_numeric_rule *rule = recipe.rules;
    uint64_t last_value;
    const bool increment = output && count >= minimum_bound_segments && rule->mode == MPD_URL_NUMERIC_LINEAR &&
        rule->step == 1 && !rule->descending && rule->pad <= mpd_url_numeric_max_digits &&
        mpd_url_numeric_identical_rules(recipe.rules, recipe.fields) &&
        mpd_url_numeric_at(rule, (uint32_t)plan->first_number + (uint32_t)first + (uint32_t)count - 2, &last_value);
    uint8_t previous_widths[mpd_url_numeric_fields] = {0};
    uint8_t digits[mpd_url_numeric_max_digits];
    int32_t field_offsets[mpd_url_numeric_fields];
    field_offsets[0] = recipe.lengths[0];
    int32_t digit_width = 0, previous_length = 0;
    for (int32_t i = 0; i < count; ++i) {
        mpd_dash_plan_segment segment;
        const int32_t position = first + i;
        int32_t length;
        if (digit_width > 0 && digits[digit_width - 1] != '9') {
            ++digits[digit_width - 1];
            for (int32_t field = 0; field < recipe.fields; ++field)
                __builtin_memcpy(output + field_offsets[field], digits, (size_t)digit_width);
            length = previous_length;
            segment = (mpd_dash_plan_segment){.resource = {.length = length},
                .number = (uint32_t)plan->first_number + (uint32_t)position};
        } else {
            length = write_affine_row(&recipe, plan->first_number, position, output, capacity, previous_widths, &segment);
            if (length < 0)
                return length;
            if (increment) {
                if (digit_width != previous_widths[0]) {
                    digit_width = previous_widths[0];
                    int32_t offset = field_offsets[0] + digit_width;
                    for (int32_t field = 1; field < recipe.fields; ++field) {
                        offset += recipe.lengths[field];
                        field_offsets[field] = offset;
                        offset += digit_width;
                    }
                }
                // Keep the next numeral independent of the borrowed output.
                __builtin_memcpy(digits, output + field_offsets[0], (size_t)digit_width);
                previous_length = length;
            }
        }
        if (!visitor(context, position, &segment, output, length))
            return i + 1;
    }
    return count;
}

int32_t mpd_dash_plan_packed_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    uint32_t *hash, int32_t hash_capacity, mpd_dash_packed_list_plan *result)
{
    if (!result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_packed_list_plan){0};
    mpd_dash_packed_list_plan value = {0};
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = hash_capacity};
    const packed_list_output packed = {.result = &value};
    int32_t status = plan_snapshot_impl(snapshot, ordinal, options, workspace, &list, NULL, NULL, NULL, &packed,
        NULL, NULL, NULL, false, &value.track);
    if (status >= 0)
        *result = value;
    return status;
}

static bool valid_compact_list_rows(const mpd_dash_compact_list_workspace *rows)
{
    return rows && rows->row_capacity >= 0 && (rows->row_capacity == 0 || rows->rows);
}

static int32_t plan_compact_list_snapshot_track(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity,
    int32_t range_stride, bool share_suffix, bool share_anchors, const stream_list_input *stream,
    const mpd_dash_dictionary_list_workspace *dictionary, uint16_t *dictionary_slots, int32_t *dictionary_count,
    mpd_dash_compact_list_plan *result)
{
    if (!result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_compact_list_plan){0};
    if (!valid_compact_list_rows(rows) || !dash_range_stride_valid(range_stride))
        return MPD_DASH_INVALID;

    mpd_dash_compact_list_plan value = {0};
    const mpd_dash_list_plan_workspace list = {.hash = hash, .hash_capacity = hash_capacity};
    dash_list_anchors anchors = {0};
    const packed_list_output packed = {
        .result = &value.packed, .rows = rows, .share_suffix = share_suffix,
        .anchors = share_suffix && share_anchors ? &anchors : NULL, .range_stride = range_stride,
        .dictionary = dictionary, .dictionary_slots = dictionary_slots, .dictionary_count = dictionary_count
    };
    int32_t status = plan_snapshot_impl(snapshot, ordinal, options, workspace, &list, NULL, NULL, NULL, &packed,
        stream, NULL, NULL, false, &value.packed.track);
    if (status >= 0) {
        value.first_number = options->first ? options->first : 1;
        value.packed.prefix.reserved |= (share_suffix ? affix_list_encoding : 0u) | dash_range_plan_flag(range_stride);
        *result = value;
    }
    return status;
}

int32_t mpd_dash_plan_compact_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity,
    mpd_dash_compact_list_plan *result)
{
    return plan_compact_list_snapshot_track(snapshot, ordinal, options, workspace, rows, hash, hash_capacity,
        dash_range_stride_full, false, false, NULL, NULL, NULL, NULL, result);
}

int32_t mpd_dash_plan_affix_list_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity,
    mpd_dash_compact_list_plan *result)
{
    return plan_compact_list_snapshot_track(snapshot, ordinal, options, workspace, rows, hash, hash_capacity,
        dash_range_stride_full, true, false, NULL, NULL, NULL, NULL, result);
}

int32_t mpd_dash_plan_stream_compact_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, bool share_suffix,
    uint8_t *input, int32_t input_capacity, mpd_dash_compact_list_plan *result)
{
    if (!valid_stream_list_input(snapshot, input, input_capacity, false))
        return MPD_DASH_INVALID;
    const stream_list_input stream = {.snapshot = snapshot, .input = input, .input_capacity = input_capacity};
    return plan_compact_list_snapshot_track(&snapshot->snapshot, ordinal, options, workspace, rows, hash,
        hash_capacity, dash_range_stride_full, share_suffix, false, &stream, NULL, NULL, NULL, result);
}

int32_t mpd_dash_plan_compact_ranges_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, int32_t range_stride,
    bool share_suffix, mpd_dash_compact_list_plan *result)
{
    return plan_compact_list_snapshot_track(snapshot, ordinal, options, workspace, rows, hash, hash_capacity,
        range_stride, share_suffix, true, NULL, NULL, NULL, NULL, result);
}

int32_t mpd_dash_plan_stream_compact_ranges_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, int32_t range_stride,
    bool share_suffix, uint8_t *input, int32_t input_capacity, mpd_dash_compact_list_plan *result)
{
    if (!valid_stream_list_input(snapshot, input, input_capacity, false))
        return MPD_DASH_INVALID;
    const stream_list_input stream = {.snapshot = snapshot, .input = input, .input_capacity = input_capacity};
    return plan_compact_list_snapshot_track(&snapshot->snapshot, ordinal, options, workspace, rows, hash,
        hash_capacity, range_stride, share_suffix, true, &stream, NULL, NULL, NULL, result);
}

static bool valid_dictionary_list_rows(const mpd_dash_dictionary_list_workspace *rows)
{
    return rows && rows->row_capacity >= 0 && rows->url_capacity >= 0 &&
        rows->url_capacity <= dash_list_dictionary_entries && (!rows->row_capacity || rows->ordinals) &&
        (!rows->url_capacity || rows->urls);
}

int32_t mpd_dash_plan_stream_dictionary_list_track_utf8(const mpd_dash_stream_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_dictionary_list_workspace *rows, uint32_t *hash, int32_t hash_capacity, int32_t range_stride,
    bool share_suffix, uint8_t *input, int32_t input_capacity, mpd_dash_dictionary_list_plan *result)
{
    if (!result)
        return MPD_DASH_INVALID;
    if (!valid_stream_list_input(snapshot, input, input_capacity, false) || !valid_dictionary_list_rows(rows)) {
        *result = (mpd_dash_dictionary_list_plan){0};
        return MPD_DASH_INVALID;
    }
    if (rows->row_capacity && !rows->url_capacity) {
        *result = (mpd_dash_dictionary_list_plan){0};
        return MPD_DASH_CAPACITY;
    }

    uint16_t slots[dash_list_dictionary_slots] = {0};
    const stream_list_input stream = {.snapshot = snapshot, .input = input, .input_capacity = input_capacity};
    const mpd_dash_compact_list_workspace compact = {.rows = rows->urls, .ranges = rows->ranges,
        .row_capacity = rows->row_capacity};
    int32_t url_count = 0;
    const int32_t status = plan_compact_list_snapshot_track(&snapshot->snapshot, ordinal, options, workspace,
        &compact, hash, hash_capacity, range_stride, share_suffix, true, &stream, rows, slots, &url_count,
        &result->list);
    result->url_count = status < 0 ? 0 : url_count;
    return status;
}

static inline mpd_dash_plan_segment project_list_url(mpd_dash_list_url url, const mpd_dash_list_range *ranges,
    int32_t position, int32_t first_number, int32_t range_stride)
{
    mpd_dash_plan_segment segment = {.resource = {.offset = url.offset, .length = url.length,
        .reserved = url.prefix_bytes}, .number = (int64_t)first_number + position};
    if (ranges) {
        const mpd_dash_list_range range = dash_load_range(ranges, position, range_stride);
        if (range.first >= 0) {
            segment.resource.first_byte = range.first;
            segment.resource.last_byte = range.last;
            segment.resource.flags = MPD_DASH_LOCATION_RANGE;
        }
    }
    return segment;
}

int32_t mpd_dash_compact_list_segment(const mpd_dash_compact_list_plan *plan,
    const mpd_dash_compact_list_workspace *saved, int32_t position, mpd_dash_plan_segment *segment)
{
    if (!plan || !segment || !valid_compact_list_rows(saved) || plan->first_number <= 0 ||
        plan->packed.track.kind != MPD_DASH_ADDRESS_LIST || plan->packed.track.segment_count > saved->row_capacity ||
        position < 0 || position >= plan->packed.track.segment_count)
        return MPD_DASH_INVALID;
    const int32_t range_stride = dash_range_stride(plan->packed.prefix.reserved);
    if (!range_stride)
        return MPD_DASH_INVALID;
    *segment = project_list_url(saved->rows[position], saved->ranges, position, plan->first_number, range_stride);
    return 0;
}

static inline int32_t project_dictionary_list_row(const mpd_dash_dictionary_list_workspace *saved,
    int32_t url_count, int32_t position, int32_t first_number, int32_t range_stride, mpd_dash_plan_segment *segment)
{
    const uint8_t ordinal = saved->ordinals[position];
    if (ordinal >= url_count)
        return MPD_DASH_INVALID;
    *segment = project_list_url(saved->urls[ordinal], saved->ranges, position, first_number, range_stride);
    return 0;
}

int32_t mpd_dash_dictionary_list_segment(const mpd_dash_dictionary_list_plan *plan,
    const mpd_dash_dictionary_list_workspace *saved, int32_t position, mpd_dash_plan_segment *segment)
{
    if (!plan || !segment || !valid_dictionary_list_rows(saved) || plan->list.first_number <= 0 ||
        plan->list.packed.track.kind != MPD_DASH_ADDRESS_LIST || plan->list.packed.track.segment_count > saved->row_capacity ||
        plan->url_count < 0 || plan->url_count > saved->url_capacity || position < 0 ||
        position >= plan->list.packed.track.segment_count)
        return MPD_DASH_INVALID;
    const int32_t range_stride = dash_range_stride(plan->list.packed.prefix.reserved);
    if (!range_stride)
        return MPD_DASH_INVALID;
    return project_dictionary_list_row(saved, plan->url_count, position, plan->list.first_number, range_stride, segment);
}

static bool valid_packed_list(const mpd_dash_packed_list_plan *plan, const uint8_t *urls)
{
    if (!plan || plan->track.kind != MPD_DASH_ADDRESS_LIST || plan->track.url_bytes < 0 ||
        (!urls && plan->track.url_bytes))
        return false;
    const mpd_dash_location prefix = plan->prefix;
    return prefix.offset >= 0 && prefix.offset <= plan->track.url_bytes &&
        prefix.length >= 0 && prefix.length <= plan->track.url_bytes - prefix.offset;
}

typedef struct {
    int32_t prefix, suffix, anchor_offset, anchor_length, offset, middle;
} list_url_affixes;

static int32_t packed_list_url_parts(const mpd_dash_packed_list_plan *plan, const uint8_t *stored_urls,
    const mpd_dash_location *location, list_url_affixes *affixes)
{
    const int32_t bytes = plan->track.url_bytes;
    const uint32_t encoded = location->reserved;
    if (encoded == DASH_LIST_ANCHOR_PACKET) {
        dash_list_anchor_packet packet;
        if (!(plan->prefix.reserved & affix_list_encoding) ||
            !dash_list_read_anchor_packet(stored_urls, bytes, *location, &packet))
            return MPD_DASH_INVALID;
        *affixes = (list_url_affixes){packet.prefix, packet.suffix, packet.anchor_offset, packet.anchor_length,
            location->offset + (int32_t)sizeof packet, location->length - (int32_t)sizeof packet};
    } else {
        if (location->offset < 0 || location->offset > bytes || location->length < 0 ||
            location->length > bytes - location->offset)
            return MPD_DASH_INVALID;
        const bool tagged = (encoded & LIST_SUFFIX_TAG) != 0;
        const int32_t prefix = tagged ? (int32_t)(encoded & list_prefix_max) : (int32_t)encoded;
        const int32_t suffix = tagged ? (int32_t)((encoded >> 16) & list_suffix_max) : 0;
        if (prefix > plan->prefix.length || suffix > plan->prefix.length - prefix ||
            (tagged && (suffix == 0 || !(plan->prefix.reserved & affix_list_encoding))))
            return MPD_DASH_INVALID;
        *affixes = (list_url_affixes){prefix, suffix, plan->prefix.offset, plan->prefix.length,
            location->offset, location->length};
    }

    int32_t length;
    if (ckd_add(&length, affixes->prefix + affixes->suffix, affixes->middle))
        return MPD_DASH_INVALID;
    return length;
}

static int32_t write_entropy_list_url(const mpd_dash_packed_list_plan *plan, const uint8_t *stored_urls,
    const mpd_dash_location *location, uint8_t *output, int32_t capacity, dash_base64url_unpack_fn *unpack)
{
    // CPU detection costs more than decoding a short URL on the baseline path.
    enum { min_vector_dispatch_bytes = 3072 };
    const int32_t bytes = plan->track.url_bytes;
    dash_url_entropy_view view;
    if (!(plan->prefix.reserved & entropy_list_encoding) || !stored_urls ||
        location->offset < 0 || location->offset > bytes || location->length < 0 ||
        location->length > bytes - location->offset ||
        !dash_url_read_entropy(stored_urls + location->offset, location->length, &view))
        return MPD_DASH_INVALID;
    if (output) {
        if (view.length > capacity)
            return MPD_DASH_CAPACITY;
        if (!*unpack && view.packed_bytes + view.second_packed_bytes >= min_vector_dispatch_bytes)
            *unpack = dash_base64url_unpack_writer();
        dash_url_write_entropy_with(&view, output, *unpack);
    }
    return view.length;
}

int32_t mpd_dash_write_packed_list_url_utf8(const mpd_dash_packed_list_plan *plan, const uint8_t *stored_urls,
    const mpd_dash_location *location, uint8_t *output, int32_t capacity)
{
    if (!location || capacity < 0 || (!output && capacity) || !valid_packed_list(plan, stored_urls))
        return MPD_DASH_INVALID;
    if (location->reserved == LIST_ENTROPY_PACKET) {
        dash_base64url_unpack_fn unpack = nullptr;
        return write_entropy_list_url(plan, stored_urls, location, output, capacity, &unpack);
    }
    list_url_affixes affixes;
    const int32_t length = packed_list_url_parts(plan, stored_urls, location, &affixes);
    if (length < 0)
        return length;
    if (output) {
        if (length > capacity)
            return MPD_DASH_CAPACITY;
        if (affixes.prefix)
            __builtin_memcpy(output, stored_urls + affixes.anchor_offset, (size_t)affixes.prefix);
        if (affixes.middle)
            __builtin_memcpy(output + affixes.prefix, stored_urls + affixes.offset, (size_t)affixes.middle);
        if (affixes.suffix)
            __builtin_memcpy(output + length - affixes.suffix,
                stored_urls + affixes.anchor_offset + affixes.anchor_length - affixes.suffix, (size_t)affixes.suffix);
    }
    return length;
}

static int32_t visit_list_segments(const mpd_dash_packed_list_plan *plan,
    const mpd_dash_plan_segment *segments, int32_t segment_capacity, const uint8_t *stored_urls,
    const mpd_dash_compact_list_workspace *compact, const mpd_dash_dictionary_list_workspace *dictionary,
    int32_t url_count, int32_t first_number, int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    if (!valid_packed_list(plan, stored_urls) || !visitor || segment_capacity < 0 ||
        plan->track.segment_count < 0 || plan->track.segment_count > segment_capacity ||
        first < 0 || first > plan->track.segment_count || count < 0 || count > plan->track.segment_count - first ||
        (count && !segments && !compact && !dictionary) || capacity < 0 || (!output && capacity))
        return MPD_DASH_INVALID;
    const int32_t range_stride = compact || dictionary ? dash_range_stride(plan->prefix.reserved) : dash_range_stride_full;
    if (!range_stride)
        return MPD_DASH_INVALID;
    int32_t filled = 0, filled_anchor = -1;
    int32_t suffix_length = 0, suffix_position = 0, suffix_anchor = -1, suffix_anchor_length = 0;
    mpd_dash_location materialized = {.offset = -1};
    int32_t materialized_length = 0;
    dash_base64url_unpack_fn unpack = nullptr;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t position = first + i;
        mpd_dash_plan_segment segment;
        if (dictionary) {
            const int32_t status = project_dictionary_list_row(dictionary, url_count, position,
                first_number, range_stride, &segment);
            if (status < 0)
                return status;
        } else if (compact) {
            segment = project_list_url(compact->rows[position], compact->ranges, position, first_number, range_stride);
        } else {
            segment = segments[position];
        }
        const uint8_t *url;
        int32_t length;
        const mpd_dash_location resource = segment.resource;
        if (resource.offset == materialized.offset && resource.offset >= 0 &&
            resource.length == materialized.length && resource.reserved == materialized.reserved) {
            length = materialized_length;
            url = output;
        } else if (resource.reserved == LIST_ENTROPY_PACKET) {
            if (!output)
                return MPD_DASH_CAPACITY;
            length = write_entropy_list_url(plan, stored_urls, &segment.resource, output, capacity, &unpack);
            if (length < 0)
                return length;
            filled = 0;
            suffix_length = 0;
            url = output;
        } else {
            list_url_affixes affixes;
            length = packed_list_url_parts(plan, stored_urls, &segment.resource, &affixes);
            if (length < 0)
                return length;
            const int32_t shared = affixes.prefix;
            url = length ? stored_urls + affixes.offset : NULL;
            if (shared || affixes.suffix) {
                const uint8_t *anchor = stored_urls + affixes.anchor_offset;
                if (affixes.middle || (shared && affixes.suffix)) {
                    if (length > capacity)
                        return MPD_DASH_CAPACITY;
                    if (filled_anchor != affixes.anchor_offset) {
                        filled = 0;
                        filled_anchor = affixes.anchor_offset;
                    }
                    if (shared > filled)
                        __builtin_memcpy(output + filled, anchor + filled, (size_t)(shared - filled));
                    if (affixes.middle)
                        __builtin_memcpy(output + shared, stored_urls + affixes.offset, (size_t)affixes.middle);
                    const int32_t tail = length - affixes.suffix;
                    if (affixes.suffix && (suffix_length != affixes.suffix || suffix_position != tail ||
                            suffix_anchor != affixes.anchor_offset || suffix_anchor_length != affixes.anchor_length))
                        __builtin_memcpy(output + tail,
                            anchor + affixes.anchor_length - affixes.suffix, (size_t)affixes.suffix);
                    suffix_length = affixes.suffix;
                    suffix_position = tail;
                    suffix_anchor = affixes.anchor_offset;
                    suffix_anchor_length = affixes.anchor_length;
                    filled = shared;
                    url = output;
                } else {
                    url = affixes.suffix ? anchor + affixes.anchor_length - affixes.suffix : anchor;
                }
            }
        }
        if (url == output && output) {
            materialized = resource;
            materialized_length = length;
        }
        segment.resource.offset = 0;
        segment.resource.length = length;
        segment.resource.reserved = 0;
        if (!visitor(context, position, &segment, url, length))
            return i + 1;
    }
    return count;
}

int32_t mpd_dash_visit_packed_list_segments_utf8(const mpd_dash_packed_list_plan *plan,
    const mpd_dash_plan_segment *segments, int32_t segment_capacity, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    return visit_list_segments(plan, segments, segment_capacity, stored_urls, NULL, NULL, 0, 0,
        first, count, output, capacity, visitor, context);
}

int32_t mpd_dash_visit_compact_list_segments_utf8(const mpd_dash_compact_list_plan *plan,
    const mpd_dash_compact_list_workspace *saved, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    if (!plan || plan->first_number <= 0 || !valid_compact_list_rows(saved))
        return MPD_DASH_INVALID;
    return visit_list_segments(&plan->packed, NULL, saved->row_capacity, stored_urls, saved, NULL, 0, plan->first_number,
        first, count, output, capacity, visitor, context);
}

int32_t mpd_dash_visit_dictionary_list_segments_utf8(const mpd_dash_dictionary_list_plan *plan,
    const mpd_dash_dictionary_list_workspace *saved, const uint8_t *stored_urls,
    int32_t first, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    if (!plan || !valid_dictionary_list_rows(saved) || plan->list.first_number <= 0 ||
        plan->url_count < 0 || plan->url_count > saved->url_capacity)
        return MPD_DASH_INVALID;
    return visit_list_segments(&plan->list.packed, NULL, saved->row_capacity, stored_urls, NULL, saved, plan->url_count,
        plan->list.first_number, first, count, output, capacity, visitor, context);
}

static int32_t plan_compact_snapshot_track(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_workspace *compact, prepared_timeline *prepared, mpd_dash_compact_plan *result)
{
    if (!result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_compact_plan){0};
    if (!compact || compact->url_end_capacity < 0 || (compact->url_end_capacity && !compact->url_ends) ||
        compact->run_capacity < 0 || (compact->run_capacity && !compact->runs))
        return MPD_DASH_INVALID;

    mpd_dash_compact_plan value = {0};
    int32_t status = plan_snapshot_impl(snapshot, ordinal, options, workspace, NULL, compact, &value,
        NULL, NULL, NULL, prepared, NULL, false, &value.track);
    if (status >= 0)
        *result = value;
    return status;
}

int32_t mpd_dash_plan_compact_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_compact_workspace *compact, mpd_dash_compact_plan *result)
{
    const int32_t status = plan_compact_snapshot_track(snapshot, ordinal, options, workspace, compact, NULL, result);
    if (status < 0)
        return mpd_log_result(MPD_LOG_DASH, status, MPD_LOG_DEBUG, "dash.plan", "Compact DASH track plan");
    mpd_log_values(MPD_LOG_DEBUG, "dash.plan", "Planned compact DASH track", "track", ordinal, "runs", result->run_count);
    return status;
}

static inline int32_t read_compact_values(int32_t count, int64_t first_number, const mpd_dash_compact_run *runs,
    int32_t run_count, int32_t run_capacity, int32_t position, mpd_dash_plan_segment *segment, int32_t *run_index)
{
    if (position < 0 || position >= count || run_count <= 0 || run_count > run_capacity || !runs)
        return MPD_DASH_INVALID;

    int32_t lo = 0, hi = run_count - 1;
    while (lo < hi) {
        const int32_t mid = lo + (int32_t)((uint32_t)(hi - lo) / 2);
        if (position < runs[mid].end)
            hi = mid;
        else
            lo = mid + 1;
    }

    int32_t start = lo > 0 ? runs[lo - 1].end : 0;
    mpd_dash_compact_run run = runs[lo];
    if (start < 0 || start > position || run.end <= position || run.end > count)
        return MPD_DASH_INVALID;
    const _BitInt(128) time = (_BitInt(128))(position - start) * run.duration + run.time;
    // Reconstruct the signed low word without converting an out-of-range value to int64_t.
    const uint64_t bits = (uint64_t)time;
    const int64_t narrowed = (int64_t)(bits & INT64_MAX) + (bits > INT64_MAX ? INT64_MIN : 0);
    int64_t number;
    if (time != narrowed || ckd_add(&number, first_number, position))
        return MPD_DASH_INVALID;

    segment->number = number;
    segment->time = narrowed;
    segment->duration = run.duration;
    if (run_index)
        *run_index = lo;
    return 0;
}

typedef struct {
    const mpd_dash_compact_run *run, *end;
    int32_t position, total;
} dash_segment_cursor;

static inline bool begin_segment_visit(dash_segment_cursor *cursor, int32_t total, int64_t first_number,
    const mpd_dash_compact_run *runs, int32_t run_count, int32_t run_capacity, int32_t first,
    mpd_dash_plan_segment *row)
{
    int32_t index;
    if (read_compact_values(total, first_number, runs, run_count, run_capacity, first, row, &index) < 0)
        return false;
    *cursor = (dash_segment_cursor){runs + index, runs + run_count, first, total};
    return true;
}

static inline bool advance_segment_visit(dash_segment_cursor *cursor, mpd_dash_plan_segment *row)
{
    if (ckd_add(&row->number, row->number, 1))
        return false;
    if (++cursor->position < cursor->run->end)
        return !ckd_add(&row->time, row->time, row->duration);

    ++cursor->run;
    if (cursor->run == cursor->end || cursor->run->end <= cursor->position || cursor->run->end > cursor->total)
        return false;
    row->time = cursor->run->time;
    row->duration = cursor->run->duration;
    return true;
}

static inline bool stored_url_fits(int32_t bytes, int32_t offset, int32_t length)
{
    return offset >= 0 && offset <= bytes && length >= 0 && length <= bytes - offset;
}

static inline bool compact_url_span(int32_t bytes, int32_t start, int32_t end, mpd_dash_location *location)
{
    if (start < 0 || start > end || end > bytes)
        return false;
    *location = (mpd_dash_location){.offset = start, .length = end - start};
    return true;
}

static inline bool compact_media_location(const mpd_dash_compact_plan *plan, const mpd_dash_compact_workspace *saved,
    int32_t position, mpd_dash_location *location)
{
    if (!(plan->flags & MPD_DASH_COMPACT_VARIABLE_URLS)) {
        *location = plan->constant_url;
        return true;
    }
    if (position >= saved->url_end_capacity || !saved->url_ends)
        return false;
    const int32_t offset = position > 0 ? saved->url_ends[position - 1] : plan->media_url_start;
    return compact_url_span(plan->track.url_bytes, offset, saved->url_ends[position], location);
}

int32_t mpd_dash_compact_segment(const mpd_dash_compact_plan *plan, const mpd_dash_compact_workspace *saved,
    int32_t position, mpd_dash_plan_segment *segment)
{
    if (!plan || !saved || !segment)
        return MPD_DASH_INVALID;
    mpd_dash_plan_segment row;
    int32_t status = read_compact_values(plan->track.segment_count, plan->first_number, saved->runs, plan->run_count,
        saved->run_capacity, position, &row, NULL);
    if (status < 0)
        return status;

    if (!compact_media_location(plan, saved, position, &row.resource))
        return MPD_DASH_INVALID;
    *segment = row;
    return 0;
}

static inline bool visit_range_fits(int32_t first, int32_t count, int32_t total)
{
    return first >= 0 && first <= total && count >= 0 && count <= total - first;
}

int32_t mpd_dash_visit_compact_segments_utf8(const mpd_dash_compact_plan *plan,
    const mpd_dash_compact_workspace *saved, const uint8_t *stored_urls, int32_t first, int32_t count,
    mpd_dash_segment_visitor visitor, void *context)
{
    if (!plan || !saved || !visitor || !visit_range_fits(first, count, plan->track.segment_count) ||
        plan->track.url_bytes < 0 || (plan->track.url_bytes > 0 && !stored_urls))
        return MPD_DASH_INVALID;
    if (count == 0)
        return 0;

    mpd_dash_plan_segment row;
    dash_segment_cursor cursor;
    if (!begin_segment_visit(&cursor, plan->track.segment_count, plan->first_number, saved->runs,
        plan->run_count, saved->run_capacity, first, &row))
        return MPD_DASH_INVALID;

    const bool variable = (plan->flags & MPD_DASH_COMPACT_VARIABLE_URLS) != 0;
    int32_t start = 0;
    if (variable) {
        if (!saved->url_ends || first >= saved->url_end_capacity)
            return MPD_DASH_INVALID;
        start = first > 0 ? saved->url_ends[first - 1] : plan->media_url_start;
        if (start < 0)
            return MPD_DASH_INVALID;
        row.resource = (mpd_dash_location){0};
    } else {
        row.resource = plan->constant_url;
        if (!stored_url_fits(plan->track.url_bytes, row.resource.offset, row.resource.length))
            return MPD_DASH_INVALID;
    }
    for (int32_t i = 0; i < count; ++i) {
        if (variable) {
            if (cursor.position >= saved->url_end_capacity)
                return MPD_DASH_INVALID;
            const int32_t end = saved->url_ends[cursor.position];
            if (start > end || end > plan->track.url_bytes)
                return MPD_DASH_INVALID;
            row.resource.offset = start;
            row.resource.length = end - start;
            start = end;
        }
        const uint8_t *url = row.resource.length ? stored_urls + row.resource.offset : NULL;
        if (!visitor(context, cursor.position, &row, url, row.resource.length))
            return i + 1;
        if (i + 1 < count && !advance_segment_visit(&cursor, &row))
            return MPD_DASH_INVALID;
    }
    return count;
}

static int32_t plan_recipe_snapshot_track(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_recipe_workspace *recipe, const mpd_dash_compact_run *previous_runs,
    int32_t previous_run_count, bool *reused_runs, prepared_timeline *prepared, bool sequence,
    mpd_dash_recipe_plan *result)
{
    if (reused_runs)
        *reused_runs = false;
    if (!result)
        return MPD_DASH_INVALID;
    *result = (mpd_dash_recipe_plan){0};
    if (!recipe || recipe->run_capacity < 0 || (recipe->run_capacity && !recipe->runs) ||
        recipe->part_capacity < 0 || (recipe->part_capacity && !recipe->parts) || previous_run_count < 0 ||
        (previous_run_count > 0 && (!previous_runs || !reused_runs)))
        return MPD_DASH_INVALID;

    mpd_dash_recipe_plan value = {0};
    mpd_dash_compact_plan timing = {0};
    const mpd_dash_compact_workspace runs = {.runs = recipe->runs, .run_capacity = recipe->run_capacity};
    bool reused = false;
    const template_recipe storage = {recipe, &value, previous_runs, previous_run_count, &reused, sequence};
    int32_t status = plan_snapshot_impl(snapshot, ordinal, options, workspace, NULL, &runs, &timing, &storage,
        NULL, NULL, prepared, NULL, false, &value.track);
    if (status >= 0) {
        value.constant_url = timing.constant_url;
        value.first_number = timing.first_number;
        value.run_count = timing.run_count;
        *result = value;
        if (reused_runs)
            *reused_runs = reused;
    }
    return status;
}

int32_t mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_recipe_workspace *recipe, const mpd_dash_compact_run *previous_runs,
    int32_t previous_run_count, bool *reused_runs, mpd_dash_recipe_plan *result)
{
    const int32_t status = plan_recipe_snapshot_track(snapshot, ordinal, options, workspace, recipe, previous_runs,
        previous_run_count, reused_runs, NULL, false, result);
    if (status < 0)
        return mpd_log_result(MPD_LOG_DASH, status, MPD_LOG_DEBUG, "dash.plan", "DASH track recipe");
    const char *event = reused_runs && *reused_runs ? "Planned DASH track recipe with retained runs" : "Planned DASH track recipe";
    mpd_log_values(MPD_LOG_DEBUG, "dash.plan", event, "track", ordinal, "segments", result->track.segment_count);
    return status;
}

int32_t dash_plan_sequence_recipe(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const mpd_dash_plan_workspace *workspace,
    const mpd_dash_recipe_workspace *recipe, mpd_dash_recipe_plan *result)
{
    return plan_recipe_snapshot_track(snapshot, ordinal, options, workspace, recipe, NULL, 0,
        NULL, NULL, true, result);
}

static inline bool valid_batch(const mpd_dash_snapshot *snapshot, const mpd_dash_track_plan_request *requests,
    int32_t request_count, const mpd_dash_timeline_run *runs, int32_t run_capacity, int32_t *completed)
{
    if (!completed)
        return false;
    *completed = 0;
    return snapshot && request_count >= 0 && (request_count == 0 || requests) &&
        run_capacity >= 0 && (run_capacity == 0 || runs);
}

[[clang::always_inline]] static inline int32_t plan_batch_request(const mpd_dash_snapshot *snapshot,
    const mpd_dash_track_plan_request *request, const mpd_dash_plan_workspace *workspace, prepared_timeline *prepared)
{
    switch (request->mode) {
    case MPD_DASH_PLAN_EXPANDED:
        return plan_snapshot_impl(snapshot, request->ordinal, request->options, workspace,
            request->list, NULL, NULL, NULL, NULL, NULL, prepared, NULL, false, request->expanded_result);
    case MPD_DASH_PLAN_COMPACT:
        return plan_compact_snapshot_track(snapshot, request->ordinal, request->options, workspace,
            request->compact, prepared, request->compact_result);
    case MPD_DASH_PLAN_RECIPE:
        return plan_recipe_snapshot_track(snapshot, request->ordinal, request->options, workspace,
            request->recipe, request->previous_runs, request->previous_run_count,
            request->reused_runs, prepared, false, request->recipe_result);
    default:
        return MPD_DASH_INVALID;
    }
}

[[gnu::noinline]] static int32_t plan_snapshot_track_uncached(const mpd_dash_snapshot *snapshot,
    const mpd_dash_track_plan_request *request, mpd_dash_timeline_run *runs, int32_t run_capacity, int32_t *completed)
{
    const mpd_dash_plan_workspace *workspace = request->workspace;
    mpd_dash_plan_workspace shared;
    if (workspace && !workspace->source_runs) {
        shared = *workspace;
        shared.runs = runs;
        shared.run_capacity = run_capacity;
        workspace = &shared;
    }
    const int32_t status = plan_batch_request(snapshot, request, workspace, NULL);
    if (status < 0)
        return status;
    ++*completed;
    return 0;
}

[[gnu::noinline]] static int32_t plan_snapshot_tracks(const mpd_dash_snapshot *snapshot,
    const mpd_dash_track_plan_request *requests, int32_t request_count,
    mpd_dash_timeline_run *runs, int32_t run_capacity, int32_t *completed, prepared_template *compiled,
    prepared_raw_timeline *raw_timeline)
{
    if (!valid_batch(snapshot, requests, request_count, runs, run_capacity, completed))
        return MPD_DASH_INVALID;

    prepared_timeline cache;
    prepared_timeline *prepared = NULL;
    if (request_count > 1) {
        // The batch's disjoint run scratch survives requests that use other workspaces.
        raw_timeline->timeline = 0;
        cache = (prepared_timeline){.compiled_templates = compiled, .raw_timeline = raw_timeline};
        prepared = &cache;
    }
    for (int32_t i = 0; i < request_count; ++i) {
        const mpd_dash_track_plan_request *request = requests + i;
        const mpd_dash_plan_workspace *workspace = request->workspace;
        mpd_dash_plan_workspace shared;
        if (workspace && !workspace->source_runs) {
            shared = *workspace;
            shared.runs = runs;
            shared.run_capacity = run_capacity;
            workspace = &shared;
        } else if (workspace && prepared) {
            // Validate later requests in order. Only their immutable track shape guides capture.
            const int32_t remaining = request_count - i - 1;
            raw_timeline->next_ordinal = remaining > 0 ? requests[i + 1].ordinal : -1;
            raw_timeline->following_ordinal = remaining > 1 ? requests[i + 2].ordinal : -1;
        }
        const int32_t status = plan_batch_request(snapshot, request, workspace, prepared);
        if (status < 0)
            return status;
        ++*completed;
    }
    return 0;
}

[[gnu::noinline]] static int32_t plan_snapshot_tracks_with_raw_storage(const mpd_dash_snapshot *snapshot,
    const mpd_dash_track_plan_request *requests, int32_t request_count,
    mpd_dash_timeline_run *runs, int32_t run_capacity, int32_t *completed)
{
    prepared_raw_timeline raw_timeline;
    return plan_snapshot_tracks(snapshot, requests, request_count, runs, run_capacity, completed, NULL, &raw_timeline);
}

[[gnu::noinline]] static int32_t plan_snapshot_tracks_with_template_storage(const mpd_dash_snapshot *snapshot,
    const mpd_dash_track_plan_request *requests, int32_t request_count,
    mpd_dash_timeline_run *runs, int32_t run_capacity, int32_t *completed)
{
    prepared_raw_timeline raw_timeline;
    prepared_template compiled[2];
    compiled[0].token = NULL;
    compiled[1].token = NULL;
    return plan_snapshot_tracks(snapshot, requests, request_count, runs, run_capacity, completed, compiled, &raw_timeline);
}

int32_t mpd_dash_plan_snapshot_tracks_utf8(const mpd_dash_snapshot *snapshot,
    const mpd_dash_track_plan_request *requests, int32_t request_count,
    mpd_dash_timeline_run *runs, int32_t run_capacity, int32_t *completed)
{
    if (request_count >= 4)
        [[clang::musttail]] return plan_snapshot_tracks_with_template_storage(snapshot, requests, request_count, runs, run_capacity, completed);
    if (request_count >= 2)
        return plan_snapshot_tracks_with_raw_storage(snapshot, requests, request_count, runs, run_capacity, completed);
    if (!valid_batch(snapshot, requests, request_count, runs, run_capacity, completed))
        return MPD_DASH_INVALID;
    return request_count == 0 ? 0 : plan_snapshot_track_uncached(snapshot, requests, runs, run_capacity, completed);
}

static inline bool read_recipe_request(const mpd_dash_recipe_plan *plan, const mpd_dash_recipe_workspace *saved,
    const uint8_t *stored_urls, mpd_dash_render_request *request)
{
    if (!saved->parts || !stored_url_fits(plan->track.url_bytes, plan->source_offset, plan->source_length) ||
        !stored_url_fits(plan->track.url_bytes, plan->representation_offset, plan->representation_length))
        return false;
    *request = (mpd_dash_render_request){
        .source = plan->source_length ? stored_urls + plan->source_offset : NULL,
        .representation = plan->representation_length ? stored_urls + plan->representation_offset : NULL,
        .parts = saved->parts, .bandwidth = plan->bandwidth,
        .source_length = plan->source_length, .representation_length = plan->representation_length,
        .part_count = plan->part_count
    };
    return true;
}

static bool read_recipe_cycle(const mpd_dash_recipe_plan *plan, const uint8_t *stored_urls, dash_recipe_cycle *cycle)
{
    if (plan->run_count != 0 || plan->track.url_bytes < (int32_t)sizeof *cycle)
        return false;
    __builtin_memcpy(cycle, stored_urls + plan->track.url_bytes - sizeof *cycle, sizeof *cycle);
    if (cycle->period < 2 || cycle->period > dash_cycle_max_period || cycle->reserved || cycle->first_time < 0)
        return false;
    for (int32_t i = 0; i < cycle->period; ++i) {
        if (!cycle->durations[i])
            return false;
    }
    return true;
}

static bool read_cycle_row(const mpd_dash_recipe_plan *plan, const dash_recipe_cycle *cycle, int32_t position,
    mpd_dash_plan_segment *row)
{
    if (position < 0 || position >= plan->track.segment_count ||
        ckd_add(&row->number, plan->first_number, position) ||
        ckd_add(&row->time, cycle->first_time, recipe_cycle_ticks(cycle, position)))
        return false;
    row->duration = cycle->durations[position % cycle->period];
    return true;
}

[[gnu::always_inline]] static inline int32_t write_recipe_segment(const mpd_dash_recipe_plan *plan,
    const mpd_dash_recipe_workspace *saved, const uint8_t *stored_urls, uint8_t *output, int32_t capacity,
    mpd_dash_plan_segment row, mpd_dash_plan_segment *segment)
{
    int32_t length;
    if (plan->part_count == 0) {
        mpd_dash_location location = plan->constant_url;
        if (!stored_url_fits(plan->track.url_bytes, location.offset, location.length))
            return MPD_DASH_INVALID;
        length = location.length;
        if (output && length > capacity)
            return MPD_DASH_CAPACITY;
        if (output && length > 0)
            __builtin_memcpy(output, stored_urls + location.offset, (size_t)length);
    } else {
        mpd_dash_render_request request;
        if (!read_recipe_request(plan, saved, stored_urls, &request))
            return MPD_DASH_INVALID;
        length = output ? dash_render_template(&request, row.number, row.time, output, capacity) :
            dash_measure_template(&request, row.number, row.time);
        if (length < 0)
            return length;
    }

    if (segment) {
        row.resource = (mpd_dash_location){.length = length};
        *segment = row;
    }
    return length;
}

[[gnu::noinline]] static int32_t read_cycle_recipe_segment(const mpd_dash_recipe_plan *plan,
    const mpd_dash_recipe_workspace *saved, const uint8_t *stored_urls, int32_t position,
    uint8_t *output, int32_t capacity, mpd_dash_plan_segment *segment)
{
    dash_recipe_cycle cycle;
    mpd_dash_plan_segment row = {0};
    if (!read_recipe_cycle(plan, stored_urls, &cycle) || !read_cycle_row(plan, &cycle, position, &row))
        return MPD_DASH_INVALID;
    return write_recipe_segment(plan, saved, stored_urls, output, capacity, row, segment);
}

// Align the recipe replay entry, which is called for every emitted segment.
[[gnu::aligned(32)]] int32_t mpd_dash_recipe_segment_utf8(const mpd_dash_recipe_plan *plan,
    const mpd_dash_recipe_workspace *saved, const uint8_t *stored_urls, int32_t position,
    uint8_t *output, int32_t capacity, mpd_dash_plan_segment *segment)
{
    if (!plan || !saved || capacity < 0 || (!output && capacity != 0) ||
        plan->track.url_bytes < 0 || (plan->track.url_bytes && !stored_urls) ||
        plan->part_count < 0 || plan->part_count > saved->part_capacity)
        return MPD_DASH_INVALID;

    mpd_dash_plan_segment row = {0};
    const int32_t status = read_compact_values(plan->track.segment_count, plan->first_number, saved->runs,
        plan->run_count, saved->run_capacity, position, &row, NULL);
    if (status < 0) {
        if (!(plan->flags & MPD_DASH_RECIPE_DURATION_CYCLE))
            return status;
        [[clang::musttail]] return read_cycle_recipe_segment(plan, saved, stored_urls, position, output, capacity,
            segment);
    }
    return write_recipe_segment(plan, saved, stored_urls, output, capacity, row, segment);
}

static inline bool advance_scaled_time_digits(const uint8_t *first, uint8_t *digit, int32_t step)
{
    const int32_t sum = *digit + step;
    if (sum <= '9') {
        *digit = (uint8_t)sum;
        return true;
    }

    uint8_t *carry = digit;
    while (carry > first && carry[-1] == '9')
        --carry;
    // Let the renderer check capacity before changing the output when the field grows.
    if (carry == first)
        return false;
    ++carry[-1];
    while (carry < digit)
        *carry++ = '0';
    *digit = (uint8_t)(sum - 10);
    return true;
}

[[gnu::noinline]] static int32_t visit_scaled_time_recipe_segments(mpd_dash_plan_segment *row,
    const dash_bound_template *bound, int32_t position, int32_t count,
    uint8_t *output, int32_t capacity, int32_t step, int32_t unchanged_digits,
    mpd_dash_segment_visitor visitor, void *context)
{
    // The caller has selected a single run with positive duration.
    const int64_t duration = row->duration;
    int32_t limit = count;
    if (row->number > INT64_MAX - (count - 1))
        limit = (int32_t)(INT64_MAX - row->number) + 1;
    if (row->time + (_BitInt(128))(limit - 1) * duration > INT64_MAX) {
        const uint64_t distance = (uint64_t)INT64_MAX - (uint64_t)row->time;
        limit = (int32_t)(distance / (uint64_t)duration) + 1;
    }

    const int64_t digit_offset = (int64_t)bound->suffix_length + unchanged_digits + 1;
    row->resource = (mpd_dash_location){0};
    int32_t previous_length = 0;
    for (int32_t i = 0;;) {
        int32_t length = previous_length;
        const int64_t digit = length - digit_offset;
        if (row->time < duration || digit < bound->prefix_length ||
            !advance_scaled_time_digits(output + bound->prefix_length, output + digit, step)) {
            length = dash_render_bound_template_reusing_output(
                bound, row->number, row->time, output, capacity, previous_length);
            if (length < 0)
                return length;
            previous_length = length;
        }
        row->resource.length = length;
        if (!visitor(context, position, row, output, length))
            return i + 1;
        // Emit the representable prefix before reporting a later overflow.
        if (++i == limit)
            return limit == count ? count : MPD_DASH_INVALID;

        ++position;
        ++row->number;
        row->time += duration;
    }
}

static inline bool recipe_visit_fits_run(const dash_segment_cursor *cursor,
    const mpd_dash_plan_segment *row, int32_t count, int64_t *last_time)
{
    const int32_t steps = count - 1;
    if (steps >= cursor->run->end - cursor->position || row->number > INT64_MAX - steps)
        return false;

    // Both endpoints bound every intermediate value, including negative durations.
    const _BitInt(128) end = row->time + (_BitInt(128))steps * row->duration;
    if (end < INT64_MIN || end > INT64_MAX)
        return false;
    if (last_time)
        *last_time = (int64_t)end;
    return true;
}

static bool recipe_time_width_stable(const dash_bound_template *bound, uint64_t first,
    uint64_t last, int32_t tail_digits)
{
    uint8_t numeric[19];
    uint8_t *end = numeric + sizeof numeric;
    const int32_t last_width = (int32_t)(end - mpd_write_u64_decimal(end, last));
    if (last_width <= bound->width)
        return bound->width > tail_digits;
    return last_width > tail_digits && end - mpd_write_u64_decimal(end, first) == last_width;
}

[[gnu::noinline]] static int32_t visit_shared_tail_time_recipe(mpd_dash_plan_segment *row,
    const dash_bound_template *bound, int32_t position, int32_t count, uint8_t *output, int32_t capacity,
    uint64_t step, int32_t tail_digits, mpd_dash_segment_visitor visitor, void *context)
{
    const int32_t length = dash_render_bound_template_reusing_output(bound, row->number, row->time, output, capacity, 0);
    if (length < 0)
        return length;

    const int64_t duration = row->duration;
    const uint64_t scale = (uint64_t)duration / step;
    uint64_t high = (uint64_t)row->time / scale;
    uint8_t *high_end = output + length - bound->suffix_length - tail_digits;
    row->resource = (mpd_dash_location){.length = length};
    for (int32_t i = 0;;) {
        if (!visitor(context, position, row, output, length))
            return i + 1;
        if (++i == count)
            return count;

        ++position;
        ++row->number;
        row->time += duration;
        high += step;
        // The remainder stays fixed and the growing high value leaves any leading padding intact.
        mpd_write_u64_decimal(high_end, high);
    }
}

[[clang::always_inline]] static inline bool increment_decimal_recipe_url(const dash_bound_template *bound,
    uint8_t *output, int32_t length)
{
    uint8_t *end = output + length - bound->suffix_length;
    uint8_t *digit = end - 1;
    if (*digit != '9') {
        ++*digit;
        return true;
    }

    const uint8_t *first = output + bound->prefix_length;
    while (digit != first && digit[-1] == '9')
        --digit;
    if (digit == first)
        return false;

    ++digit[-1];
    do {
        *digit++ = '0';
    } while (digit != end);
    return true;
}

[[gnu::noinline]] static int32_t visit_decimal_number_recipe_run(mpd_dash_plan_segment *row,
    const dash_bound_template *bound, int32_t position, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    row->resource = (mpd_dash_location){0};
    int32_t length = 0;
    for (int32_t i = 0;;) {
        if (length == 0 || !increment_decimal_recipe_url(bound, output, length)) {
            length = dash_render_bound_template_reusing_output(bound, row->number, 0, output, capacity, length);
            if (length < 0)
                return length;
            row->resource.length = length;
        }
        if (!visitor(context, position, row, output, length))
            return i + 1;
        if (++i == count)
            return count;

        ++position;
        ++row->number;
        row->time += row->duration;
    }
}

static inline uint8_t next_hex_recipe_digit(uint8_t previous, uint8_t first_letter)
{
    return previous == '9' ? first_letter : previous + 1;
}

static inline bool increment_hex_recipe_url(const uint8_t *first, uint8_t *digit, uint8_t first_letter, uint8_t last_letter)
{
    const uint8_t *end = digit;
    --digit;
    if (*digit != last_letter) {
        *digit = next_hex_recipe_digit(*digit, first_letter);
        return true;
    }

    while (digit != first && digit[-1] == last_letter)
        --digit;
    // Let the renderer check capacity before changing a field that grows.
    if (digit == first)
        return false;

    digit[-1] = next_hex_recipe_digit(digit[-1], first_letter);
    do {
        *digit++ = '0';
    } while (digit != end);
    return true;
}

[[gnu::noinline]] static int32_t visit_hex_number_recipe_run(mpd_dash_plan_segment *row,
    const dash_bound_template *bound, int32_t position, int32_t count, uint8_t *output, int32_t capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    int32_t length = dash_render_bound_template_reusing_output(bound, row->number, 0, output, capacity, 0);
    if (length < 0)
        return length;

    const uint8_t first_letter = bound->kind == DASH_TEMPLATE_HEX_LOWER ? 'a' : 'A';
    const uint8_t last_letter = first_letter + 5;
    const uint8_t *first = output + bound->prefix_length;
    row->resource = (mpd_dash_location){.length = length};
    for (int32_t i = 0;;) {
        if (!visitor(context, position, row, output, length))
            return i + 1;
        if (++i == count)
            return count;

        ++position;
        ++row->number;
        row->time += row->duration;
        if (!increment_hex_recipe_url(first, output + length - bound->suffix_length, first_letter, last_letter)) {
            length = dash_render_bound_template_reusing_output(bound, row->number, 0, output, capacity, length);
            if (length < 0)
                return length;
            row->resource.length = length;
        }
    }
}

[[clang::always_inline]] static inline int32_t visit_hex_number_recipe_segments_impl(dash_segment_cursor *cursor,
    mpd_dash_plan_segment *row, const dash_bound_template *bound, int32_t count,
    uint8_t *output, int32_t capacity, mpd_dash_segment_visitor visitor, void *context, bool within_run)
{
    const uint8_t first_letter = bound->kind == DASH_TEMPLATE_HEX_LOWER ? 'a' : 'A';
    const uint8_t last_letter = first_letter + 5;
    row->resource = (mpd_dash_location){0};
    int32_t length = 0;
    for (int32_t i = 0; i < count; ++i) {
        bool incremented = false;
        // A positive Number has a nonnegative predecessor. Leave the
        // unsigned spelling of negative values to the existing renderer.
        if (length > 0 && row->number > 0) {
            uint8_t *digit = output + length - bound->suffix_length - 1;
            const uint8_t previous = *digit;
            if (previous != last_letter) {
                *digit = next_hex_recipe_digit(previous, first_letter);
                incremented = true;
            }
        }
        if (!incremented) {
            length = dash_render_bound_template_reusing_output(bound, row->number, 0, output, capacity, length);
            if (length < 0)
                return length;
            row->resource.length = length;
        }
        if (!visitor(context, cursor->position, row, output, length))
            return i + 1;
        if (i + 1 < count) {
            if (within_run) {
                ++cursor->position;
                ++row->number;
                row->time += row->duration;
            } else if (!advance_segment_visit(cursor, row)) {
                return MPD_DASH_INVALID;
            }
        }
    }
    return count;
}

[[gnu::noinline]] static int32_t visit_hex_number_recipe_segments(dash_segment_cursor *cursor,
    mpd_dash_plan_segment *row, const dash_bound_template *bound, int32_t count,
    uint8_t *output, int32_t capacity, mpd_dash_segment_visitor visitor, void *context)
{
    if (recipe_visit_fits_run(cursor, row, count, NULL)) {
        if (row->number >= 0)
            return visit_hex_number_recipe_run(row, bound, cursor->position, count, output, capacity, visitor, context);
        return visit_hex_number_recipe_segments_impl(cursor, row, bound, count, output, capacity,
            visitor, context, true);
    }
    return visit_hex_number_recipe_segments_impl(cursor, row, bound, count, output, capacity, visitor, context, false);
}

[[gnu::noinline]] static int32_t visit_recipe_lengths(const mpd_dash_render_request *request,
    dash_segment_cursor *cursor, mpd_dash_plan_segment *row, int32_t count,
    mpd_dash_segment_visitor visitor, void *context)
{
    dash_measured_template measured;
    const bool bound = count >= minimum_bound_segments && dash_bind_template_length(request, &measured);
    row->resource = (mpd_dash_location){0};
    for (int32_t i = 0; i < count; ++i) {
        const int32_t length = bound ? dash_measure_bound_template(&measured, row->number, row->time) :
            dash_measure_template(request, row->number, row->time);
        if (length < 0)
            return length;
        row->resource.length = length;
        if (!visitor(context, cursor->position, row, NULL, length))
            return i + 1;
        if (i + 1 < count && !advance_segment_visit(cursor, row))
            return MPD_DASH_INVALID;
    }
    return count;
}

[[gnu::noinline]] static int32_t visit_cycle_recipe(const mpd_dash_recipe_plan *plan,
    const mpd_dash_recipe_workspace *saved, const uint8_t *stored_urls, int32_t first, int32_t count,
    uint8_t *output, int32_t capacity, uint8_t *scratch, int32_t scratch_capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    dash_recipe_cycle cycle;
    mpd_dash_plan_segment row, last;
    if (!read_recipe_cycle(plan, stored_urls, &cycle) || !read_cycle_row(plan, &cycle, first, &row) ||
        !read_cycle_row(plan, &cycle, first + count - 1, &last))
        return MPD_DASH_INVALID;

    const bool variable = plan->part_count > 0;
    mpd_dash_render_request request;
    dash_bound_template bound;
    bool bound_ready = false;
    int32_t length = 0;
    if (variable) {
        if (!read_recipe_request(plan, saved, stored_urls, &request))
            return MPD_DASH_INVALID;
        bound_ready = output && scratch && scratch_capacity > 0 && count >= minimum_bound_segments &&
            dash_bind_single_template(&request, scratch, scratch_capacity, &bound);
    } else {
        const mpd_dash_location location = plan->constant_url;
        if (!stored_url_fits(plan->track.url_bytes, location.offset, location.length))
            return MPD_DASH_INVALID;
        length = location.length;
        if (output && length > capacity)
            return MPD_DASH_CAPACITY;
        if (output && length > 0)
            __builtin_memcpy(output, stored_urls + location.offset, (size_t)length);
    }

    int32_t phase = first % cycle.period;
    for (int32_t i = 0;;) {
        if (variable) {
            length = !output ? dash_measure_template(&request, row.number, row.time) :
                bound_ready ? dash_render_bound_template_reusing_output(&bound, row.number, row.time, output,
                    capacity, length) : dash_render_template(&request, row.number, row.time, output, capacity);
            if (length < 0)
                return length;
        }
        row.resource = (mpd_dash_location){.length = length};
        const int32_t position = first + i;
        ++i;
        if (!visitor(context, position, &row, output, length) || i == count)
            return i;
        // The last position proved that the intervening additions fit.
        ++row.number;
        row.time += row.duration;
        if (++phase == cycle.period)
            phase = 0;
        row.duration = cycle.durations[phase];
    }
}

int32_t mpd_dash_visit_recipe_segments_utf8(const mpd_dash_recipe_plan *plan,
    const mpd_dash_recipe_workspace *saved, const uint8_t *stored_urls, int32_t first, int32_t count,
    uint8_t *output, int32_t capacity, uint8_t *scratch, int32_t scratch_capacity,
    mpd_dash_segment_visitor visitor, void *context)
{
    if (!plan || !saved || !visitor || !visit_range_fits(first, count, plan->track.segment_count) ||
        capacity < 0 || (!output && capacity != 0) || scratch_capacity < 0 || (!scratch && scratch_capacity != 0) ||
        plan->track.url_bytes < 0 || (plan->track.url_bytes > 0 && !stored_urls) ||
        plan->part_count < 0 || plan->part_count > saved->part_capacity)
        return MPD_DASH_INVALID;
    if (count == 0)
        return 0;
    if (plan->flags & MPD_DASH_RECIPE_DURATION_CYCLE)
        return visit_cycle_recipe(plan, saved, stored_urls, first, count, output, capacity, scratch,
            scratch_capacity, visitor, context);

    mpd_dash_plan_segment row;
    dash_segment_cursor cursor;
    if (!begin_segment_visit(&cursor, plan->track.segment_count, plan->first_number, saved->runs,
        plan->run_count, saved->run_capacity, first, &row))
        return MPD_DASH_INVALID;

    const bool variable = plan->part_count > 0;
    int32_t fixed_length = 0;
    mpd_dash_render_request request;
    dash_bound_template bound;
    bool bound_ready = false;
    if (variable) {
        if (!read_recipe_request(plan, saved, stored_urls, &request))
            return MPD_DASH_INVALID;
        if (!output)
            return visit_recipe_lengths(&request, &cursor, &row, count, visitor, context);
        bound_ready = scratch && scratch_capacity > 0 && count >= minimum_bound_segments &&
            dash_bind_single_template(&request, scratch, scratch_capacity, &bound);
    } else {
        const mpd_dash_location location = plan->constant_url;
        if (!stored_url_fits(plan->track.url_bytes, location.offset, location.length))
            return MPD_DASH_INVALID;
        fixed_length = location.length;
        if (output && fixed_length > capacity)
            return MPD_DASH_CAPACITY;
        if (output && fixed_length > 0)
            __builtin_memcpy(output, stored_urls + location.offset, (size_t)fixed_length);
    }

    // Number advances across runs. Time advances by one inside a duration-one run.
    const int64_t *incrementing_value = NULL;
    if (bound_ready && output) {
        if (bound.kind == DASH_TEMPLATE_NUMBER) {
            if (row.number >= 0 && recipe_visit_fits_run(&cursor, &row, count, NULL))
                return visit_decimal_number_recipe_run(&row, &bound, first, count, output, capacity, visitor, context);
            incrementing_value = &row.number;
        } else if (bound.kind == DASH_TEMPLATE_TIME && row.duration == 1 &&
            count <= cursor.run->end - first)
            incrementing_value = &row.time;
        else if (bound.kind == DASH_TEMPLATE_TIME && row.duration > 1 &&
            count <= cursor.run->end - first) {
            uint64_t step = (uint64_t)row.duration;
            int32_t unchanged_digits = 0;
            while (step % 10 == 0) {
                step /= 10;
                ++unchanged_digits;
            }
            if (step < 10)
                return visit_scaled_time_recipe_segments(&row, &bound, first, count, output, capacity,
                    (int32_t)step, unchanged_digits, visitor, context);
            int64_t last_time;
            if (count > 1 && unchanged_digits >= 2 && row.time >= 0 &&
                recipe_visit_fits_run(&cursor, &row, count, &last_time) &&
                recipe_time_width_stable(&bound, (uint64_t)row.time, (uint64_t)last_time, unchanged_digits))
                return visit_shared_tail_time_recipe(&row, &bound, first, count, output, capacity,
                    step, unchanged_digits, visitor, context);
        } else if (bound.kind == DASH_TEMPLATE_HEX_LOWER || bound.kind == DASH_TEMPLATE_HEX_UPPER) {
            return visit_hex_number_recipe_segments(&cursor, &row, &bound, count, output, capacity,
                visitor, context);
        }
    }
    row.resource = (mpd_dash_location){.length = fixed_length};
    int32_t previous_length = 0;
    for (int32_t i = 0; i < count; ++i) {
        if (variable) {
            bool incremented = false;
            if (incrementing_value && previous_length > 0 && *incrementing_value > 0)
                incremented = increment_decimal_recipe_url(&bound, output, previous_length);
            if (!incremented) {
                const int64_t time = row.time;
                int32_t length = bound_ready ? dash_render_bound_template_reusing_output(
                    &bound, row.number, time, output, capacity, previous_length) :
                    dash_render_template(&request, row.number, time, output, capacity);
                if (length < 0)
                    return length;
                previous_length = length;
                row.resource.length = length;
            }
        }
        if (!visitor(context, cursor.position, &row, output, row.resource.length))
            return i + 1;
        if (i + 1 < count && !advance_segment_visit(&cursor, &row))
            return MPD_DASH_INVALID;
    }
    return count;
}
