#include "../mpd-dash-plan.h"
#include "../mpd-bytes.h"
#include "../mpd-decimal-integer.h"
#include "../mpd-utf8.h"
#include "dash-live-internal.h"
#include "dash-plan-internal.h"

#include <stdckdint.h>

static_assert(sizeof(mpd_dash_addressing) == 20, "DASH addressing selection ABI");

bool dash_xml_uses_url_parameter_scheme(dash_xml_view view, int32_t descriptor)
{
    static const char scheme[] = "urn:mpeg:dash:urlparam:2014";
    enum { width = sizeof(scheme) - 1, xml_attribute = 1 };
    for (int32_t attr = descriptor + 1; attr < view.token_count && view.tokens[attr].kind == MPD_XML_ATTRIBUTE; ++attr) {
        if (view.names[attr].namespace_id != 0 || !dash_xml_name_is(view, attr, "schemeIdUri", 11))
            continue;
        const mpd_xml_token *token = view.tokens + attr;
        if (token->length < width || token->offset < 0 || token->offset > view.text_length - token->length)
            return false;
        const uint8_t *value = view.text + token->offset;
        int32_t length = token->length;
        while (length && mpd_xml_space(*value)) {
            ++value;
            --length;
        }
        while (length && mpd_xml_space(value[length - 1]))
            --length;
        if (length == width)
            return mpd_bytes_equal(value, (const uint8_t *)scheme, width);
        if (length < width)
            return false;

        int32_t matched = 0;
        for (int32_t position = 0; position < length;) {
            const int32_t scalar = mpd_next_dash_xml_scalar_utf8(value, length, &position, xml_attribute);
            if (mpd_xml_space((uint32_t)scalar) && (matched == 0 || matched == width))
                continue;
            if (matched == width || scalar != (uint8_t)scheme[matched])
                return false;
            ++matched;
        }
        return matched == width;
    }
    return false;
}

bool dash_track_requires_url_parameters(dash_xml_view view, int32_t root, mpd_dash_track track)
{
    const int32_t scopes[] = {root, track.adaptation, track.representation};
    for (size_t i = 0; i < sizeof scopes / sizeof *scopes; ++i) {
        const int32_t parent = scopes[i];
        if (parent == 0 && i != 0)
            continue;
        const int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, parent);
        for (int32_t child = parent + 1; child >= 0 && child < end;
            child = dash_xml_next_child(view.tokens, view.names, child, end)) {
            if (dash_xml_matches_kind(view, child, MPD_DASH_ESSENTIALPROPERTY) &&
                dash_xml_uses_url_parameter_scheme(view, child))
                return true;
        }
    }
    return false;
}

static bool scan_sources(dash_xml_view view, int32_t scope, bool want_representation, dash_address_sources *result,
    int32_t *first_base_url)
{
    if (scope == 0)
        return true;

    int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, scope);
    if (end < 0)
        return false;

    for (int32_t child = scope + 1; child < end;) {
        switch (dash_xml_element_kind(view, child)) {
        case MPD_DASH_SEGMENTTEMPLATE:
            if (dash_xml_resolve_to_zero(view, child))
                break;
            result->template_element = child;
            if (first_base_url && *first_base_url == 0)
                *first_base_url = dash_xml_find_child_in(view, child, end, MPD_DASH_BASEURL, 0);
            return true;
        case MPD_DASH_SEGMENTLIST:
            if (result->list == 0 && !dash_xml_resolve_to_zero(view, child))
                result->list = child;
            break;
        case MPD_DASH_SEGMENTBASE:
            if (result->base == 0 && !dash_xml_resolve_to_zero(view, child))
                result->base = child;
            break;
        case MPD_DASH_REPRESENTATION:
            if (want_representation && result->first_representation == 0 && !dash_xml_resolve_to_zero(view, child))
                result->first_representation = child;
            break;
        case MPD_DASH_BASEURL:
            if (first_base_url && *first_base_url == 0 && !dash_xml_resolve_to_zero(view, child))
                *first_base_url = child;
            break;
        default:
            break;
        }

        child = dash_xml_next_child(view.tokens, view.names, child, end);
        if (child < 0)
            return false;
    }

    return true;
}

