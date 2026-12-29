#include "dash-xml-nesting.h"
#include "dash-live-internal.h"
#include "dash-plan-internal.h"
#include "../mpd-bytes.h"

enum {
    NS_DASH = 1,
    NS_XML = 2,
    NS_XMLNS = 3,
    NS_XLINK = 4,
    NS_CENC = 5,
    NS_PLAYREADY = 8,
    NS_MAS = 10,
    NS_SCTE35 = 11
};

enum {
    SMALL_ATTRIBUTE_LIMIT = 16,
    DUPLICATE_ATTRIBUTE = -2,
    NAMESPACE_CAPACITY = -3,
    ACTIVE_SCOPE_CAPACITY = -7
};

typedef struct {
    int32_t offset, length, prefix_length;
} qname;

typedef struct {
    int32_t offset, length, namespace_id;
} prefix_lookup;

static int name_is(const uint8_t *name, int32_t length, const char *ascii, int32_t count)
{
    if (length != count)
        return 0;

    for (int32_t i = 0; i < count; ++i) {
        if (name[i] != (uint8_t)ascii[i])
            return 0;
    }
    return 1;
}

// Name spans were checked in resolve_xml_names. Check the additional QName
// restrictions and separate the local part from its optional prefix.
static int split_qname(const uint8_t *source, const mpd_xml_token *token, qname *name)
{
    const int32_t first = token->name_offset;
    const int32_t count = token->name_length;
    const uint8_t *raw = source + first;
    mpd_profile_work("qname.input", count);
    int32_t colon = 0;
    while (colon < count && raw[colon] != ':')
        ++colon;

    if (colon == count) {
        mpd_profile_work(count == 1 ? "qname.one" : "qname.plain", count);
        name->offset = first;
        name->length = count;
        name->prefix_length = 0;
        return 1;
    }

    int32_t local = colon + 1;
    mpd_profile_work("qname.colon", local);
    if (colon == 0 || local == count) {
        mpd_profile_work("qname.reject", count - local);
        return 0;
    }

    uint32_t start;
    if (!mpd_read_utf8_scalar(raw + local, count - local, &start)) {
        mpd_profile_work("qname.reject", count - local);
        return 0;
    }
    if (start == '-' || start == '.' || start - '0' <= 9 || start == 0xb7 ||
        start - 0x300u <= 0x6f || start - 0x203fu <= 1) {
        mpd_profile_work("qname.reject", count - local);
        return 0;
    }

    for (int32_t i = local; i < count; ++i) {
        if (raw[i] == ':') {
            mpd_profile_work("qname.reject", count - local);
            return 0;
        }
    }

    mpd_profile_work("qname.local", count - local);
    name->offset = first + local;
    name->length = count - local;
    name->prefix_length = colon;
    return 1;
}

static int32_t find_namespace(const uint8_t *source, int32_t offset, int32_t length,
                              const mpd_xml_binding *scope, int32_t binding_index, int32_t repairs)
{
    const uint8_t *prefix = source + offset;
    for (; binding_index >= 0; binding_index = scope[binding_index].opening_token) {
        const mpd_xml_binding *binding = scope + binding_index;
        if (binding->length != length)
            continue;

        const uint8_t *candidate = source + binding->offset;
        int32_t i = 0;
        while (i < length && candidate[i] == prefix[i])
            ++i;
        if (i == length)
            return binding->namespace_id;
    }

    if (name_is(prefix, length, "xml", 3))
        return NS_XML;
    if ((repairs & 2) && name_is(prefix, length, "cenc", 4))
        return NS_CENC;
    if ((repairs & 4) && name_is(prefix, length, "mspr", 4))
        return NS_PLAYREADY;
    if ((repairs & 8) && name_is(prefix, length, "mas", 3))
        return NS_MAS;
    if ((repairs & 16) && name_is(prefix, length, "xlink", 5))
        return NS_XLINK;
    if ((repairs & 32) && name_is(prefix, length, "scte35", 6))
        return NS_SCTE35;

    return -1;
}

