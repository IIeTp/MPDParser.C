#include "../mpd-dash-sequence.h"
#include "../mpd-bytes.h"
#include "../mpd-date-time.h"
#include "../mpd-decimal-integer.h"
#include "dash-plan-internal.h"
#include "dash-template-internal.h"

#include <stdckdint.h>

typedef struct {
    int32_t token, end;
    int64_t repeats, duration;
    uint32_t parts;
} declaration;

typedef _BitInt(128) sequence_wide;

typedef struct {
    sequence_wide earliest, latest; // Media-time numerators with denominator 10^7.
    uint32_t flags;
    bool empty, finite_end, finite_start;
} sequence_clock;

static int32_t attribute(dash_xml_view view, int32_t element, const char *name, int32_t width)
{
    for (int32_t i = element + 1; i < view.token_count && view.tokens[i].kind == MPD_XML_ATTRIBUTE; ++i) {
        if (view.names[i].namespace_id == 0 && dash_xml_name_is(view, i, name, width))
            return i;
    }
    return 0;
}

static bool attribute_bytes(dash_xml_view view, int32_t index, const uint8_t **start, int32_t *length)
{
    const mpd_xml_token *token = view.tokens + index;
    if (token->offset < 0 || token->length < 0 || token->offset > view.text_length - token->length)
        return false;
    *start = view.text + token->offset;
    *length = token->length;
    return true;
}

static bool integer(dash_xml_view view, int32_t token, int64_t *value)
{
    const uint8_t *start;
    int32_t length;
    if (!attribute_bytes(view, token, &start, &length))
        return false;
    const uint8_t *end = start + length;
    const uint8_t *trimmed = start;
    mpd_trim_utf8(&trimmed, &end);
    if (mpd_read_decimal_i64(trimmed, end, true, value))
        return true;

    uint8_t decoded[64];
    length = mpd_decode_dash_xml_value_utf8(start, length, decoded, sizeof decoded, 1);
    if (length <= 0 || length > (int32_t)sizeof decoded)
        return false;
    trimmed = decoded;
    end = decoded + length;
    mpd_trim_utf8(&trimmed, &end);
    return mpd_read_decimal_i64(trimmed, end, true, value);
}

static int32_t start_declarations(dash_xml_view view, mpd_dash_track track, uint32_t flags, declaration *row,
    int32_t *media, int32_t templates[3])
{
    mpd_dash_addressing address;
    int32_t status = dash_select_track_addressing(view, track, NULL, flags, &address);
    if (status < 0)
        return status;
    if (address.kind != MPD_DASH_ADDRESS_TEMPLATE)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    int32_t period = templates ? dash_xml_find_child(view, track.period, MPD_DASH_SEGMENTTEMPLATE) : 0;
    if (period < 0)
        return period;
    if (templates) {
        templates[0] = address.element;
        templates[1] = address.related;
        templates[2] = period != address.element && period != address.related ? period : 0;
    }
    int32_t timeline = address.element ? dash_xml_find_child(view, address.element, MPD_DASH_SEGMENTTIMELINE) : 0;
    if (!timeline && address.related)
        timeline = dash_xml_find_child(view, address.related, MPD_DASH_SEGMENTTIMELINE);
    *media = address.element ? attribute(view, address.element, "media", 5) : 0;
    if (!*media && address.related)
        *media = attribute(view, address.related, "media", 5);
    if (!*media) {
        if (!templates) {
            period = dash_xml_find_child(view, track.period, MPD_DASH_SEGMENTTEMPLATE);
            if (period < 0)
                return period;
        }
        if (period)
            *media = attribute(view, period, "media", 5);
        if (!timeline && *media)
            timeline = dash_xml_find_child(view, period, MPD_DASH_SEGMENTTIMELINE);
    }
    if (timeline < 0)
        return timeline;
    if (!timeline || !*media)
        return MPD_DASH_COMPACT_UNSUPPORTED;
    const int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, timeline);
    if (end < 0)
        return end;
    *row = (declaration){.token = timeline + 1, .end = end};
    return 0;
}