static int descriptor_scheme_matches(dash_xml_view view, int32_t attribute)
{
    static const char scheme[] = "http://dashif.org/guidelines/last-segment-number";
    enum { scheme_length = sizeof scheme - 1 };

    int32_t offset = view.tokens[attribute].offset;
    int32_t length = view.tokens[attribute].length;
    if (length < scheme_length || offset < 0 || offset > view.text_length - length)
        return 0;

    uint8_t decoded[scheme_length];
    const uint8_t *value = view.text + offset;
    if (length != scheme_length) {
        if (mpd_decode_dash_xml_value_utf8(value, length, decoded, scheme_length, 1) != scheme_length)
            return 0;
        value = decoded;
    }

    for (int32_t i = 0; i < scheme_length; ++i) {
        unsigned ch = value[i];
        if (ch - 'A' <= 'Z' - 'A')
            ch += 'a' - 'A';
        if (ch != (unsigned)scheme[i])
            return 0;
    }

    return 1;
}

static int number_space(uint8_t value)
{
    return value == ' ' || (value >= '\t' && value <= '\r');
}

static int32_t parse_last_segment_number(const uint8_t *value, int32_t length)
{
    int32_t first = 0;
    while (first < length && number_space(value[first]))
        ++first;
    while (length > first && number_space(value[length - 1]))
        --length;

    if (first < length && value[first] == '+')
        ++first;

    uint64_t number = 0;
    for (int32_t i = first; i < length; ++i) {
        uint32_t digit = (unsigned)value[i] - '0';
        if (digit > 9 || number > ((uint64_t)INT64_MAX - digit) / 10u)
            return 0;

        number = number * 10u + digit;
    }

    return number > INT32_MAX ? INT32_MAX : (int32_t)number;
}

static int32_t read_last_segment_number(dash_xml_view view, int32_t adaptation, mpd_dash_addressing *result)
{
    int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, adaptation);
    if (end < 0)
        return -1;

    for (int32_t child = adaptation + 1; child < end;) {
        if (dash_xml_matches_kind(view, child, MPD_DASH_SUPPLEMENTALPROPERTY)) {
            int32_t scheme = 0;
            int32_t value = 0;
            for (int32_t a = child + 1; a < view.token_count && view.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
                if (view.names[a].namespace_id != 0)
                    continue;

                if (dash_xml_name_is(view, a, "schemeIdUri", 11))
                    scheme = a;
                else if (dash_xml_name_is(view, a, "value", 5))
                    value = a;
            }

            if (scheme > 0 && descriptor_scheme_matches(view, scheme)) {
                if (value == 0)
                    return 0;

                int32_t offset = view.tokens[value].offset;
                int32_t length = view.tokens[value].length;
                if (offset < 0 || length < 0 || offset > view.text_length - length)
                    return -1;

                const uint8_t *source = view.text + offset;
                result->last_segment_number = parse_last_segment_number(source, length);
                if (result->last_segment_number != 0)
                    return 0;

                for (int32_t i = 0; i < length; ++i) {
                    if (source[i] != '&')
                        continue;

                    uint8_t decoded[64];
                    int32_t decoded_count = mpd_decode_dash_xml_value_utf8(source, length, decoded, 64, 1);
                    if (decoded_count == -2)
                        result->last_segment_element = child;
                    else if (decoded_count >= 0)
                        result->last_segment_number = parse_last_segment_number(decoded, decoded_count);
                    else
                        return -1;

                    break;
                }
                return 0;
            }
        }

        child = dash_xml_next_child(view.tokens, view.names, child, end);
        if (child < 0)
            return -1;
    }

    return 0;
}