static int32_t resolve_prefix(const uint8_t *source, int32_t offset, int32_t length,
    const mpd_xml_binding *scope, int32_t last_binding, int32_t repairs, prefix_lookup cached[2])
{
    for (int32_t i = 0; i < 2; ++i) {
        if (length == cached[i].length &&
            mpd_matching_prefix(source + offset, source + cached[i].offset, (size_t)length) == (size_t)length)
            return cached[i].namespace_id;
    }
    const int32_t ns = find_namespace(source, offset, length, scope, last_binding, repairs);
    if (ns >= 0) {
        cached[1] = cached[0];
        cached[0] = (prefix_lookup){offset, length, ns};
    }
    return ns;
}

static bool distinct_large_attributes(const uint8_t *source, mpd_xml_resolved *names, int32_t first, int32_t end);

static int32_t dash_element_kind(const uint8_t *source, const qname *name)
{
    const uint8_t *local = source + name->offset;
    switch (name->length) {
    case 1:
        if (name_is(local, 1, "S", 1))
            return MPD_DASH_TIMELINEENTRY;
        break;
    case 3:
        if (name_is(local, 3, "MPD", 3))
            return MPD_DASH_MPD;
        break;
    case 4:
        if (name_is(local, 4, "Role", 4))
            return MPD_DASH_ROLE;
        break;
    case 5:
        if (name_is(local, 5, "Event", 5))
            return MPD_DASH_EVENT;
        break;
    case 6:
        if (name_is(local, 6, "Period", 6))
            return MPD_DASH_PERIOD;
        break;
    case 7:
        if (name_is(local, 7, "BaseURL", 7))
            return MPD_DASH_BASEURL;
        break;
    case 8:
        if (name_is(local, 8, "Location", 8))
            return MPD_DASH_LOCATION;
        break;
    case 9:
        if (name_is(local, 9, "UTCTiming", 9))
            return MPD_DASH_UTCTIMING;
        break;
    case 10:
        if (name_is(local, 10, "SegmentURL", 10))
            return MPD_DASH_SEGMENTURL;
        break;
    case 11:
        if (name_is(local, 11, "EventStream", 11))
            return MPD_DASH_EVENTSTREAM;
        if (name_is(local, 11, "SegmentList", 11))
            return MPD_DASH_SEGMENTLIST;
        if (name_is(local, 11, "SegmentBase", 11))
            return MPD_DASH_SEGMENTBASE;
        break;
    case 13:
        if (name_is(local, 13, "AdaptationSet", 13))
            return MPD_DASH_ADAPTATIONSET;
        if (name_is(local, 13, "Accessibility", 13))
            return MPD_DASH_ACCESSIBILITY;
        break;
    case 14:
        if (name_is(local, 14, "Representation", 14))
            return MPD_DASH_REPRESENTATION;
        if (name_is(local, 14, "Initialization", 14))
            return MPD_DASH_INITIALIZATION;
        break;
    case 15:
        if (name_is(local, 15, "SegmentTemplate", 15))
            return MPD_DASH_SEGMENTTEMPLATE;
        if (name_is(local, 15, "SegmentTimeline", 15))
            return MPD_DASH_SEGMENTTIMELINE;
        break;
    case 17:
        if (name_is(local, 17, "ContentProtection", 17))
            return MPD_DASH_CONTENTPROTECTION;
        if (name_is(local, 17, "EssentialProperty", 17))
            return MPD_DASH_ESSENTIALPROPERTY;
        break;
    case 19:
        if (name_is(local, 19, "RepresentationIndex", 19))
            return MPD_DASH_REPRESENTATIONINDEX;
        break;
    case 20:
        if (name_is(local, 20, "SupplementalProperty", 20))
            return MPD_DASH_SUPPLEMENTALPROPERTY;
        break;
    case 25:
        if (name_is(local, 25, "AudioChannelConfiguration", 25))
            return MPD_DASH_AUDIOCHANNELCONFIGURATION;
        break;
    }
    return MPD_DASH_OTHER;
}

static int has_previous_attribute(const uint8_t *source, const mpd_xml_resolved *previous,
    const mpd_xml_resolved *current)
{
    const uint8_t *local = source + current->local_offset;
    for (; previous < current; ++previous) {
        if (previous->namespace_id != current->namespace_id ||
            previous->local_length != current->local_length)
            continue;

        int32_t i = 0;
        const uint8_t *other = source + previous->local_offset;
        while (i < current->local_length && other[i] == local[i])
            ++i;
        if (i == current->local_length)
            return 1;
    }

    return 0;
}