static int32_t read_declaration(dash_xml_view view, declaration *row)
{
    while (row->token < row->end) {
        const int32_t current = row->token;
        row->token = dash_xml_next_child(view.tokens, view.names, current, row->end);
        if (row->token < 0)
            return MPD_DASH_INVALID;
        if (view.tokens[current].kind != MPD_XML_OPEN || view.names[current].namespace_id != 1)
            continue;
        if (view.names[current].kind != MPD_DASH_TIMELINEENTRY ||
            (view.tokens[current].flags & (MPD_XML_DASH_TIMELINE_RUN | MPD_XML_DASH_TIMELINE_REPEAT)))
            return MPD_DASH_UNSUPPORTED_DECLARATION;
        // The parent timeline handles t and inference. Resolve-to-zero S, and
        // other external S links, would make source positions differ from runs.
        int32_t d = 0, r = 0, k = 0;
        for (int32_t i = current + 1; i < row->token && view.tokens[i].kind == MPD_XML_ATTRIBUTE; ++i) {
            const mpd_xml_resolved *name = view.names + i;
            if (name->namespace_id == 4)
                return MPD_DASH_UNSUPPORTED_DECLARATION;
            if (name->namespace_id != 0)
                continue;
            if (name->local_length != 1) {
                if (dash_xml_name_is(view, i, "pE", 2) || dash_xml_name_is(view, i, "ssp", 3))
                    return MPD_DASH_UNSUPPORTED_DECLARATION;
                continue;
            }
            if ((uint32_t)name->local_offset >= (uint32_t)view.text_length)
                continue;
            switch (view.text[name->local_offset]) {
            case 'p':
            case 'n':
                return MPD_DASH_UNSUPPORTED_DECLARATION;
            case 'd':
                if (!d)
                    d = i;
                break;
            case 'r':
                if (!r)
                    r = i;
                break;
            case 'k':
                if (!k)
                    k = i;
                break;
            }
        }

        int64_t repeats = 0, parts = 1;
        if (!d || !integer(view, d, &row->duration) || row->duration <= 0 ||
            (r && !integer(view, r, &repeats)) ||
            (k && (!integer(view, k, &parts) || parts <= 0 || parts > UINT32_MAX)))
            return MPD_DASH_INVALID;
        if (repeats < 0)
            return MPD_DASH_UNSUPPORTED_DECLARATION;
        if (repeats > INT32_MAX || parts > row->duration)
            return MPD_DASH_ITEM_LIMIT;
        row->repeats = repeats + 1;
        row->parts = (uint32_t)parts;
        return 1;
    }
    return MPD_DASH_INVALID;
}

static int32_t first_selected(dash_xml_view view, declaration *row, int64_t skip)
{
    int32_t status;
    while ((status = read_declaration(view, row)) > 0) {
        if (skip < row->repeats) {
            row->repeats -= skip;
            return 1;
        }
        skip -= row->repeats;
    }
    return status;
}

static int32_t check_budget(dash_xml_view view, declaration row, int32_t parents, int32_t budget)
{
    for (;;) {
        const int32_t take = row.repeats < parents ? (int32_t)row.repeats : parents;
        const uint64_t parts = (uint64_t)take * row.parts;
        if (parts > (uint32_t)budget)
            return MPD_DASH_ITEM_LIMIT;
        budget -= (int32_t)parts;
        parents -= take;
        if (parents == 0)
            return 0;
        int32_t status = read_declaration(view, &row);
        if (status < 0)
            return status;
    }
}

static bool parse_boolean(dash_xml_view view, int32_t token, bool *enabled)
{
    const uint8_t *start;
    int32_t length;
    if (!attribute_bytes(view, token, &start, &length))
        return false;
    uint8_t decoded[64];
    length = mpd_decode_dash_xml_value_utf8(start, length, decoded, sizeof decoded, 1);
    if (length <= 0 || length > (int32_t)sizeof decoded)
        return false;
    start = decoded;
    const uint8_t *end = start + length;
    mpd_trim_utf8(&start, &end);
    length = (int32_t)(end - start);
    if ((length == 1 && start[0] == '1') ||
        (length == 4 && mpd_bytes_equal(start, (const uint8_t *)"true", 4))) {
        *enabled = true;
        return true;
    }
    if ((length == 1 && start[0] == '0') ||
        (length == 5 && mpd_bytes_equal(start, (const uint8_t *)"false", 5))) {
        *enabled = false;
        return true;
    }
    return false;
}

