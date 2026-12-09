#include "../mpd-utf8.h"
#include "../mpd-decimal-integer.h"
#include "dash-live-internal.h"
#include "dash-plan-internal.h"

enum {
    INVALID = -1,
    PERIOD_LIMIT = -2,
    TRACK_LIMIT = -3,
    NO_ALTERNATIVE = -4
};

static_assert(sizeof(mpd_dash_track) == 16, "Track selection ABI");

static int32_t content_end(dash_xml_view view, int32_t element)
{
    int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, element);
    return end > element ? end : INVALID;
}

static int32_t append_track(mpd_dash_track track, mpd_dash_track *output, int32_t capacity,
                            int32_t count, int32_t limit)
{
    if (count == limit)
        return TRACK_LIMIT;
    if (count < capacity)
        output[count] = track;
    return count + 1;
}

// The input records come from the validated XML name resolver. Count all tracks,
// even with a small output span, so limit precedence is independent of capacity.
[[clang::always_inline]] static inline int32_t catalog(dash_xml_view view, int32_t root, int32_t limit,
    mpd_dash_track *output, int32_t capacity, uint32_t *adaptation_absence, bool check_xlink)
{
    if (!view.text || view.text_length < 0 || !view.tokens || !view.names || view.token_count <= 0 ||
        limit <= 0 || capacity < 0 || (!output && capacity > 0))
        return INVALID;

    const mpd_xml_token *tokens = view.tokens;
    int32_t root_end = content_end(view, root);
    if (root_end < 0 || dash_xml_element_kind(view, root) != MPD_DASH_MPD ||
        (check_xlink && dash_xml_resolve_to_zero(view, root)))
        return INVALID;

    int32_t count = 0;
    int32_t ordinal = 0;
    uint32_t flags = adaptation_absence ? adaptation_absence_tags : 0;
    for (int32_t period = root + 1; period < root_end;) {
        int32_t next_period = dash_xml_next_child(view.tokens, view.names, period, root_end);
        if (next_period < 0)
            return INVALID;
        if (dash_xml_element_kind(view, period) == MPD_DASH_PERIOD &&
            (!check_xlink || !dash_xml_resolve_to_zero(view, period))) {
            if (ordinal == limit)
                return PERIOD_LIMIT;

            int32_t period_end = next_period - ((tokens[period].flags & MPD_XML_EMPTY) == 0);
            if (period_end <= period)
                return INVALID;
            for (int32_t adaptation = period + 1; adaptation < period_end;) {
                int32_t next_adaptation = dash_xml_next_child(view.tokens, view.names, adaptation, period_end);
                if (next_adaptation < 0)
                    return INVALID;
                if (dash_xml_element_kind(view, adaptation) == MPD_DASH_ADAPTATIONSET &&
                    (!check_xlink || !dash_xml_resolve_to_zero(view, adaptation))) {
                    int32_t adaptation_end = next_adaptation - ((tokens[adaptation].flags & MPD_XML_EMPTY) == 0);
                    if (adaptation_end <= adaptation)
                        return INVALID;
                    for (int32_t representation = adaptation + 1; representation < adaptation_end;) {
                        int32_t next_representation = dash_xml_next_child(view.tokens, view.names, representation, adaptation_end);
                        if (next_representation < 0)
                            return INVALID;
                        const int32_t kind = dash_xml_element_kind(view, representation);
                        if (kind == MPD_DASH_REPRESENTATION) {
                            if (!check_xlink || !dash_xml_resolve_to_zero(view, representation)) {
                                mpd_dash_track track = { period, adaptation, representation, ordinal };
                                count = append_track(track, output, capacity, count, limit);
                                if (count < 0)
                                    return count;
                            }
                        } else if (flags) {
                            // Count real DASH children even if XLink would skip them.
                            if (kind == MPD_DASH_SUPPLEMENTALPROPERTY)
                                flags &= ~no_adaptation_property_tag;
                            else if (kind == MPD_DASH_BASEURL)
                                flags &= ~no_adaptation_base_tag;
                        }
                        representation = next_representation;
                    }
                }
                adaptation = next_adaptation;
            }
            ++ordinal;
        }
        period = next_period;
    }
    if (adaptation_absence)
        *adaptation_absence = count > 1 ? flags : 0;
    return count;
}