[[gnu::always_inline]] static inline int32_t select_track_addressing(dash_xml_view view, mpd_dash_track track, int32_t *first_base_urls,
    dash_addressing_cache *cache, uint32_t adaptation_flags, mpd_dash_addressing *result)
{
    if (track.period <= 0 || track.adaptation <= 0 || track.representation < 0)
        return -1;

    dash_address_sources rep = {0};
    dash_address_sources set = {0};
    dash_address_sources per = {0};
    if (!scan_sources(view, track.representation, false, &rep, first_base_urls ? first_base_urls + 2 : NULL))
        return -1;

    if (cache && cache->with_base_urls != (first_base_urls != NULL)) {
        cache->with_base_urls = first_base_urls != NULL;
        cache->adaptation = cache->period = 0;
    }
    if (cache && cache->adaptation == track.adaptation) {
        set = cache->adaptation_sources;
        if (first_base_urls)
            first_base_urls[1] = cache->adaptation_base;
    } else {
        int32_t *adaptation_base = first_base_urls && !(adaptation_flags & no_adaptation_base_tag)
            ? first_base_urls + 1 : NULL;
        if (!scan_sources(view, track.adaptation, true, &set, adaptation_base))
            return -1;
        if (cache) {
            cache->adaptation = track.adaptation;
            cache->adaptation_sources = set;
            cache->adaptation_base = first_base_urls ? first_base_urls[1] : 0;
        }
    }
    if (set.template_element == 0) {
        if (cache && cache->period == track.period) {
            per = cache->period_sources;
            if (first_base_urls)
                first_base_urls[0] = cache->period_base;
        } else {
            if (!scan_sources(view, track.period, false, &per, first_base_urls))
                return -1;
            if (cache) {
                cache->period = track.period;
                cache->period_sources = per;
                cache->period_base = first_base_urls ? first_base_urls[0] : 0;
            }
        }
    } else if (first_base_urls) {
        if (cache && cache->base_period == track.period) {
            first_base_urls[0] = cache->default_period_base;
        } else {
            first_base_urls[0] = dash_xml_find_child(view, track.period, MPD_DASH_BASEURL);
            if (cache && first_base_urls[0] >= 0) {
                cache->base_period = track.period;
                cache->default_period_base = first_base_urls[0];
            }
        }
    }

    int32_t fallback_template = set.template_element != 0 ? set.template_element : per.template_element;
    if (rep.template_element != 0 || fallback_template != 0) {
        *result = (mpd_dash_addressing){MPD_DASH_ADDRESS_TEMPLATE, rep.template_element, fallback_template, 0, 0};
        if (adaptation_flags & no_adaptation_property_tag)
            return 0;
        if (cache && cache->property_adaptation == track.adaptation) {
            result->last_segment_number = cache->last_segment_number;
            result->last_segment_element = cache->last_segment_element;
            return 0;
        }
        const int32_t status = read_last_segment_number(view, track.adaptation, result);
        if (status == 0 && cache) {
            cache->property_adaptation = track.adaptation;
            cache->last_segment_number = result->last_segment_number;
            cache->last_segment_element = result->last_segment_element;
        }
        return status;
    }

    int32_t list = rep.list != 0 ? rep.list : set.list;
    if (list == 0)
        list = per.list;
    if (list != 0) {
        *result = (mpd_dash_addressing){MPD_DASH_ADDRESS_LIST, list, 0, 0, 0};
        return 0;
    }

    int32_t base = rep.base != 0 ? rep.base : set.base;
    const int32_t first_representation = set.first_representation;
    if (base == 0 && first_representation != 0 && first_representation != track.representation) {
        if (cache && cache->inherited_base_parent == first_representation) {
            base = cache->inherited_base;
        } else {
            base = dash_xml_find_child(view, first_representation, MPD_DASH_SEGMENTBASE);
            if (cache && base >= 0) {
                cache->inherited_base_parent = first_representation;
                cache->inherited_base = base;
            }
        }
    }
    if (base == 0)
        base = per.base;
    if (base < 0)
        return -1;

    if (base > 0) {
        int32_t index = dash_xml_find_child(view, base, MPD_DASH_REPRESENTATIONINDEX);
        if (index < 0)
            return -1;

        *result = (mpd_dash_addressing){MPD_DASH_ADDRESS_BASE, base, index, 0, 0};
        return 0;
    }

    *result = (mpd_dash_addressing){MPD_DASH_ADDRESS_SINGLE, 0, 0, 0, 0};
    return 0;
}