static int32_t clock_value(dash_xml_view view, int32_t token, uint8_t *decoded, int32_t capacity)
{
    const uint8_t *start;
    int32_t length;
    if (!attribute_bytes(view, token, &start, &length))
        return MPD_DASH_INVALID;
    length = mpd_decode_dash_xml_value_utf8(start, length, decoded, capacity, 1);
    return length > capacity ? MPD_DASH_CAPACITY : length;
}

static int32_t clock_timestamp(dash_xml_view view, int32_t token, uint8_t *value, int32_t capacity, int64_t *result)
{
    const int32_t length = clock_value(view, token, value, capacity);
    if (length <= 0)
        return length < 0 ? length : MPD_DASH_INVALID;
    const uint8_t *begin = value, *end = value + length;
    mpd_trim_utf8(&begin, &end);
    return mpd_parse_iso_timestamp(begin, end, true, result) ? 0 : MPD_DASH_INVALID;
}

static bool exact_offset(const uint8_t *value, int32_t length)
{
    const uint8_t *end = value + length;
    mpd_trim_utf8(&value, &end);
    if (*value == '+' || *value == '-')
        ++value;
    int32_t digits = 0, whole_digits = 0, last_nonzero = 0;
    bool decimal = false;
    while (value < end && *value != 'e' && *value != 'E') {
        if (*value == '.') {
            decimal = true;
        } else {
            ++digits;
            whole_digits += !decimal;
            if (*value != '0')
                last_nonzero = digits;
        }
        ++value;
    }
    if (!last_nonzero)
        return true;
    int64_t exponent = 0;
    if (value != end && !mpd_read_decimal_i64(value + 1, end, true, &exponent))
        return false;
    return exponent >= (int64_t)last_nonzero - whole_digits - 7;
}

static int32_t leap_adjustment(dash_xml_view view, int32_t root, int64_t now, uint8_t *scratch,
    int32_t capacity, int64_t *result)
{
    const int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, root);
    if (end < 0)
        return end;
    for (int32_t i = root + 1; i < end;) {
        if (view.tokens[i].kind == MPD_XML_OPEN && view.names[i].namespace_id == 1 &&
            dash_xml_name_is(view, i, "LeapSecondInformation", 21)) {
            const int32_t current = attribute(view, i, "availabilityStartLeapOffset", 27);
            const int32_t next = attribute(view, i, "nextAvailabilityStartLeapOffset", 31);
            const int32_t change = attribute(view, i, "nextLeapChangeTime", 18);
            int64_t offset, next_offset, instant;
            if (!current || !integer(view, current, &offset) || offset < INT32_MIN || offset > INT32_MAX ||
                (!!next != !!change))
                return MPD_DASH_INVALID;
            if (next) {
                if (!integer(view, next, &next_offset) || next_offset < INT32_MIN || next_offset > INT32_MAX)
                    return MPD_DASH_INVALID;
                const int32_t status = clock_timestamp(view, change, scratch, capacity, &instant);
                if (status < 0)
                    return status;
                if (now >= instant)
                    offset = next_offset;
            }
            *result = offset * mpd_ticks_per_second;
            return 0;
        }
        i = dash_xml_next_child(view.tokens, view.names, i, end);
        if (i < 0)
            return i;
    }
    *result = 0;
    return 0;
}

static int32_t inherited_attribute(dash_xml_view view, const int32_t templates[3], const char *name, int32_t length)
{
    for (int32_t i = 0; i < 3; ++i) {
        int32_t found = templates[i] ? attribute(view, templates[i], name, length) : 0;
        if (found)
            return found;
    }
    return 0;
}