// Declaration IDs use namespace + 1, with zero meaning an ordinary attribute.
// The token stream has already passed lexical and structural validation.
// The optional verification bit asks the resolver to check small attribute groups.
static int32_t resolve_dash_xml_names(
    const uint8_t *source, int32_t length, const mpd_xml_token *tokens, int32_t count,
    mpd_xml_resolved *output, mpd_xml_binding *scope,
    int32_t repairs, int32_t scope_capacity, uint32_t *content_flags, bool *has_xlink)
{
    if (scope_capacity <= 0 || !source || length <= 0 || !tokens || count <= 0 ||
        !output || !scope)
        return -1;

    int32_t default_namespace = repairs & 1;
    int duplicate = 0;
    int32_t used = 0;
    int32_t last_binding = -1;
    int32_t index = 0;
    prefix_lookup cached[2] = {0};
    while (index < count) {
        int32_t kind = tokens[index].kind;
        if (kind == MPD_XML_CLOSE) {
            if (used == 0)
                return -1;

            if (scope[used - 1].length != -1)
                cached[0].length = cached[1].length = 0;

            do {
                --used;
            } while (scope[used].length != -1);
            default_namespace = scope[used].offset;
            last_binding = scope[used].namespace_id;
            output[scope[used].opening_token].after_token = ++index;
            continue;
        }

        if (kind != MPD_XML_OPEN) {
            ++index;
            continue;
        }

        if (used >= scope_capacity)
            return ACTIVE_SCOPE_CAPACITY;

        const int32_t attribute_limit = output[index].after_token;
        const bool has_declarations = attribute_limit < 0;
        const int32_t end = has_declarations ? -attribute_limit : attribute_limit;
        const bool empty = (tokens[index].flags & MPD_XML_EMPTY) != 0;
        const int32_t marker = used;
        if (!empty || has_declarations) {
            // Only a scope used by descendants or changed by a declaration
            // needs to save and restore its inherited bindings.
            scope[used++] = (mpd_xml_binding){default_namespace, -1, last_binding, index};
        }
        const int32_t first_declaration = has_declarations ? output[index].namespace_id : end;
        for (int32_t attr = first_declaration; attr < end; ++attr) {
            int32_t declaration = output[attr].namespace_id;
            if (declaration == 0)
                continue;

            int32_t ns = (int32_t)((uint32_t)declaration - 1);
            qname name;
            if (ns == NS_XMLNS || !split_qname(source, &tokens[attr], &name))
                return -1;

            if (name.prefix_length == 0) {
                if (ns == NS_XML)
                    return -1;
                default_namespace = ns;
                continue;
            }

            const uint8_t *prefix = source + name.offset;
            if (name_is(prefix, name.length, "xmlns", 5) || ns == 0 ||
                (name_is(prefix, name.length, "xml", 3) != (ns == NS_XML)))
                return -1;
            if (used >= scope_capacity)
                return ACTIVE_SCOPE_CAPACITY;

            scope[used].offset = name.offset;
            scope[used].length = name.length;
            scope[used].namespace_id = ns;
            scope[used].opening_token = last_binding;
            last_binding = used;
            ++used;
            cached[0].length = cached[1].length = 0;
        }

        // All declarations on the element take effect before any name is resolved.
        qname element;
        if (!split_qname(source, &tokens[index], &element))
            return -1;

        int32_t ns = default_namespace;
        if (element.prefix_length != 0) {
            ns = resolve_prefix(source, tokens[index].name_offset, element.prefix_length,
                                scope, last_binding, repairs, cached);
            if (ns == -1)
                return -1;
        }

        output[index].namespace_id = ns;
        output[index].local_offset = element.offset;
        output[index].local_length = element.length;
        output[index].kind = ns == NS_DASH ? dash_element_kind(source, &element) : 0;
        int32_t attribute_count = end - index - 1;
        int check_attributes = !duplicate &&
            attribute_count > 1 && attribute_count <= SMALL_ATTRIBUTE_LIMIT;
        uint32_t seen = 0;
        for (int32_t attr = index + 1; attr < end; ++attr) {
            qname name;
            if (!split_qname(source, &tokens[attr], &name))
                return -1;

            int32_t attr_ns = 0; // Default namespace never applies to unprefixed attributes.
            int32_t declaration = attr >= first_declaration ? output[attr].namespace_id : 0;
            if (declaration != 0) {
                attr_ns = NS_XMLNS;
            } else if (name.prefix_length != 0) {
                attr_ns = resolve_prefix(source, tokens[attr].name_offset, name.prefix_length,
                                         scope, last_binding, repairs, cached);
                if (attr_ns == -1)
                    return -1;
                if (attr_ns == NS_XLINK && has_xlink)
                    *has_xlink = true;
            }

            output[attr].namespace_id = attr_ns;
            output[attr].local_offset = name.offset;
            output[attr].local_length = name.length;
            if (check_attributes) {
                // Equal expanded names always have the same bit. Confirm collisions against the exact names.
                uint32_t bucket = ((uint32_t)name.length * 17 + source[name.offset] +
                    (uint32_t)attr_ns * 7) & 31;
                uint32_t bit = 1u << bucket;
                if ((seen & bit) && has_previous_attribute(source, output + index + 1, output + attr)) {
                    duplicate = 1;
                    check_attributes = 0;
                }
                seen |= bit;
            }
        }

        if (output[index].kind == MPD_DASH_ESSENTIALPROPERTY && content_flags &&
            !(*content_flags & required_url_parameters_tag) &&
            dash_xml_uses_url_parameter_scheme((dash_xml_view){source, tokens, output, length, end}, index))
            *content_flags |= required_url_parameters_tag;

        if (!duplicate && attribute_count > SMALL_ATTRIBUTE_LIMIT &&
            !distinct_large_attributes(source, output, index + 1, end))
            duplicate = 1;

        if (empty) {
            output[index].after_token = end;
            if (has_declarations) {
                if (used > marker + 1)
                    cached[0].length = cached[1].length = 0;
                used = marker;
                default_namespace = scope[marker].offset;
                last_binding = scope[marker].namespace_id;
            }
        }
        index = end;
    }

    // QName and binding errors take precedence over duplicate attributes.
    if (used != 0)
        return -1;

    return duplicate ? DUPLICATE_ATTRIBUTE : 0;
}