int32_t dash_select_track_addressing(dash_xml_view view, mpd_dash_track track, int32_t *first_base_urls,
    uint32_t adaptation_flags, mpd_dash_addressing *result)
{
    return select_track_addressing(view, track, first_base_urls, NULL, adaptation_flags, result);
}

int32_t mpd_dash_select_addressing_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t period, int32_t adaptation,
    int32_t representation, mpd_dash_addressing *result)
{
    if (!text || text_length < 0 || !tokens || !names || token_count <= 0 || !result)
        return -1;
    const dash_xml_view view = {text, tokens, names, text_length, token_count};
    return select_track_addressing(view, (mpd_dash_track){period, adaptation, representation, 0}, NULL, NULL, 0, result);
}

static int duration_digit(uint8_t value)
{
    return (unsigned)value - '0' <= 9;
}

int32_t mpd_dash_parse_duration_utf8(const uint8_t *value, int32_t length, int64_t *ticks)
{
    if (!value || length <= 0 || !ticks)
        return 0;

    const uint8_t *end = value + length;
    mpd_trim_utf8(&value, &end);
    length = (int32_t)(end - value);
    int64_t seconds_only;
    // Nine decimal digits fit the general parser's per-unit bound.
    if (length >= 4 && length <= 12 && value[0] == 'P' && value[1] == 'T' && end[-1] == 'S' &&
        mpd_read_short_decimal(value + 2, end - 1, &seconds_only)) {
        *ticks = seconds_only * INT64_C(10000000);
        return 1;
    }
    int32_t cursor = 0;

    int negative = cursor < length && value[cursor] == '-';
    cursor += negative;
    if (cursor >= length || value[cursor++] != 'P')
        return 0;

    enum { YEARS, MONTHS, DAYS, HOURS, MINUTES, SECONDS, PART_COUNT };
    uint32_t parts[PART_COUNT] = {0};
    uint32_t fraction = 0;
    int previous = -1;
    int time = 0;
    while (cursor < length) {
        if (value[cursor] == 'T') {
            if (time || ++cursor == length)
                return 0;
            time = 1;
        }

        int32_t first_digit = cursor;
        uint32_t amount = 0;
        while (cursor < length && duration_digit(value[cursor])) {
            uint32_t digit = value[cursor++] - '0';
            if (amount > (INT32_MAX - digit) / 10u)
                return 0;
            amount = amount * 10u + digit;
        }

        if (cursor == length)
            return 0;
        int has_digits = cursor != first_digit;
        uint8_t unit = value[cursor++];
        if (time && unit == '.') {
            int digits = 0;
            while (cursor < length && duration_digit(value[cursor])) {
                if (digits < 7) {
                    fraction = fraction * 10u + (uint32_t)(value[cursor] - '0');
                    ++digits;
                }
                ++cursor;
            }

            while (digits++ < 7)
                fraction *= 10u;

            if (cursor == length || value[cursor++] != 'S')
                return 0;
            has_digits = 1;
            unit = 'S';
        }

        if (!has_digits)
            return 0;

        int part;
        switch (unit) {
        case 'Y': part = YEARS; break;
        case 'M': part = time ? MINUTES : MONTHS; break;
        case 'D': part = DAYS; break;
        case 'H': part = HOURS; break;
        case 'S': part = SECONDS; break;
        default: return 0;
        }

        if (part <= previous || time != (part >= HOURS))
            return 0;
        previous = part;
        parts[part] = amount;
    }

    if (previous < 0)
        return 0;

    // XML duration conversion treats twelve months as a year, truncating fractional ticks.
    uint64_t days = ((uint64_t)parts[YEARS] + parts[MONTHS] / 12u) * 365u +
        (parts[MONTHS] % 12u) * 30u + parts[DAYS];
    uint64_t seconds = ((days * 24u + parts[HOURS]) * 60u + parts[MINUTES]) * 60u + parts[SECONDS];
    uint64_t limit = (uint64_t)INT64_MAX + (unsigned)negative;
    const uint64_t ticks_per_second = UINT64_C(10000000);
    if (seconds > (limit - fraction) / ticks_per_second)
        return 0;

    uint64_t magnitude = seconds * ticks_per_second + fraction;
    *ticks = negative ? (magnitude == limit ? INT64_MIN : -(int64_t)magnitude) : (int64_t)magnitude;
    return 1;
}