static int32_t prepare_clock(dash_xml_view view, const mpd_dash_snapshot *snapshot, mpd_dash_track track,
    const int32_t templates[3], const mpd_dash_plan_options *options, const mpd_dash_track_plan *plan,
    const mpd_dash_plan_workspace *work, sequence_clock *clock)
{
    const bool dynamic = (snapshot->live.flags & MPD_DASH_LIVE_DYNAMIC) != 0;
    const int32_t root = snapshot->document.root;
    const int32_t start_token = attribute(view, root, "availabilityStartTime", 21);
    const int32_t end_token = attribute(view, root, "availabilityEndTime", 19);
    const int64_t now = options->now_utc_ticks;
    uint8_t *scratch = work->scratch;
    const int32_t capacity = work->scratch_capacity;
    int64_t start = 0, end = mpd_max_utc_ticks;
    int32_t status;
    if ((start_token && (status = clock_timestamp(view, start_token, scratch, capacity, &start)) < 0) ||
        (end_token && (status = clock_timestamp(view, end_token, scratch, capacity, &end)) < 0))
        return status;
    if (end < start)
        return MPD_DASH_INVALID;
    *clock = (sequence_clock){.flags = MPD_DASH_SEQUENCE_CLOCK_FILTERED, .empty = now < start || now > end};
    if (!dynamic || clock->empty)
        return 0;
    if (!start_token)
        return MPD_DASH_UNSUPPORTED_DECLARATION;

    int64_t period_start;
    status = mpd_dash_read_period_start_utf8(&snapshot->document, snapshot->tokens, snapshot->names,
        track.period, &period_start);
    if (status <= 0)
        return status < 0 ? status : MPD_DASH_UNSUPPORTED_DECLARATION;
    if (period_start < 0 || plan->timescale <= 0 || plan->timescale > UINT32_MAX)
        return MPD_DASH_INVALID;

    const int32_t scopes[4] = {root, track.period, track.adaptation, track.representation};
    int32_t bases[4];
    const int32_t base_count = mpd_dash_select_base_urls_utf8(view.text, view.text_length, view.tokens,
        view.names, view.token_count, scopes, track.representation > 0 ? 4 : 3, options->alternative, bases);
    if (base_count < 0)
        return base_count;
    int32_t depth_token = inherited_attribute(view, templates, "timeShiftBufferDepth", 20);
    for (int32_t i = base_count; !depth_token && i > 0;)
        depth_token = attribute(view, bases[--i], "timeShiftBufferDepth", 20);
    if (!depth_token)
        depth_token = attribute(view, root, "timeShiftBufferDepth", 20);
    int64_t depth = 0;
    if (depth_token) {
        const int32_t length = clock_value(view, depth_token, scratch, capacity);
        if (length < 0)
            return length;
        if (!mpd_dash_parse_duration_utf8(scratch, length, &depth) || depth < 0)
            return MPD_DASH_INVALID;
        clock->finite_end = true;
    }

    const int32_t template_atc = inherited_attribute(view, templates, "availabilityTimeComplete", 24);
    sequence_wide total_offset = 0;
    bool offset_seen = false, positive_inf = false, negative_inf = false;
    for (int32_t i = 0; i <= base_count; ++i) {
        const int32_t ato = i < base_count ? attribute(view, bases[i], "availabilityTimeOffset", 22) :
            inherited_attribute(view, templates, "availabilityTimeOffset", 22);
        if (ato) {
            int64_t offset;
            const int32_t length = clock_value(view, ato, scratch, capacity);
            if (length < 0)
                return length;
            if (!mpd_dash_parse_availability_offset_utf8(scratch, length, &offset))
                return MPD_DASH_INVALID;
            if (offset == INT64_MAX)
                positive_inf = true;
            else if (offset == INT64_MIN)
                negative_inf = true;
            else {
                if (!exact_offset(scratch, length))
                    return MPD_DASH_UNSUPPORTED_DECLARATION;
                total_offset += offset;
            }
            offset_seen = true;
        }
    }
    if (positive_inf && negative_inf)
        return MPD_DASH_UNSUPPORTED_DECLARATION;
    if (offset_seen) {
        const int32_t count = template_atc ? 1 : base_count;
        for (int32_t i = 0; i < count; ++i) {
            const int32_t atc = template_atc ? template_atc : attribute(view, bases[i], "availabilityTimeComplete", 24);
            bool complete;
            if (atc && !parse_boolean(view, atc, &complete))
                return MPD_DASH_INVALID;
            if (atc && !complete)
                clock->flags |= MPD_DASH_SEQUENCE_MAY_BE_INCOMPLETE;
        }
    }
    if (negative_inf)
        clock->empty = true;

    // Compare times as exact rational values without truncating media ticks
    // to the UTC clock. ATO moves start only. Expiry uses the nominal end,
    // one more nominal part duration, and TSB (ISO/IEC 23009-1 §5.3.9.5.3).
    int64_t leap_ticks;
    status = leap_adjustment(view, root, now, scratch, capacity, &leap_ticks);
    if (status < 0)
        return status;
    const sequence_wide origin = (sequence_wide)start + period_start - leap_ticks;
    const sequence_wide current = ((sequence_wide)now - origin) * plan->timescale +
        (sequence_wide)plan->presentation_time_offset * mpd_ticks_per_second;
    clock->finite_start = !positive_inf;
    clock->latest = current + total_offset * plan->timescale;
    clock->earliest = current - (sequence_wide)depth * plan->timescale;
    return 0;
}