enum { NS_COUNT = 12, XML_ATTRIBUTE_VALUE = 1, XML_TEXT_VALUE = 0 };

int32_t mpd_validate_dash_xml_value_utf8(const uint8_t *source, int32_t length, int32_t mode);

static const char *const namespace_uris[NS_COUNT] = {
    "", "urn:mpeg:dash:schema:mpd:2011", "http://www.w3.org/XML/1998/namespace",
    "http://www.w3.org/2000/xmlns/", "http://www.w3.org/1999/xlink", "urn:mpeg:cenc:2013",
    "urn:scte:dash:scte214-extensions", "urn:dashif:org:clearkey", "urn:microsoft:playready",
    "https://dashif.org/CPS", "urn:mpeg:dash:schema:mas:2011", "urn:scte:scte35:2013:xml"
};
static const uint8_t namespace_lengths[NS_COUNT] = {0, 29, 36, 29, 28, 18, 32, 23, 23, 22, 29, 24};

static bool ascii_equal(const uint8_t *text, const char *literal, int32_t length, bool fold)
{
    return mpd_match_ascii_prefix(text, (size_t)length, literal, (size_t)length, fold);
}

static bool uri_literal(const uint8_t *text, int32_t length, const char *literal, int32_t size)
{
    int32_t cursor = 0;
    for (int32_t i = 0; i < size; ++i) {
        if (cursor >= length || mpd_next_dash_xml_scalar_utf8(text, length, &cursor, XML_ATTRIBUTE_VALUE) != literal[i])
            return false;
    }
    return cursor == length;
}

static bool same_uri(const uint8_t *left, int32_t left_length, const uint8_t *right, int32_t right_length)
{
    int32_t a = 0, b = 0;
    while (a < left_length && b < right_length) {
        int32_t scalar = mpd_next_dash_xml_scalar_utf8(left, left_length, &a, XML_ATTRIBUTE_VALUE);
        if (scalar < 0 || scalar != mpd_next_dash_xml_scalar_utf8(right, right_length, &b, XML_ATTRIBUTE_VALUE))
            return false;
    }
    return a == left_length && b == right_length;
}