int32_t mpd_dash_catalog_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t root, int32_t limit, mpd_dash_track *output,
    int32_t capacity)
{
    return catalog((dash_xml_view){text, tokens, names, text_length, token_count}, root, limit, output, capacity, NULL, true);
}

int32_t dash_catalog_document(dash_xml_view view, int32_t root, int32_t limit, mpd_dash_track *output,
    int32_t capacity, uint32_t *adaptation_absence, bool has_xlink)
{
    if (has_xlink)
        return catalog(view, root, limit, output, capacity, adaptation_absence, true);
    return catalog(view, root, limit, output, capacity, adaptation_absence, false);
}

static int32_t select_base_url(dash_xml_view view, int32_t scope, int64_t *alternative)
{
    const int32_t end = content_end(view, scope);
    if (end < 0)
        return INVALID;
    if (*alternative == 0)
        return dash_xml_find_child_in(view, scope + 1, end, MPD_DASH_BASEURL, 0);

    int32_t count = 0;
    int32_t first = 0, second = 0;
    for (int32_t child = scope + 1; child < end;) {
        if (dash_xml_matches_kind(view, child, MPD_DASH_BASEURL)) {
            if (count == 0)
                first = child;
            else if (count == 1)
                second = child;
            ++count;
        }
        child = dash_xml_next_child(view.tokens, view.names, child, end);
        if (child < 0)
            return INVALID;
    }
    if (count <= 1)
        return first;

    const int32_t selected = (int32_t)(*alternative % count);
    *alternative /= count;
    const int32_t child = selected == 0 ? first : selected == 1 ? second :
        dash_xml_find_child_in(view, scope + 1, end, MPD_DASH_BASEURL, selected);
    return child > 0 ? child : INVALID;
}

[[gnu::always_inline]] static inline int32_t select_base_urls(dash_xml_view view, const int32_t *scopes,
    int32_t scope_count, int64_t alternative, int32_t *output, dash_base_selection *cache)
{
    int32_t used = 0;
    for (int32_t i = 0; i < scope_count; ++i) {
        const int32_t scope = scopes[i];
        dash_base_selection *entry = cache && i < dash_shared_base_scope_count ? cache + i : NULL;
        const int64_t incoming = alternative;
        int32_t child;
        if (entry && entry->scope == scope && entry->alternative == incoming) {
            child = entry->child;
            alternative = entry->remainder;
        } else {
            child = select_base_url(view, scope, &alternative);
            if (child >= 0 && entry)
                *entry = (dash_base_selection){incoming, alternative, scope, child};
        }
        if (child < 0)
            return INVALID;
        if (child > 0)
            output[used++] = child;
    }
    return alternative == 0 ? used : NO_ALTERNATIVE;
}

int32_t mpd_dash_select_base_urls_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, const int32_t *scopes, int32_t scope_count,
    int64_t alternative, int32_t *output)
{
    if (!text || text_length < 0 || !tokens || !names || token_count <= 0 || !scopes ||
        scope_count < 1 || scope_count > 4 || !output || alternative < 0)
        return INVALID;

    return select_base_urls((dash_xml_view){text, tokens, names, text_length, token_count}, scopes,
        scope_count, alternative, output, NULL);
}

int32_t dash_select_base_urls_cached(dash_xml_view view, const int32_t *scopes, int32_t scope_count,
    int64_t alternative, int32_t *output, dash_base_selection cache[dash_shared_base_scope_count])
{
    return select_base_urls(view, scopes, scope_count, alternative, output, cache);
}

int32_t mpd_dash_select_segment_base_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
                                      const mpd_xml_resolved *names, int32_t token_count, const int32_t *scopes,
                                      int32_t scope_count, int32_t *representation_index)
{
    if (!text || text_length < 0 || !tokens || !names || token_count <= 0 ||
        !scopes || scope_count < 1 || scope_count > 3 || !representation_index)
        return INVALID;

    dash_xml_view view = { text, tokens, names, text_length, token_count };
    *representation_index = 0;
    for (int32_t i = 0; i < scope_count; ++i) {
        if (scopes[i] == 0)
            continue;
        int32_t base = dash_xml_find_child(view, scopes[i], MPD_DASH_SEGMENTBASE);
        if (base < 0)
            return INVALID;
        if (base > 0) {
            int32_t index = dash_xml_find_child(view, base, MPD_DASH_REPRESENTATIONINDEX);
            if (index < 0)
                return INVALID;
            *representation_index = index;
            return base;
        }
    }

    return 0;
}