static int32_t read_property(dash_xml_view view, int32_t token, uint32_t scope, mpd_dash_sequence_property *property)
{
    const int32_t sap = attribute(view, token, "sapType", 7);
    const int32_t cadence = attribute(view, token, "cadence", 7);
    const int32_t event = attribute(view, token, "event", 5);
    const int32_t alignment = attribute(view, token, "alignment", 9);
    int64_t sap_type = 0, interval = 1;
    bool enabled = true;
    if ((sap && (!integer(view, sap, &sap_type) || sap_type < 0 || sap_type > 6)) ||
        (cadence && (!integer(view, cadence, &interval) || interval < 0 || interval > UINT32_MAX)) ||
        (event && !parse_boolean(view, event, &enabled)))
        return MPD_DASH_INVALID;
    *property = (mpd_dash_sequence_property){
        .sap_type = (uint32_t)sap_type, .cadence = (uint32_t)interval,
        .flags = scope | (enabled ? MPD_DASH_SEQUENCE_EVENT : 0) |
            (sap ? MPD_DASH_SEQUENCE_HAS_SAP_TYPE : 0) | (cadence ? MPD_DASH_SEQUENCE_HAS_CADENCE : 0) |
            (event ? MPD_DASH_SEQUENCE_HAS_EVENT : 0) | (alignment ? MPD_DASH_SEQUENCE_HAS_ALIGNMENT : 0),
        .alignment_offset = alignment ? view.tokens[alignment].offset : 0,
        .alignment_length = alignment ? view.tokens[alignment].length : 0
    };
    return 0;
}

static int32_t visit_properties(dash_xml_view view, int32_t parent, uint32_t scope,
    const mpd_dash_sequence_callbacks *callbacks, void *context, int32_t *count)
{
    const int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, parent);
    if (end < 0)
        return end;
    for (int32_t i = parent + 1; i < end;) {
        if (view.tokens[i].kind == MPD_XML_OPEN && view.names[i].namespace_id == 1 &&
            dash_xml_name_is(view, i, "SegmentSequenceProperties", 25)) {
            mpd_dash_sequence_property property;
            int32_t status = read_property(view, i, scope, &property);
            if (status < 0)
                return status;
            ++*count;
            if (!callbacks->property(context, &property))
                return 1;
        }
        i = dash_xml_next_child(view.tokens, view.names, i, end);
        if (i < 0)
            return i;
    }
    return 0;
}

static uint32_t first_part_end(sequence_wide begin, sequence_wide step, uint32_t parts, sequence_wide bound)
{
    uint32_t first = 0, end = parts;
    while (first < end) {
        const uint32_t middle = first + (end - first) / 2;
        if (begin + ((sequence_wide)middle + 1) * step < bound)
            first = middle + 1;
        else
            end = middle;
    }
    return first;
}