static int32_t classify_uri(const uint8_t *text, int32_t length, const mpd_xml_token *token,
    mpd_xml_binding *table, int32_t capacity, int32_t *unknown_count, mpd_xml_binding *first_unknown)
{
    const uint8_t *value = text + token->offset;
    int32_t size = token->length;
    for (int32_t id = 0; id < NS_COUNT; ++id) {
        if (size == namespace_lengths[id] && ascii_equal(value, namespace_uris[id], size, false))
            return id;
    }

    bool normalize = false;
    bool literal_ascii = true;
    for (int32_t i = 0; i < size && !normalize; ++i) {
        unsigned ch = value[i];
        normalize = ch < 0x20 || ch == '&';
        literal_ascii &= ch < 0x80 && ch != '<';
    }
    uint32_t hash = UINT32_C(2166136261);
    bool ascii = true;
    int32_t units = 0;
    if (!normalize && literal_ascii) {
        for (int32_t i = 0; i < size; ++i)
            hash = (hash ^ value[i]) * UINT32_C(16777619);
    } else {
        for (int32_t cursor = 0; cursor < size;) {
            int32_t scalar = mpd_next_dash_xml_scalar_utf8(value, size, &cursor, XML_ATTRIBUTE_VALUE);
            if (scalar < 0)
                return -1;
            ascii &= scalar <= 0x7f;
            hash = (hash ^ (uint32_t)scalar) * UINT32_C(16777619);
            ++units;
        }
    }
    if (normalize && ascii) {
        for (int32_t id = 0; id < NS_COUNT; ++id) {
            if (units == namespace_lengths[id] && uri_literal(value, size, namespace_uris[id], units))
                return id;
        }
    }

    if (*unknown_count == 0) {
        *first_unknown = (mpd_xml_binding){token->offset, size, NS_COUNT, (int32_t)hash};
        ++*unknown_count;
        return NS_COUNT;
    }

    if (first_unknown->namespace_id != 0) {
        const uint8_t *other = text + first_unknown->offset;
        if ((uint32_t)first_unknown->opening_token == hash &&
            ((size == first_unknown->length && mpd_matching_prefix(value, other, (size_t)size) == (size_t)size) ||
             same_uri(value, size, other, first_unknown->length)))
            return NS_COUNT;
        if (capacity == 1)
            return NAMESPACE_CAPACITY;
        for (int32_t i = 0; i < capacity; ++i)
            table[i].namespace_id = 0;
        table[(uint32_t)first_unknown->opening_token % (uint32_t)capacity] = *first_unknown;
        first_unknown->namespace_id = 0;
    }
    uint32_t slot = hash % (uint32_t)capacity;
    for (int32_t probe = 0; probe < capacity; ++probe) {
        mpd_xml_binding *entry = table + slot;
        if (entry->namespace_id == 0) {
            int32_t id = NS_COUNT + (*unknown_count)++;
            *entry = (mpd_xml_binding){token->offset, size, id, (int32_t)hash};
            return id;
        }
        if ((uint32_t)entry->opening_token == hash && entry->offset >= 0 && entry->length <= length - entry->offset) {
            const uint8_t *other = text + entry->offset;
            if ((size == entry->length && mpd_matching_prefix(value, other, (size_t)size) == (size_t)size) ||
                same_uri(value, size, other, entry->length))
                return entry->namespace_id;
        }
        if (++slot == (uint32_t)capacity)
            slot = 0;
    }
    return NAMESPACE_CAPACITY;
}

__attribute__((noinline))
static bool contains_long_reference(const uint8_t *text, int32_t length)
{
    const uint8_t *end = text + length;
    return mpd_find_either_byte(text, end, '&', '&') != end;
}

static bool contains_reference(const uint8_t *text, int32_t length)
{
    // Keep the vector setup out of the usual short attribute path.
    if (length >= 64)
        return contains_long_reference(text, length);
    for (int32_t i = 0; i < length; ++i) {
        if (text[i] == '&')
            return true;
    }
    return false;
}

