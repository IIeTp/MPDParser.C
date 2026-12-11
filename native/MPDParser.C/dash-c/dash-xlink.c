#include "../mpd-dash-xlink.h"
#include "../mpd-bytes.h"
#include "../mpd-log-internal.h"
#include "dash-file.h"
#include "dash-xml-view.h"

static dash_xml_view xlink_view(const mpd_dash_snapshot *snapshot)
{
    const mpd_dash_document *document = &snapshot->document;
    return (dash_xml_view){document->source, snapshot->tokens, snapshot->names,
        document->source_length, document->token_count};
}

static bool has_xml_view(dash_xml_view view)
{
    return view.text && view.tokens && view.names && view.text_length > 0 && view.token_count > 0;
}

static mpd_dash_xlink read_link(dash_xml_view view, int32_t element)
{
    enum { xlink_namespace = 4 };
    mpd_dash_xlink link = {.element = element, .href = -1, .actuate = -1};
    for (int32_t attr = element + 1; attr < view.token_count &&
        view.tokens[attr].kind == MPD_XML_ATTRIBUTE; ++attr) {
        if (view.names[attr].namespace_id != xlink_namespace)
            continue;
        if (dash_xml_name_is(view, attr, "href", 4))
            link.href = attr;
        else if (dash_xml_name_is(view, attr, "actuate", 7))
            link.actuate = attr;
    }
    return link;
}

int32_t mpd_dash_next_xlink_utf8(const mpd_dash_snapshot *snapshot, int32_t first_token,
    mpd_dash_xlink *result)
{
    if (!snapshot || !result)
        return MPD_DASH_INVALID;
    const dash_xml_view view = xlink_view(snapshot);
    if (!has_xml_view(view) || first_token < 0 || first_token > view.token_count)
        return MPD_DASH_INVALID;

    for (int32_t i = first_token; i < view.token_count; ++i) {
        if (view.tokens[i].kind != MPD_XML_OPEN)
            continue;
        mpd_dash_xlink link = read_link(view, i);
        if (link.href < 0)
            continue;
        if (dash_xml_resolve_to_zero(view, i)) {
            const int32_t after = view.names[i].after_token;
            if (after <= i || after > view.token_count)
                return MPD_DASH_INVALID;
            i = after - 1;
            continue;
        }
        link.kind = dash_xml_element_kind(view, i);
        *result = link;
        return 1;
    }
    return 0;
}

static bool is_direct_period(dash_xml_view view, int32_t root, int32_t period)
{
    const int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, root);
    if (end < 0 || period <= root || period >= end || dash_xml_element_kind(view, root) != MPD_DASH_MPD ||
        dash_xml_element_kind(view, period) != MPD_DASH_PERIOD)
        return false;
    int32_t child = root + 1;
    while (child >= 0 && child < period)
        child = dash_xml_next_child(view.tokens, view.names, child, end);
    return child == period;
}

static bool element_span(dash_xml_view view, int32_t element, int32_t *start, int32_t *end)
{
    const mpd_xml_token *open = view.tokens + element;
    const int32_t content_end = dash_xml_content_end(view.tokens, view.names, view.token_count, element);
    if (content_end < 0 || !dash_xml_token_fits(view.text_length, open))
        return false;
    const mpd_xml_token *last = open;
    if (!(open->flags & MPD_XML_EMPTY)) {
        last = view.tokens + content_end;
        if (last->kind != MPD_XML_CLOSE || last->offset <= open->offset ||
            !dash_xml_token_fits(view.text_length, last))
            return false;
    }
    *start = open->offset;
    *end = last->offset + last->length;
    return *end > *start;
}

static int32_t read_fragment(const uint8_t *fragment, int32_t length, const mpd_dash_workspace *scratch,
    int32_t *first, int32_t *end, int32_t *default_binding)
{
    if (!scratch || !scratch->tokens || !scratch->names || scratch->token_capacity <= 0 ||
        !scratch->nesting || scratch->max_depth <= 0 || !scratch->scope || scratch->scope_capacity <= 0)
        return MPD_DASH_INVALID;
    const int32_t count = mpd_scan_dash_xml_document_utf8(fragment, length, scratch->tokens, scratch->token_capacity);
    if (count <= 0)
        return count < 0 ? count : MPD_DASH_INVALID;
    int32_t root = 0;
    while (root < count && scratch->tokens[root].kind != MPD_XML_OPEN) {
        if (scratch->tokens[root].kind == MPD_XML_DOCTYPE)
            return MPD_DASH_UNSUPPORTED_DECLARATION;
        ++root;
    }
    if (root == count)
        return MPD_DASH_INVALID;
    const int32_t status = dash_resolve_document_xml_names(fragment, length, scratch->tokens, count,
        scratch->names, scratch->scope, scratch->scope_capacity, scratch->nesting, scratch->max_depth, NULL, NULL, false);
    if (status < 0)
        return status == -2 ? MPD_DASH_DUPLICATE_ATTRIBUTE : status == -3 ? MPD_DASH_CAPACITY : status;
    const dash_xml_view view = {fragment, scratch->tokens, scratch->names, length, count};
    if (dash_xml_element_kind(view, root) != MPD_DASH_PERIOD || !element_span(view, root, first, end))
        return MPD_DASH_INVALID;

    *default_binding = -1;
    const mpd_xml_token *open = view.tokens + root;
    if (open->name_length == view.names[root].local_length)
        return 0; // A standalone unprefixed DASH Period already declares its namespace.
    for (int32_t i = root + 1; i < count && view.tokens[i].kind == MPD_XML_ATTRIBUTE; ++i) {
        const mpd_xml_token *attribute = view.tokens + i;
        if (attribute->name_length == 5 &&
            mpd_bytes_equal(fragment + attribute->name_offset, (const uint8_t *)"xmlns", 5))
            return 0;
    }

    // Keep unprefixed fragment elements out of the parent MPD's default namespace.
    *default_binding = open->name_offset + open->name_length;
    return 0;
}