typedef struct {
    uint8_t *scratch;
    int32_t capacity;
    int32_t *required;
    bool *over_start_capacity;
    bool *decoded_value;
} duration_scratch;

typedef enum {
    period_start_name = sizeof("start") - 1,
    period_duration_name = sizeof("duration") - 1,
    mpd_duration_name = sizeof("mediaPresentationDuration") - 1
} duration_name;

static bool matching_duration_name(dash_xml_view view, int32_t attribute, duration_name name)
{
    const mpd_xml_resolved *resolved = view.names + attribute;
    if (resolved->namespace_id != 0 || resolved->local_length != (int32_t)name ||
        resolved->local_offset < 0 || resolved->local_offset > view.text_length - (int32_t)name)
        return false;

    const uint8_t *local = view.text + resolved->local_offset;
    if (name == period_start_name)
        return mpd_bytes_equal(local, (const uint8_t *)"start", period_start_name);
    if (name == period_duration_name)
        return mpd_bytes_equal(local, (const uint8_t *)"duration", period_duration_name);
    return mpd_bytes_equal(local, (const uint8_t *)"mediaPresentationDuration", mpd_duration_name);
}

static int32_t read_duration(dash_xml_view view, int32_t element, duration_name name,
    duration_scratch scratch, int64_t *ticks)
{
    for (int32_t a = element + 1; a < view.token_count && view.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
        if (!matching_duration_name(view, a, name))
            continue;

        int32_t offset = view.tokens[a].offset;
        int32_t length = view.tokens[a].length;
        if (offset < 0 || length < 0 || offset > view.text_length - length)
            return -1;

        const uint8_t *value = view.text + offset;
        if (mpd_dash_parse_duration_utf8(value, length, ticks))
            return 1;

        for (int32_t i = 0; i < length; ++i) {
            if (value[i] != '&')
                continue;

            if (scratch.decoded_value)
                *scratch.decoded_value = true;
            int32_t decoded = mpd_decode_dash_xml_value_utf8(value, length, scratch.scratch, scratch.capacity, 1);
            if (decoded == -2)
                *scratch.required = length;

            if (decoded > DASH_PERIOD_START_SCRATCH && scratch.over_start_capacity)
                *scratch.over_start_capacity = true;
            return decoded < 0 ? decoded : mpd_dash_parse_duration_utf8(scratch.scratch, decoded, ticks);
        }
        return 0;
    }

    return 0;
}

static int32_t next_period(dash_xml_view view, int32_t child, int32_t end)
{
    return dash_xml_find_child_in(view, child, end, MPD_DASH_PERIOD, 0);
}

static int32_t following_period(dash_xml_view view, int32_t child, int32_t end)
{
    int32_t next = dash_xml_next_child(view.tokens, view.names, child, end);
    return next < 0 ? next : next_period(view, next, end);
}