enum {
    METADATA_SCRATCH = -5,
    METADATA_NUMBER = -6,
    METADATA_OVERFLOW = -7,
    HAS_REPRESENTATION = 1,
    OMIT_ADAPTATION = 2,
    INHERITED_MIME = 4,
    TEXT_MIME = 8
};

enum {
    ROLE_NONE, ROLE_MAIN, ROLE_ALTERNATE, ROLE_SUPPLEMENTARY, ROLE_COMMENTARY, ROLE_DUB,
    ROLE_DESCRIPTION, ROLE_SIGN, ROLE_METADATA, ROLE_SUBTITLE, ROLE_CAPTION, ROLE_FORCED
};

typedef struct {
    int32_t id, mime, content, codecs, language, label, bandwidth, width, height;
} metadata_attributes;

typedef struct {
    const uint8_t *value;
    int32_t length;
} attribute_text;

typedef struct {
    mpd_dash_metadata *result;
    int32_t *roles;
    int32_t role_capacity;
    uint8_t *scratch;
    int32_t scratch_capacity;
    uint32_t role_flags;
} metadata_output;

static_assert(sizeof(mpd_dash_metadata) == 64, "DASH track metadata ABI");

static int32_t metadata_id_at(dash_xml_view view, int32_t element)
{
    int32_t id = 0;
    for (int32_t a = element + 1; a < view.token_count && view.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
        if (view.names[a].namespace_id == 0 && dash_xml_name_is(view, a, "id", 2))
            id = a;
    }
    return id;
}

static metadata_attributes metadata_attributes_at(dash_xml_view view, int32_t element)
{
    metadata_attributes result = {0};
    if (element == 0)
        return result;

    for (int32_t a = element + 1; a < view.token_count && view.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
        if (view.names[a].namespace_id != 0)
            continue;

        switch (view.names[a].local_length) {
        case 2:
            if (dash_xml_name_is(view, a, "id", 2))
                result.id = a;
            break;
        case 4:
            if (dash_xml_name_is(view, a, "lang", 4))
                result.language = a;
            break;
        case 5:
            if (dash_xml_name_is(view, a, "label", 5))
                result.label = a;
            else if (dash_xml_name_is(view, a, "width", 5))
                result.width = a;
            break;
        case 6:
            if (dash_xml_name_is(view, a, "codecs", 6))
                result.codecs = a;
            else if (dash_xml_name_is(view, a, "height", 6))
                result.height = a;
            break;
        case 8:
            if (dash_xml_name_is(view, a, "mimeType", 8))
                result.mime = a;
            break;
        case 9:
            if (dash_xml_name_is(view, a, "bandwidth", 9))
                result.bandwidth = a;
            break;
        case 11:
            if (dash_xml_name_is(view, a, "contentType", 11))
                result.content = a;
            break;
        }
    }

    return result;
}

static int read_metadata_text(dash_xml_view view, int32_t attribute, metadata_output *output, attribute_text *text)
{
    *text = (attribute_text){0};
    if (attribute == 0)
        return 0;

    int32_t offset = view.tokens[attribute].offset;
    int32_t length = view.tokens[attribute].length;
    if (offset < 0 || length < 0 || offset > view.text_length - length)
        return INVALID;

    const uint8_t *source = view.text + offset;
    *text = (attribute_text){source, length};
    if (mpd_find_either_byte(source, source + length, '&', '&') != source + length) {
        int32_t decoded = mpd_decode_dash_xml_value_utf8(source, length, output->scratch, output->scratch_capacity, 1);
        if (decoded == -2) {
            output->result->scratch_required = length;
            return METADATA_SCRATCH;
        }
        if (decoded < 0)
            return INVALID;

        *text = (attribute_text){output->scratch, decoded};
    }

    return 0;
}

static attribute_text trim_descriptor(attribute_text text)
{
    if (text.length <= 0)
        return text;
    const uint8_t *end = text.value + text.length;
    mpd_trim_utf8(&text.value, &end);
    text.length = (int32_t)(end - text.value);
    return text;
}

static int metadata_prefix(attribute_text text, const char *literal, int32_t length)
{
    if (text.length < length)
        return 0;

    for (int32_t i = 0; i < length; ++i) {
        unsigned ch = text.value[i];
        if (ch - 'A' <= 'Z' - 'A')
            ch += 'a' - 'A';
        if (ch != (unsigned)literal[i])
            return 0;
    }

    return 1;
}