static bool overlap(const void *first, int32_t first_size, const void *second, int32_t second_size)
{
    const uintptr_t a = (uintptr_t)first, b = (uintptr_t)second;
    return a <= b ? b - a < (uint32_t)first_size : a - b < (uint32_t)second_size;
}

static int32_t replace_period_xlink(const mpd_dash_snapshot *snapshot, int32_t period,
    const uint8_t *fragment, int32_t fragment_length, const mpd_dash_workspace *scratch,
    uint8_t *output, int32_t capacity)
{
    if (!snapshot || !fragment || fragment_length <= 0 || capacity < 0 || (!output && capacity) ||
        (snapshot->live.reserved & dash_stream_snapshot_tag))
        return MPD_DASH_INVALID;
    const dash_xml_view view = xlink_view(snapshot);
    if (!has_xml_view(view) || view.text != snapshot->input || view.text_length != snapshot->input_length ||
        !is_direct_period(view, snapshot->document.root, period) ||
        read_link(view, period).href < 0 || dash_xml_resolve_to_zero(view, period))
        return MPD_DASH_INVALID;

    int32_t old_start, old_end, new_start, new_end, default_binding;
    if (!element_span(view, period, &old_start, &old_end))
        return MPD_DASH_INVALID;
    const int32_t status = read_fragment(fragment, fragment_length, scratch, &new_start, &new_end, &default_binding);
    if (status < 0)
        return status;

    static const char empty_default[] = " xmlns=\"\"";
    enum { binding_bytes = sizeof(empty_default) - 1 };
    const int32_t extra = default_binding >= 0 ? binding_bytes : 0;
    const int32_t added = new_end - new_start;
    const int32_t suffix = view.text_length - old_end;
    const int64_t bytes = (int64_t)old_start + added + extra + suffix;
    if (bytes > INT32_MAX)
        return MPD_DASH_ITEM_LIMIT;
    if (!output)
        return (int32_t)bytes;
    if (capacity < bytes)
        return MPD_DASH_CAPACITY;
    if (overlap(output, (int32_t)bytes, view.text, view.text_length) ||
        overlap(output, (int32_t)bytes, fragment, fragment_length))
        return MPD_DASH_INVALID;

    __builtin_memcpy(output, view.text, (size_t)old_start);
    uint8_t *target = output + old_start;
    if (extra) {
        const int32_t before_binding = default_binding - new_start;
        __builtin_memcpy(target, fragment + new_start, (size_t)before_binding);
        __builtin_memcpy(target + before_binding, empty_default, binding_bytes);
        __builtin_memcpy(target + before_binding + binding_bytes, fragment + default_binding,
            (size_t)(new_end - default_binding));
    } else {
        __builtin_memcpy(target, fragment + new_start, (size_t)added);
    }
    __builtin_memcpy(target + added + extra, view.text + old_end, (size_t)suffix);
    return (int32_t)bytes;
}

int32_t mpd_dash_replace_period_xlink_utf8(const mpd_dash_snapshot *snapshot, int32_t period,
    const uint8_t *fragment, int32_t fragment_length, const mpd_dash_workspace *scratch,
    uint8_t *output, int32_t capacity)
{
    const int32_t status = replace_period_xlink(snapshot, period, fragment, fragment_length, scratch, output, capacity);
    if (status < 0)
        return mpd_log_result(MPD_LOG_DASH, status, MPD_LOG_DEBUG, "dash.xlink", "DASH XLink Period replacement");
    mpd_log_values(output ? MPD_LOG_VERBOSE : MPD_LOG_TRACE, "dash.xlink",
        output ? "Replaced DASH XLink Period" : "Measured DASH XLink replacement",
        "period_token", period, "output_bytes", status);
    return status;
}