[[gnu::always_inline]] static inline int32_t scan_period_prefix(dash_xml_view view, int32_t root, int32_t end, int32_t selected,
    duration_scratch scratch, int32_t *successor, int64_t *ticks, dash_period_scan *scan)
{
    int64_t start = 0;
    bool known = true;
    const bool check_start_capacity = scratch.over_start_capacity != NULL;
    int32_t child;
    if (scan && scan->period > 0 && scan->period <= selected && scan->scratch_capacity == scratch.capacity &&
        scan->check_start_capacity == check_start_capacity) {
        child = scan->period;
        start = scan->start;
        known = scan->known;
        if (check_start_capacity)
            *scratch.over_start_capacity = scan->over_start_capacity;
    } else {
        child = next_period(view, root + 1, end);
    }
    while (child > 0 && (successor || child <= selected)) {
        // Save the state before this period so a later request can resume here.
        if (child == selected && scan) {
            scan->start = start;
            scan->period = child;
            scan->scratch_capacity = scratch.capacity;
            scan->known = known;
            scan->over_start_capacity = check_start_capacity && *scratch.over_start_capacity;
            scan->check_start_capacity = check_start_capacity;
        }
        int32_t status = read_duration(view, child, period_start_name, scratch, &start);
        if (status < 0)
            return status;
        if (status > 0)
            known = true;

        // Duration resolution validates the next sibling before reading a preceding duration.
        int32_t next = 0;
        if (successor) {
            next = following_period(view, child, end);
            if (next < 0)
                return next;
        }
        if (child == selected) {
            if (successor)
                *successor = next;
            if (known)
                *ticks = start;
            return known ? 1 : 0;
        }

        int64_t duration = 0;
        status = read_duration(view, child, period_duration_name, scratch, &duration);
        if (status < 0)
            return status;
        int64_t after;
        known = known && status > 0 && !ckd_add(&after, start, duration);
        if (known)
            start = after;
        child = successor ? next : following_period(view, child, end);
    }
    return MPD_DASH_INVALID;
}

static int32_t scan_period_start(dash_xml_view view, int32_t root, int32_t end, int32_t selected,
    duration_scratch scratch, int32_t *successor, int64_t *ticks)
{
    return scan_period_prefix(view, root, end, selected, scratch, successor, ticks, NULL);
}

[[gnu::always_inline]] static inline int32_t resolve_period_timing(dash_xml_view view, int32_t root, int32_t selected,
    uint8_t *scratch, int32_t scratch_capacity, int32_t *scratch_required, int64_t *ticks,
    dash_period_start *period_start, dash_period_scan *scan)
{
    int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, root);
    if (end < 0 || selected <= root || selected >= end ||
        dash_xml_content_end(view.tokens, view.names, view.token_count, selected) < 0)
        return MPD_DASH_INVALID;

    *scratch_required = 0;
    duration_scratch decoding = {scratch, scratch_capacity, scratch_required, NULL, NULL};
    int32_t declared = read_duration(view, selected, period_duration_name, decoding, ticks);
    if (declared != 0)
        return declared;

    int64_t mpd_duration = 0;
    int32_t have_mpd_duration;
    if (scan && scan->mpd_duration_cached) {
        mpd_duration = scan->mpd_duration;
        have_mpd_duration = scan->mpd_duration_status;
    } else {
        bool decoded = false;
        if (scan)
            decoding.decoded_value = &decoded;
        have_mpd_duration = read_duration(view, root, mpd_duration_name, decoding, &mpd_duration);
        decoding.decoded_value = NULL;
        // Entity decoding can write to the current request's scratch.
        if (scan && !decoded && have_mpd_duration >= 0) {
            scan->mpd_duration = mpd_duration;
            scan->mpd_duration_status = have_mpd_duration;
            scan->mpd_duration_cached = true;
        }
    }
    if (have_mpd_duration < 0)
        return have_mpd_duration;

    bool over_start_capacity = false;
    if (period_start && scratch_capacity > DASH_PERIOD_START_SCRATCH)
        decoding.over_start_capacity = &over_start_capacity;
    int32_t successor;
    int64_t start = 0;
    const int32_t has_start = scan
        ? scan_period_prefix(view, root, end, selected, decoding, &successor, &start, scan)
        : scan_period_start(view, root, end, selected, decoding, &successor, &start);
    if (has_start < 0)
        return has_start;
    if (period_start)
        *period_start = (dash_period_start){start, over_start_capacity ? MPD_DASH_CAPACITY : has_start};

    decoding.over_start_capacity = NULL;
    int64_t boundary = mpd_duration;
    int32_t has_boundary = have_mpd_duration;
    if (successor > 0) {
        if (scan && scan->successor == successor) {
            boundary = scan->successor_start;
            has_boundary = scan->successor_start_status;
        } else {
            bool decoded = false;
            if (scan)
                decoding.decoded_value = &decoded;
            has_boundary = read_duration(view, successor, period_start_name, decoding, &boundary);
            if (scan && !decoded && has_boundary >= 0) {
                scan->successor = successor;
                scan->successor_start = boundary;
                scan->successor_start_status = has_boundary;
            }
        }
    }
    if (has_boundary < 0)
        return has_boundary;

    int64_t remaining;
    if (has_start > 0 && has_boundary && boundary >= start && !ckd_sub(&remaining, boundary, start)) {
        *ticks = remaining;
        return 1;
    }
    if (have_mpd_duration)
        *ticks = mpd_duration;
    return have_mpd_duration;
}

