#ifndef MPD_DASH_XML_NESTING_H
#define MPD_DASH_XML_NESTING_H

#include "../mpd-dash-utf8.h"
#include "../mpd-utf8.h"

typedef struct {
    mpd_xml_name *stack;
    int32_t depth, max_depth;
    bool root_seen, doctype_seen;
} dash_xml_nesting;

static inline bool dash_xml_token_fits(int32_t length, const mpd_xml_token *token)
{
    return (uint32_t)token->offset <= (uint32_t)length &&
        (uint32_t)token->length <= (uint32_t)(length - token->offset);
}

// The caller has checked the token's content span. Lexer-created name spans
// can also be reused once their storage is known to be independent.
static inline int32_t dash_xml_check_nesting(const uint8_t *source, int32_t length,
    const mpd_xml_token *token, dash_xml_nesting *state, bool known_spans)
{
    switch (token->kind) {
    case MPD_XML_OPEN:
    case MPD_XML_CLOSE: {
        const int32_t name = token->name_offset, size = token->name_length;
        if (!known_spans && ((uint32_t)name >= (uint32_t)length || size <= 0 || size > length - name))
            return MPD_DASH_INVALID;
        if (token->kind == MPD_XML_OPEN) {
            if (state->depth == 0) {
                if (state->root_seen)
                    return MPD_DASH_INVALID;
                state->root_seen = true;
            }
            if (state->depth >= state->max_depth)
                return MPD_DASH_DEPTH;
            if (!(token->flags & MPD_XML_EMPTY))
                state->stack[state->depth++] = (mpd_xml_name){name, size};
        } else {
            if (state->depth == 0)
                return MPD_DASH_INVALID;
            const mpd_xml_name opening = state->stack[--state->depth];
            if (opening.length != size)
                return MPD_DASH_INVALID;
            for (int32_t i = 0; i < size; ++i) {
                if (source[opening.offset + i] != source[name + i])
                    return MPD_DASH_INVALID;
            }
        }
        break;
    }
    case MPD_XML_TEXT:
        if (state->depth == 0) {
            for (int32_t i = 0; i < token->length; ++i) {
                if (!mpd_xml_space(source[token->offset + i]))
                    return MPD_DASH_INVALID;
            }
        }
        break;
    case MPD_XML_CDATA:
        if (state->depth == 0)
            return MPD_DASH_INVALID;
        break;
    case MPD_XML_DOCTYPE:
        if (state->root_seen || state->doctype_seen)
            return MPD_DASH_INVALID;
        state->doctype_seen = true;
        break;
    case MPD_XML_ATTRIBUTE:
    case MPD_XML_COMMENT:
    case MPD_XML_PI:
        break;
    default:
        return MPD_DASH_INVALID;
    }
    return 0;
}

static inline bool dash_xml_closed_root(const dash_xml_nesting *state)
{
    return state->depth == 0 && state->root_seen;
}

int32_t mpd_scan_dash_xml_document_utf8(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity);
int32_t dash_resolve_document_xml_names(const uint8_t *source, int32_t length, const mpd_xml_token *tokens,
    int32_t count, mpd_xml_resolved *output, mpd_xml_binding *scope, int32_t scope_capacity,
    mpd_xml_name *nesting_stack, int32_t max_depth, uint32_t *content_flags, bool *has_xlink, bool known_spans);

enum { dash_xml_needs_cleaning = -100 };

typedef enum {
    dash_c0_invalid_utf8, dash_c0_multiple, dash_c0_single, dash_c0_single_valid_xml
} dash_c0_scan;

dash_c0_scan dash_check_c0_cleanup(const uint8_t *source, int32_t length, int32_t first_control);

typedef struct {
    const uint8_t *repeat_records;
    int32_t repeat_count;
    bool sparse;
} dash_xml_projection;

int32_t dash_read_snapshot_document(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const dash_xml_projection *projection, bool sparse, bool *characters_valid,
    uint32_t *content_flags, mpd_dash_document *result);

#endif