// Count text and attribute lookups separately, including misses. A hit
// triggers a full XML value check, including the bytes after the first '&'.
#if defined(MPD_CORPUS_WORK)
static bool reference_in_value(const uint8_t *text, int32_t length, int32_t kind)
{
    const bool found = contains_reference(text, length);
    mpd_profile_work(kind == MPD_XML_TEXT ? "reference.text" : "reference.attribute", length);
    mpd_profile_work(length < 16 ? "reference.short" : length < 64 ? "reference.medium" : "reference.long", length);
    mpd_profile_work(found ? "reference.hit" : "reference.miss", length);
    if (found)
        mpd_profile_work("reference.checked", length);
    return found;
}
#else
#define reference_in_value(text, length, kind) contains_reference((text), (length))
#endif

static bool equal_name_bytes(const uint8_t *left, const uint8_t *right, int32_t length)
{
    for (int32_t i = 0; i < length; ++i) {
        if (left[i] != right[i])
            return false;
    }
    return true;
}

static bool distinct_large_attributes(const uint8_t *source, mpd_xml_resolved *names,
    int32_t first, int32_t end)
{
    // Attribute fields are available as bucket heads and links.
    for (int32_t i = first; i < end; ++i)
        names[i].after_token = 0;
    for (int32_t i = first; i < end; ++i) {
        mpd_xml_resolved *entry = names + i;
        uint32_t hash = UINT32_C(2166136261) ^ (uint32_t)entry->namespace_id;
        const uint8_t *local = source + entry->local_offset;
        for (int32_t j = 0; j < entry->local_length; ++j)
            hash = (hash ^ local[j]) * UINT32_C(16777619);
        mpd_xml_resolved *bucket = names + first + hash % (uint32_t)(end - first);
        for (int32_t next = bucket->after_token; next != 0; next = names[next - 1].kind) {
            const mpd_xml_resolved *other = names + next - 1;
            if (entry->namespace_id == other->namespace_id && entry->local_length == other->local_length &&
                equal_name_bytes(local, source + other->local_offset, entry->local_length))
                return false;
        }
        entry->kind = bucket->after_token;
        bucket->after_token = i + 1;
    }
    return true;
}