int32_t dash_resolve_period_timing(dash_xml_view view, int32_t root, int32_t selected,
    uint8_t *scratch, int32_t scratch_capacity, int32_t *scratch_required, int64_t *ticks,
    dash_period_start *period_start)
{
    return resolve_period_timing(view, root, selected, scratch, scratch_capacity, scratch_required, ticks,
        period_start, NULL);
}

int32_t mpd_dash_resolve_period_duration_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t root, int32_t selected,
    uint8_t *scratch, int32_t scratch_capacity, int32_t *scratch_required, int64_t *ticks)
{
    if (!text || text_length < 0 || !tokens || !names || token_count <= 0 ||
        !scratch_required || !ticks || scratch_capacity < 0 || (scratch_capacity > 0 && !scratch))
        return MPD_DASH_INVALID;

    dash_xml_view view = {text, tokens, names, text_length, token_count};
    return dash_resolve_period_timing(view, root, selected, scratch, scratch_capacity, scratch_required, ticks, NULL);
}

[[gnu::always_inline]] static inline int32_t read_period_start(const mpd_dash_document *document, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t period, int64_t *result, dash_period_scan *scan)
{
    if (!document || !document->source || document->source_length <= 0 || !tokens || !names || !result ||
        period <= document->root || period >= document->token_count)
        return MPD_DASH_INVALID;

    dash_xml_view view = {document->source, tokens, names, document->source_length, document->token_count};
    int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, document->root);
    if (end < 0 || period >= end || dash_xml_element_kind(view, period) != MPD_DASH_PERIOD)
        return MPD_DASH_INVALID;

    uint8_t bytes[DASH_PERIOD_START_SCRATCH];
    int32_t required = 0;
    duration_scratch scratch = {bytes, sizeof bytes, &required, NULL, NULL};
    return scan
        ? scan_period_prefix(view, document->root, end, period, scratch, NULL, result, scan)
        : scan_period_start(view, document->root, end, period, scratch, NULL, result);
}

int32_t mpd_dash_read_period_start_utf8(const mpd_dash_document *document, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t period, int64_t *result)
{
    return read_period_start(document, tokens, names, period, result, NULL);
}

int32_t dash_select_track_addressing_cached(dash_xml_view view, mpd_dash_track track, int32_t *first_base_urls,
    dash_addressing_cache *cache, uint32_t adaptation_flags, mpd_dash_addressing *result)
{
    return select_track_addressing(view, track, first_base_urls, cache, adaptation_flags, result);
}

int32_t dash_resolve_period_timing_cached(dash_xml_view view, int32_t root, int32_t selected,
    uint8_t *scratch, int32_t scratch_capacity, int32_t *scratch_required, int64_t *ticks,
    dash_period_start *period_start, dash_period_scan *scan)
{
    return resolve_period_timing(view, root, selected, scratch, scratch_capacity, scratch_required, ticks,
        period_start, scan);
}

int32_t dash_read_period_start_cached(const mpd_dash_document *document, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t period, int64_t *result, dash_period_scan *scan)
{
    return read_period_start(document, tokens, names, period, result, scan);
}