#define META_EQUALS(text, literal) ((text).length == (int32_t)(sizeof(literal) - 1) &&     metadata_prefix((text), (literal), (int32_t)(sizeof(literal) - 1)))

static int role_for_value(attribute_text value)
{
    if (META_EQUALS(value, "forced-subtitle") || META_EQUALS(value, "forced")) return ROLE_FORCED;
    if (META_EQUALS(value, "subtitles") || META_EQUALS(value, "subtitle")) return ROLE_SUBTITLE;
    if (META_EQUALS(value, "caption")) return ROLE_CAPTION;
    if (META_EQUALS(value, "description")) return ROLE_DESCRIPTION;
    if (META_EQUALS(value, "sign")) return ROLE_SIGN;
    if (META_EQUALS(value, "metadata")) return ROLE_METADATA;
    if (META_EQUALS(value, "main")) return ROLE_MAIN;
    if (META_EQUALS(value, "alternate")) return ROLE_ALTERNATE;
    if (META_EQUALS(value, "supplementary")) return ROLE_SUPPLEMENTARY;
    if (META_EQUALS(value, "commentary")) return ROLE_COMMENTARY;
    if (META_EQUALS(value, "dub")) return ROLE_DUB;
    return ROLE_NONE;
}

static int primary_role(uint32_t flags)
{
    if (flags == 0)
        return ROLE_NONE;

    static const uint8_t priority[] = {
        ROLE_FORCED, ROLE_SUBTITLE, ROLE_CAPTION, ROLE_DESCRIPTION, ROLE_SIGN, ROLE_METADATA,
        ROLE_MAIN, ROLE_ALTERNATE, ROLE_SUPPLEMENTARY, ROLE_COMMENTARY, ROLE_DUB
    };
    for (size_t i = 0; i < sizeof priority; ++i) {
        if (flags & (1u << priority[i]))
            return priority[i];
    }

    return ROLE_NONE;
}

static int read_track_descriptors(dash_xml_view view, int32_t scope, int is_adaptation, metadata_output *output)
{
    if (scope == 0)
        return 0;

    int32_t end = content_end(view, scope);
    if (end < 0)
        return INVALID;

    for (int32_t child = scope + 1; child < end;) {
        int32_t kind = dash_xml_element_kind(view, child);
        int role = kind == MPD_DASH_ROLE;
        int accessibility = is_adaptation && kind == MPD_DASH_ACCESSIBILITY;
        int trick = is_adaptation && (kind == MPD_DASH_ESSENTIALPROPERTY || kind == MPD_DASH_SUPPLEMENTALPROPERTY);
        if ((role || accessibility || trick) && !dash_xml_resolve_to_zero(view, child)) {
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

            attribute_text scheme_text;
            int status = read_metadata_text(view, scheme, output, &scheme_text);
            if (status != 0)
                return status;

            if (trick) {
                if (META_EQUALS(scheme_text, "http://dashif.org/guidelines/trickmode"))
                    output->result->flags |= OMIT_ADAPTATION;
            } else {
                int dash_scheme = META_EQUALS(scheme_text, "urn:mpeg:dash:role:2011");
                int blank_scheme = trim_descriptor(scheme_text).length == 0;
                int tva_scheme = accessibility && META_EQUALS(scheme_text, "urn:tva:metadata:cs:audiopurposecs:2007");
                if (role || dash_scheme || tva_scheme) {
                    attribute_text value_text;
                    status = read_metadata_text(view, value, output, &value_text);
                    if (status != 0)
                        return status;

                    value_text = trim_descriptor(value_text);
                    if (role && value_text.length > 0) {
                        int32_t index = output->result->role_count++;
                        if (index < output->role_capacity)
                            output->roles[index] = value;
                        if (dash_scheme || blank_scheme) {
                            int known = role_for_value(value_text);
                            if (known != ROLE_NONE)
                                output->role_flags |= 1u << known;
                        }
                    } else if (accessibility && ((dash_scheme && META_EQUALS(value_text, "description")) ||
                               (tva_scheme && META_EQUALS(value_text, "1")))) {
                        output->role_flags |= 1u << ROLE_DESCRIPTION;
                    }
                }
            }
        }

        child = dash_xml_next_child(view.tokens, view.names, child, end);
        if (child < 0)
            return INVALID;
    }

    return 0;
}