static int32_t visit_parts(dash_xml_view view, declaration row, const mpd_dash_recipe_plan *recipe,
    const mpd_dash_sequence_workspace *workspace, const mpd_dash_render_request *request,
    const sequence_clock *clock, int32_t budget, const mpd_dash_sequence_callbacks *callbacks, void *context,
    mpd_dash_sequence_plan *result)
{
    if (clock && clock->empty) {
        result->track.segment_count = 0;
        return 0;
    }
    if (recipe->track.segment_count == 0)
        return 0;
    int32_t run_index = 0, run_start = 0;
    int32_t selected_parents = 0;
    int64_t part_duration = row.duration / row.parts;
    for (int32_t parent = 0; parent < recipe->track.segment_count; ++parent) {
        if (!row.repeats) {
            int32_t status = read_declaration(view, &row);
            if (status < 0)
                return status;
            part_duration = row.duration / row.parts;
        }
        --row.repeats;
        if (parent >= workspace->parents.runs[run_index].end) {
            run_start = workspace->parents.runs[run_index].end;
            ++run_index;
            if (run_index >= recipe->run_count)
                return MPD_DASH_INVALID;
        }
        const mpd_dash_compact_run *run = workspace->parents.runs + run_index;
        if (run->duration != row.duration)
            return MPD_DASH_INVALID;
        const _BitInt(128) time = run->time + (_BitInt(128))(parent - run_start) * row.duration;
        if (time < INT64_MIN || time + row.duration > INT64_MAX)
            return MPD_DASH_ITEM_LIMIT;
        mpd_dash_sequence_part part = {
            .sequence_number = recipe->first_number + parent, .sequence_time = (int64_t)time,
            .sequence_duration = row.duration, .time = (int64_t)time, .duration = part_duration,
            .part_count = row.parts
        };
        uint32_t first = 0, end = row.parts;
        if (clock) {
            const sequence_wide begin = time * mpd_ticks_per_second;
            const sequence_wide step = (sequence_wide)part.duration * mpd_ticks_per_second;
            const sequence_wide first_end = begin + step;
            const sequence_wide last_end = begin + row.parts * step;
            const sequence_wide earliest_end = clock->earliest - step;
            if ((clock->finite_end && last_end < earliest_end) || (clock->finite_start && first_end > clock->latest))
                continue;
            if (clock->finite_end && first_end < earliest_end)
                first = first_part_end(begin, step, end, earliest_end);
            if (clock->finite_start && last_end > clock->latest)
                end = first_part_end(begin, step, end, clock->latest + 1);
        }
        if (first >= end)
            continue;
        ++selected_parents;
        if (!callbacks) {
            if (end - first > (uint32_t)(budget - result->parts))
                return MPD_DASH_ITEM_LIMIT;
            result->parts += (int32_t)(end - first);
            continue;
        }
        part.time += (int64_t)first * part.duration;
        for (uint32_t i = first; i < end; ++i) {
            part.subnumber = i + 1u;
            int32_t length = dash_render_sequence_template(request, part.sequence_number, part.sequence_time,
                part.subnumber, workspace->url, workspace->url_capacity);
            if (length < 0)
                return length;
            ++result->parts;
            if (!callbacks->part(context, &part, workspace->url, length))
                return 0;
            part.time += part.duration;
        }
    }
    if (!callbacks)
        result->track.segment_count = selected_parents;
    return 0;
}

