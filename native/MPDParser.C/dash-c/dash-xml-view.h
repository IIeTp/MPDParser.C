#ifndef MPD_DASH_XML_VIEW_H
#define MPD_DASH_XML_VIEW_H

#include "../mpd-dash-utf8.h"
#include "../mpd-utf8.h"

typedef struct {
    const uint8_t *text;
    const mpd_xml_token *tokens;
    const mpd_xml_resolved *names;
    int32_t text_length, token_count;
} dash_xml_view;

int32_t mpd_next_dash_xml_scalar_utf8(const uint8_t *source, int32_t length, int32_t *position, int32_t mode);

static inline bool dash_xml_local_is(const uint8_t *text, int32_t text_length, const mpd_xml_resolved *resolved,
    const char *name, int32_t width)
{
    if (resolved->local_length != width || resolved->local_offset < 0 ||
        resolved->local_offset > text_length - width)
        return false;

    const uint8_t *local = text + resolved->local_offset;
    for (int32_t i = 0; i < width; ++i) {
        if (local[i] != (uint8_t)name[i])
            return false;
    }
    return true;
}

static inline bool dash_xml_name_is(dash_xml_view view, int32_t token, const char *name, int32_t width)
{
    return dash_xml_local_is(view.text, view.text_length, view.names + token, name, width);
}

// Returns the exclusive end of the element's content, or -1 for an invalid index.
static inline int32_t dash_xml_content_end(const mpd_xml_token *tokens, const mpd_xml_resolved *names,
    int32_t count, int32_t element)
{
    if (element < 0 || element >= count || tokens[element].kind != MPD_XML_OPEN)
        return -1;

    const int32_t after = names[element].after_token;
    if (after <= element || after > count)
        return -1;
    return after - ((tokens[element].flags & MPD_XML_EMPTY) == 0);
}

static inline int32_t dash_xml_next_child(const mpd_xml_token *tokens, const mpd_xml_resolved *names,
    int32_t child, int32_t end)
{
    if (tokens[child].kind != MPD_XML_OPEN)
        return child + 1;
    const int32_t next = names[child].after_token;
    return next > child && next <= end ? next : -1;
}

static inline bool dash_xml_resolve_to_zero(dash_xml_view view, int32_t element)
{
    static const char zero[] = "urn:mpeg:dash:resolve-to-zero:2013";
    enum { zero_length = sizeof(zero) - 1, xlink_namespace = 4 };
    for (int32_t a = element + 1; a < view.token_count && view.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
        if (view.names[a].namespace_id != xlink_namespace || !dash_xml_name_is(view, a, "href", 4))
            continue;

        int32_t offset = view.tokens[a].offset;
        int32_t length = view.tokens[a].length;
        if (length < zero_length || offset < 0 || offset > view.text_length - length)
            return false;

        uint8_t decoded[zero_length];
        const uint8_t *value = view.text + offset;
        if (length != zero_length) {
            if (mpd_decode_dash_xml_value_utf8(value, length, decoded, zero_length, 1) != zero_length)
                return false;
            value = decoded;
        }

        for (int32_t i = 0; i < zero_length; ++i) {
            unsigned ch = value[i];
            if (ch - 'A' <= 'Z' - 'A')
                ch += 'a' - 'A';
            if (ch != (unsigned)zero[i])
                return false;
        }
        return true;
    }
    return false;
}

static inline int32_t dash_xml_element_kind(dash_xml_view view, int32_t token)
{
    enum { dash_namespace = 1 };
    return view.tokens[token].kind == MPD_XML_OPEN && view.names[token].namespace_id == dash_namespace
        ? view.names[token].kind : MPD_DASH_OTHER;
}

static inline bool dash_xml_matches_kind(dash_xml_view view, int32_t token, int32_t kind)
{
    return dash_xml_element_kind(view, token) == kind && !dash_xml_resolve_to_zero(view, token);
}

static inline int32_t dash_xml_find_child_in(dash_xml_view view, int32_t child, int32_t end, int32_t kind,
    int32_t selection)
{
    while (child < end) {
        if (dash_xml_matches_kind(view, child, kind) && selection-- == 0)
            return child;
        child = dash_xml_next_child(view.tokens, view.names, child, end);
        if (child < 0)
            return child;
    }
    return 0;
}

static inline int32_t dash_xml_find_child(dash_xml_view view, int32_t parent, int32_t kind)
{
    const int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, parent);
    return end < 0 ? end : dash_xml_find_child_in(view, parent + 1, end, kind, 0);
}

#endif