static int metadata_integer_space(uint8_t value)
{
    return value == ' ' || (value >= '\t' && value <= '\r');
}

static int read_metadata_integer(dash_xml_view view, int32_t attribute, int64_t *result, metadata_output *output)
{
    attribute_text text;
    int status = read_metadata_text(view, attribute, output, &text);
    if (status != 0)
        return status;

    int32_t first = 0;
    while (first < text.length && metadata_integer_space(text.value[first]))
        ++first;
    while (text.length > first && metadata_integer_space(text.value[text.length - 1]))
        --text.length;

    if (first == text.length)
        return METADATA_NUMBER;

    int negative = text.value[first] == '-';
    if (negative || text.value[first] == '+')
        ++first;

    if (first == text.length)
        return METADATA_NUMBER;

    if (text.length - first <= 18) {
        int64_t magnitude;
        if (!mpd_read_short_decimal(text.value + first, text.value + text.length, &magnitude))
            return METADATA_NUMBER;
        *result = negative ? -magnitude : magnitude;
        return 0;
    }

    uint64_t value = 0;
    uint64_t limit = (uint64_t)INT64_MAX + (unsigned)negative;
    int overflow = 0;
    for (; first < text.length; ++first) {
        unsigned digit = (unsigned)text.value[first] - '0';
        if (digit > 9)
            return METADATA_NUMBER;
        if (value > (limit - digit) / 10u)
            overflow = 1;
        if (!overflow)
            value = value * 10u + digit;
    }
    if (overflow)
        return METADATA_OVERFLOW;

    *result = negative ? (value == limit ? INT64_MIN : -(int64_t)value) : (int64_t)value;
    return 0;
}

static int32_t track_metadata(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t period, int32_t adaptation, int32_t representation,
    mpd_dash_metadata *result, int32_t *roles, int32_t role_capacity, uint8_t *scratch, int32_t scratch_capacity,
    mpd_dash_metadata_cache *cache)
{
    if (!text || text_length < 0 || !tokens || !names || token_count <= 0 || !result ||
        role_capacity < 0 || (!roles && role_capacity > 0) || scratch_capacity < 0 || (!scratch && scratch_capacity > 0))
        return INVALID;

    dash_xml_view view = {text, tokens, names, text_length, token_count};
    if (period <= 0 || content_end(view, period) < 0 || adaptation <= 0 || content_end(view, adaptation) < 0 ||
        representation < 0 || (representation > 0 && content_end(view, representation) < 0))
        return INVALID;

    *result = (mpd_dash_metadata){0};
    metadata_output output = {result, roles, role_capacity, scratch, scratch_capacity, 0};

    metadata_attributes set = metadata_attributes_at(view, adaptation);
    metadata_attributes rep = metadata_attributes_at(view, representation);
    result->period_id = metadata_id_at(view, period);
    result->adaptation_id = set.id;
    result->representation_id = rep.id;
    result->mime_type = rep.mime ? rep.mime : set.mime;
    result->content_type = set.content;
    result->codecs = rep.codecs ? rep.codecs : set.codecs;
    result->language = rep.language ? rep.language : set.language;
    result->label = set.label;
    result->flags = (representation > 0 ? HAS_REPRESENTATION : 0) | (rep.mime == 0 ? INHERITED_MIME : 0);

    attribute_text mime;
    int status = read_metadata_text(view, set.mime, &output, &mime);
    if (status != 0)
        return status;

    if (metadata_prefix(mime, "image/", 6))
        result->flags |= OMIT_ADAPTATION;

    if (rep.mime == 0 && mime.length == 0) {
        attribute_text content;
        status = read_metadata_text(view, set.content, &output, &content);
        if (status != 0)
            return status;
        if (META_EQUALS(content, "text"))
            result->flags |= TEXT_MIME;
    }

    int64_t set_bandwidth = 0, rep_bandwidth = 0, width = 0, height = 0;
    const int32_t width_attribute = rep.width ? rep.width : set.width;
    const int32_t height_attribute = rep.height ? rep.height : set.height;
    if ((set.bandwidth != 0 && (status = read_metadata_integer(view, set.bandwidth, &set_bandwidth, &output)) != 0) ||
        (rep.bandwidth != 0 && (status = read_metadata_integer(view, rep.bandwidth, &rep_bandwidth, &output)) != 0) ||
        (width_attribute && (status = read_metadata_integer(view, width_attribute, &width, &output)) != 0) ||
        (height_attribute && (status = read_metadata_integer(view, height_attribute, &height, &output)) != 0))
        return status;

    if (width < INT32_MIN || width > INT32_MAX || height < INT32_MIN || height > INT32_MAX)
        return METADATA_OVERFLOW;

    result->bandwidth = rep_bandwidth > 0 ? rep_bandwidth : set_bandwidth > 0 ? set_bandwidth : 0;
    result->width = (int32_t)width;
    result->height = (int32_t)height;

    if (cache && cache->adaptation == adaptation && scratch_capacity >= cache->scratch_capacity) {
        const int32_t count = cache->role_count < role_capacity ? cache->role_count : role_capacity;
        if (count > 0 && roles != cache->roles)
            __builtin_memcpy(roles, cache->roles, (size_t)count * sizeof(*roles));
        result->role_count = cache->role_count;
        result->flags |= cache->flags;
        output.role_flags = cache->role_flags;
        if (role_capacity >= result->role_count)
            cache->roles = roles;
    } else {
        if (cache)
            cache->adaptation = 0;
        status = read_track_descriptors(view, adaptation, 1, &output);
        if (status != 0)
            return status;
        if (cache && result->role_count <= role_capacity) {
            cache->adaptation = adaptation;
            cache->roles = roles;
            cache->role_count = result->role_count;
            cache->scratch_capacity = scratch_capacity;
            cache->flags = result->flags & OMIT_ADAPTATION;
            cache->role_flags = output.role_flags;
        }
    }
    if ((status = read_track_descriptors(view, representation, 0, &output)) != 0)
        return status;

    result->role = primary_role(output.role_flags);
    return 0;
}