int32_t mpd_dash_visit_sequence_snapshot_track_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_sequence_options *options, const mpd_dash_plan_workspace *plan_work,
    const mpd_dash_sequence_workspace *workspace, const mpd_dash_sequence_callbacks *callbacks,
    void *context, mpd_dash_sequence_plan *result)
{
    if (!options || !workspace || !callbacks || !callbacks->part || !result ||
        options->plan.now_utc_ticks < 0 || options->plan.now_utc_ticks > mpd_max_utc_ticks ||
        options->max_parts <= 0 || workspace->url_capacity < 0 || (!workspace->url && workspace->url_capacity))
        return MPD_DASH_INVALID;
    const bool clocked = options->plan.now_utc_ticks != 0;
    mpd_dash_plan_options parent_options = options->plan;
    parent_options.now_utc_ticks = 0; // A parent end must never exclude an available part of that parent.
    mpd_dash_recipe_plan recipe;
    int32_t status = dash_plan_sequence_recipe(snapshot, ordinal, &parent_options, plan_work, &workspace->parents, &recipe);
    if (status < 0)
        return status;
    if (recipe.track.kind != MPD_DASH_ADDRESS_TEMPLATE)
        return MPD_DASH_COMPACT_UNSUPPORTED;

    const dash_xml_view view = {snapshot->document.source, snapshot->tokens, snapshot->names,
        snapshot->document.source_length, snapshot->document.token_count};
    const mpd_dash_track track = snapshot->tracks[ordinal];
    declaration row;
    int32_t media, templates[3];
    status = start_declarations(view, track, snapshot->live.reserved, &row, &media, clocked ? templates : NULL);
    if (status < 0)
        return status;
    mpd_dash_render_request request = {0};
    if (recipe.track.segment_count) {
        if (!(recipe.flags & MPD_DASH_RECIPE_TIMELINE) || recipe.run_count <= 0 || recipe.source_length <= 0)
            return MPD_DASH_COMPACT_UNSUPPORTED;
        request = (mpd_dash_render_request){
            .source = plan_work->urls + recipe.source_offset, .source_length = recipe.source_length,
            .representation = plan_work->urls + recipe.representation_offset,
            .representation_length = recipe.representation_length, .bandwidth = recipe.bandwidth,
            .parts = workspace->parents.parts
        };
        status = dash_compile_sequence_template(request.source, request.source_length,
            workspace->parents.parts, workspace->parents.part_capacity);
        if (status < 0)
            return status;
        request.part_count = status;
    } else {
        // The parent plan leaves media unresolved for an empty window.
        const uint8_t *source;
        int32_t length;
        if (!attribute_bytes(view, media, &source, &length))
            return MPD_DASH_INVALID;
        length = mpd_decode_dash_xml_value_utf8(source, length, plan_work->scratch, plan_work->scratch_capacity, 1);
        if (length < 0)
            return length;
        if (length > plan_work->scratch_capacity)
            return MPD_DASH_CAPACITY;
        status = dash_compile_sequence_template(plan_work->scratch, length, workspace->parents.parts,
            workspace->parents.part_capacity);
        if (status < 0)
            return status;
    }

    mpd_dash_sequence_plan value = {.track = recipe.track, .flags = MPD_DASH_SEQUENCE_DECLARED_ONLY};
    sequence_clock clock;
    if (clocked) {
        status = prepare_clock(view, snapshot, track, templates, &options->plan, &recipe.track, plan_work, &clock);
        if (status < 0)
            return status;
        value.flags = clock.flags;
    }
    // Both passes begin at the same declaration after skipping the earlier parents.
    if (value.track.segment_count && (!clocked || !clock.empty)) {
        const int64_t skip = options->plan.first ? options->plan.first - 1 : 0;
        status = first_selected(view, &row, skip);
        if (status < 0)
            return status;
    }
    if (clocked) {
        status = visit_parts(view, row, &recipe, workspace, &request, &clock, options->max_parts,
            NULL, NULL, &value);
        if (status < 0)
            return status;
        value.parts = 0;
    } else if (value.track.segment_count) {
        status = check_budget(view, row, recipe.track.segment_count, options->max_parts);
        if (status < 0)
            return status;
    }
    if (callbacks->property) {
        status = visit_properties(view, track.adaptation, 0, callbacks, context, &value.properties);
        if (!status)
            status = visit_properties(view, track.representation, MPD_DASH_SEQUENCE_REPRESENTATION_PROPERTY,
                callbacks, context, &value.properties);
        if (status < 0)
            return status;
    }
    if (!status && value.track.segment_count) {
        status = visit_parts(view, row, &recipe, workspace, &request, clocked ? &clock : NULL,
            options->max_parts, callbacks, context, &value);
        if (status < 0)
            return status;
    }
    *result = value;
    return 0;
}