static inline int32_t resolve_xml_names(const uint8_t *source, int32_t length, const mpd_xml_token *tokens,
    int32_t count, mpd_xml_resolved *output, mpd_xml_binding *scope, int32_t scope_capacity,
    mpd_xml_name *nesting_stack, int32_t max_depth, uint32_t *content_flags, bool *has_xlink, bool known_spans)
{
    if (!source || length <= 0 || !tokens || count <= 0 || !output || !scope ||
        scope_capacity <= 0 || scope_capacity > INT32_MAX - NS_COUNT)
        return -1;

    int32_t root = -1;
    int32_t repairs = 0;
    int32_t unknown_count = 0;
    int32_t opening = -1;
    bool has_declarations = false;
    mpd_xml_binding first_unknown = {0};
    const int32_t intern_capacity = scope_capacity < count ? scope_capacity : count;
    dash_xml_nesting nesting = {.stack = nesting_stack, .max_depth = max_depth};
    const int32_t start = mpd_utf8_bom_size(source, length);
    static const char *const known_declarations[] = {
        "xmlns", "xmlns:cenc", "xmlns:mspr", "xmlns:mas", "xmlns:xlink", "xmlns:scte35"
    };
    static const uint8_t declaration_lengths[] = {5, 10, 10, 9, 11, 12};
    for (int32_t i = 0; i < count; ++i) {
        const mpd_xml_token *token = tokens + i;
        if (!known_spans && !dash_xml_token_fits(length, token))
            return -1;
        if (nesting_stack) {
            int32_t status = dash_xml_check_nesting(source, length, token, &nesting, known_spans);
            if (status < 0)
                return status;
        }
        const uint8_t *value = source + token->offset;
        int32_t kind = token->kind;
        if (kind != MPD_XML_ATTRIBUTE && opening >= 0) {
            // Until resolution fills after_token, its sign records whether
            // this contiguous attribute group contains declarations.
            output[opening].after_token = has_declarations ? -i : i;
            opening = -1;
        }
        if (kind == MPD_XML_TEXT) {
            if (reference_in_value(value, token->length, kind) &&
                mpd_validate_dash_xml_value_utf8(value, token->length, XML_TEXT_VALUE) < 0)
                return -1;
            continue;
        }
        if (kind != MPD_XML_OPEN && kind != MPD_XML_ATTRIBUTE && kind != MPD_XML_PI)
            continue;
        if (!known_spans && ((uint32_t)token->name_offset >= (uint32_t)length || token->name_length <= 0 ||
            token->name_length > length - token->name_offset))
            return -1;
        const uint8_t *name = source + token->name_offset;
        int32_t size = token->name_length;
        if (kind == MPD_XML_OPEN) {
            opening = i;
            has_declarations = false;
            if (root < 0) {
                root = i;
                repairs = size == 3 && ascii_equal(name, "MPD", size, false) ? 63 : 0;
            }
        } else if (kind == MPD_XML_PI) {
            if (size == 3 && ascii_equal(name, "xml", size, true) &&
                (token->offset != start || !ascii_equal(name, "xml", size, false)))
                return -1;
        } else if (kind == MPD_XML_ATTRIBUTE) {
            if (root < 0)
                return -1;
            if (repairs && i - root == 1) {
                for (int32_t a = i; a < count && tokens[a].kind == MPD_XML_ATTRIBUTE; ++a) {
                    const mpd_xml_token *attribute = tokens + a;
                    if (!known_spans && ((uint32_t)attribute->name_offset >= (uint32_t)length ||
                        (uint32_t)attribute->name_length > (uint32_t)(length - attribute->name_offset)))
                        return -1;
                    for (int32_t n = 0; n < 6; ++n) {
                        if (attribute->name_length == declaration_lengths[n] &&
                            ascii_equal(source + attribute->name_offset, known_declarations[n],
                                attribute->name_length, true))
                            repairs &= ~(1 << n);
                    }
                }
            }

            bool declaration = (size == 5 || (size > 5 && name[5] == ':')) && ascii_equal(name, "xmlns", 5, false);
            if (declaration) {
                // The second pass reads declaration IDs starting at this attribute.
                if (!has_declarations && opening >= 0)
                    output[opening].namespace_id = i;
                has_declarations = true;
                int32_t id = classify_uri(source, length, token, scope, intern_capacity, &unknown_count,
                    &first_unknown);
                if (id < 0)
                    return id;
                output[i].namespace_id = id + 1;
            } else {
                if (has_declarations)
                    output[i].namespace_id = 0;
                if (reference_in_value(value, token->length, kind) &&
                    mpd_validate_dash_xml_value_utf8(value, token->length, XML_ATTRIBUTE_VALUE) < 0)
                    return -1;
            }
        }
    }

    if (opening >= 0)
        output[opening].after_token = has_declarations ? -count : count;
    if (root < 0 || (nesting_stack && !dash_xml_closed_root(&nesting)))
        return -1;
    return resolve_dash_xml_names(source, length, tokens, count, output, scope, repairs, scope_capacity,
        content_flags, has_xlink);
}

int32_t mpd_resolve_dash_xml_names_utf8(const uint8_t *source, int32_t length, const mpd_xml_token *tokens,
    int32_t count, mpd_xml_resolved *output, mpd_xml_binding *scope, int32_t scope_capacity)
{
    const int32_t status = resolve_xml_names(source, length, tokens, count, output, scope, scope_capacity,
        NULL, 0, NULL, NULL, false);
    // Keep the standalone name resolver's existing error codes.
    return status == ACTIVE_SCOPE_CAPACITY ? -1 : status;
}

int32_t dash_resolve_document_xml_names(const uint8_t *source, int32_t length, const mpd_xml_token *tokens,
    int32_t count, mpd_xml_resolved *output, mpd_xml_binding *scope, int32_t scope_capacity,
    mpd_xml_name *nesting_stack, int32_t max_depth, uint32_t *content_flags, bool *has_xlink, bool known_spans)
{
    const int32_t status = resolve_xml_names(source, length, tokens, count, output, scope, scope_capacity,
        nesting_stack, max_depth, content_flags, has_xlink, known_spans);
    return status == ACTIVE_SCOPE_CAPACITY ? NAMESPACE_CAPACITY : status;
}