int32_t mpd_dash_track_metadata_utf8(const uint8_t *text, int32_t text_length, const mpd_xml_token *tokens,
    const mpd_xml_resolved *names, int32_t token_count, int32_t period, int32_t adaptation, int32_t representation,
    mpd_dash_metadata *result, int32_t *roles, int32_t role_capacity, uint8_t *scratch, int32_t scratch_capacity)
{
    return track_metadata(text, text_length, tokens, names, token_count, period, adaptation, representation,
        result, roles, role_capacity, scratch, scratch_capacity, NULL);
}

int32_t mpd_dash_track_supplemental_codecs_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal)
{
    if (!snapshot || !snapshot->tokens || !snapshot->names || !snapshot->tracks ||
        ordinal < 0 || ordinal >= snapshot->document.track_count)
        return MPD_DASH_INVALID;

    const mpd_dash_document *document = &snapshot->document;
    if (!document->source || document->source_length <= 0)
        return MPD_DASH_INVALID;
    const dash_xml_view view = {document->source, snapshot->tokens, snapshot->names,
        document->source_length, document->token_count};
    const int32_t representation = snapshot->tracks[ordinal].representation;
    const int32_t end = dash_xml_content_end(view.tokens, view.names, view.token_count, representation);
    if (end < 0 || dash_xml_element_kind(view, representation) != MPD_DASH_REPRESENTATION)
        return MPD_DASH_INVALID;

    enum { scte214_namespace = 6 };
    static const char name[] = "supplementalCodecs";
    for (int32_t a = representation + 1; a < end && view.tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
        if (view.names[a].namespace_id == scte214_namespace && dash_xml_name_is(view, a, name, sizeof(name) - 1))
            return a;
    }
    return 0;
}

int32_t mpd_dash_track_metadata_cached_utf8(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    mpd_dash_metadata *result, int32_t *roles, int32_t role_capacity, uint8_t *scratch, int32_t scratch_capacity,
    mpd_dash_metadata_cache *cache)
{
    if (!snapshot || !snapshot->tracks || ordinal < 0 || ordinal >= snapshot->document.track_count || !cache)
        return INVALID;
    if (cache->snapshot != snapshot)
        *cache = (mpd_dash_metadata_cache){.snapshot = snapshot};
    const mpd_dash_track track = snapshot->tracks[ordinal];
    const mpd_dash_document *document = &snapshot->document;
    return track_metadata(document->source, document->source_length, snapshot->tokens, snapshot->names,
        document->token_count, track.period, track.adaptation, track.representation,
        result, roles, role_capacity, scratch, scratch_capacity, cache);
}

#undef META_EQUALS
