#include "dash-xml-nesting.h"
#include "dash-plan-internal.h"
#include "../mpd-log-internal.h"

int32_t mpd_scan_dash_xml_sparse_document_utf8(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity);
int32_t dash_scan_sparse_timeline_document(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity, const dash_xml_projection *projection, bool characters_valid);
int32_t dash_scan_buffered_sparse_document(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity);
int32_t dash_scan_valid_buffered_document(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity, bool sparse);

static bool buffers_overlap(const void *first, size_t first_size, const void *second, size_t second_size)
{
    uintptr_t a = (uintptr_t)first, b = (uintptr_t)second;
    return a <= b ? b - a < first_size : a - b < second_size;
}

static int32_t read_document(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, typeof(&mpd_scan_dash_xml_document_utf8) scan,
    const dash_xml_projection *projection, bool *characters_valid, uint32_t *content_flags,
    mpd_dash_document *result)
{
    if (!result)
        return MPD_DASH_INVALID;

    *result = (mpd_dash_document){0};
    if (!source || length <= 0 || !workspace || max_items <= 0 ||
        !workspace->tokens || !workspace->names || workspace->token_capacity <= 0 ||
        !workspace->nesting || workspace->max_depth <= 0 || !workspace->scope || workspace->scope_capacity <= 0 ||
        workspace->track_capacity < 0 || (workspace->track_capacity != 0 && !workspace->tracks) ||
        (!projection && (workspace->clean_capacity < 0 || (workspace->clean_capacity != 0 && !workspace->clean))))
        return MPD_DASH_INVALID;

    int32_t count;
    const bool validated = characters_valid && *characters_valid;
    if (projection && projection->sparse) {
        count = dash_scan_sparse_timeline_document(source, length, workspace->tokens,
            workspace->token_capacity, projection, validated);
    } else if (validated) {
        count = dash_scan_valid_buffered_document(source, length, workspace->tokens,
            workspace->token_capacity, scan == dash_scan_buffered_sparse_document);
    } else {
        count = scan(source, length, workspace->tokens, workspace->token_capacity);
    }
    // Character validation precedes token output, even for an exhausted array.
    if (characters_valid && (count >= 0 || count == MPD_DASH_CAPACITY))
        *characters_valid = true;
    const int32_t first_control = count == MPD_DASH_INVALID ? mpd_find_dash_xml_control_utf8(source, length) : length;
    if (first_control < length) {
        if (projection)
            return mpd_validate_utf8(source, length) < 0 ? MPD_DASH_INVALID : dash_xml_needs_cleaning;

        const dash_c0_scan cleanup = dash_check_c0_cleanup(source, length, first_control);
        if (cleanup == dash_c0_invalid_utf8)
            return MPD_DASH_INVALID;

        uint8_t *const clean = workspace->clean;
        const int32_t capacity = workspace->clean_capacity;
        int32_t written;
        const int32_t suffix = length - first_control - 1;
        const bool remove_one = cleanup != dash_c0_multiple && length > 1 && capacity >= length - 1 &&
            !buffers_overlap(source, (size_t)length, clean, (size_t)(length - 1));
        if (remove_one) {
            __builtin_memcpy(clean, source, (size_t)first_control);
            __builtin_memcpy(clean + first_control, source + first_control + 1, (size_t)suffix);
            written = length - 1;
        } else {
            written = mpd_remove_dash_xml_controls_utf8(source, length, clean, capacity);
        }
        if (written <= 0)
            return written < 0 ? written : MPD_DASH_INVALID;

        const int32_t removed = length - written;
        source = clean;
        length = written;
        if (remove_one && cleanup == dash_c0_single_valid_xml &&
            (scan == mpd_scan_dash_xml_document_utf8 || scan == dash_scan_buffered_sparse_document)) {
            count = dash_scan_valid_buffered_document(source, length, workspace->tokens,
                workspace->token_capacity, scan == dash_scan_buffered_sparse_document);
        } else {
            count = scan(source, length, workspace->tokens, workspace->token_capacity);
        }
        if (count > 0)
            mpd_log_values(MPD_LOG_WARNING, "dash.xml", "Removed invalid XML control bytes",
                "first_offset", first_control, "removed_bytes", removed);
    }
    if (count <= 0)
        return count < 0 ? count : MPD_DASH_INVALID;

    // The standalone passes permit reuse of the nesting stack's storage.
    const size_t nesting_bytes = (size_t)workspace->max_depth * sizeof(*workspace->nesting);
    const size_t name_bytes = (size_t)count * sizeof(*workspace->names);
    const size_t scope_bytes = (size_t)workspace->scope_capacity * sizeof(*workspace->scope);
    const bool shared_scratch = buffers_overlap(workspace->nesting, nesting_bytes, workspace->names, name_bytes) ||
        buffers_overlap(workspace->nesting, nesting_bytes, workspace->scope, scope_bytes);
    const size_t token_bytes = (size_t)count * sizeof(*workspace->tokens);
    const bool known_spans = !buffers_overlap(workspace->tokens, token_bytes, workspace->names, name_bytes) &&
        !buffers_overlap(workspace->tokens, token_bytes, workspace->scope, scope_bytes) &&
        !buffers_overlap(workspace->tokens, token_bytes, workspace->nesting, nesting_bytes);
    if (shared_scratch) {
        int32_t nesting = mpd_validate_dash_nesting_utf8(source, length, workspace->tokens, count,
            workspace->nesting, workspace->max_depth);
        if (nesting < 0)
            return nesting;
    }

    uint32_t descriptor_flags = 0;
    bool has_xlink = false;
    int32_t status = dash_resolve_document_xml_names(source, length, workspace->tokens, count,
        workspace->names, workspace->scope, workspace->scope_capacity,
        shared_scratch ? NULL : workspace->nesting, workspace->max_depth, content_flags ? &descriptor_flags : NULL,
        &has_xlink, known_spans);
    if (status == MPD_DASH_DEPTH)
        return status;
    if (status < 0) {
        // A later structure error used to take precedence over a namespace
        // or value error in the first part of the document.
        if (!shared_scratch) {
            int32_t nesting = mpd_validate_dash_nesting_utf8(source, length, workspace->tokens, count,
                workspace->nesting, workspace->max_depth);
            if (nesting < 0)
                return nesting;
        }
        if (status == -3) {
            result->token_count = count;
            return MPD_DASH_CAPACITY;
        }
        return status == -2 ? MPD_DASH_DUPLICATE_ATTRIBUTE : MPD_DASH_INVALID;
    }

    int32_t root = 0;
    while (workspace->tokens[root].kind != MPD_XML_OPEN)
        ++root;

    int32_t tracks = dash_catalog_document(
        (dash_xml_view){source, workspace->tokens, workspace->names, length, count},
        root, max_items, workspace->tracks, workspace->track_capacity, content_flags, has_xlink);
    if (tracks < 0)
        return tracks == -2 || tracks == -3 ? MPD_DASH_ITEM_LIMIT : MPD_DASH_INVALID;

    if (tracks > workspace->track_capacity) {
        result->token_count = count;
        result->track_count = tracks;
        return MPD_DASH_CAPACITY;
    }

    if (content_flags)
        *content_flags |= descriptor_flags;
    *result = (mpd_dash_document){source, length, count, root, tracks};
    return 0;
}

int32_t mpd_dash_read_utf8(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, mpd_dash_document *result)
{
    const int32_t status = read_document(source, length, max_items, workspace, mpd_scan_dash_xml_document_utf8,
        NULL, NULL, NULL, result);
    if (status < 0)
        return mpd_log_result(MPD_LOG_DASH, status, MPD_LOG_DEBUG, "dash", "DASH document");
    mpd_log_values(MPD_LOG_DEBUG, "dash", "Parsed DASH document", "tracks", result->track_count, "bytes", length);
    return status;
}

int32_t dash_read_snapshot_document(const uint8_t *source, int32_t length, int32_t max_items,
    const mpd_dash_workspace *workspace, const dash_xml_projection *projection, bool sparse, bool *characters_valid,
    uint32_t *content_flags, mpd_dash_document *result)
{
    typeof(&mpd_scan_dash_xml_document_utf8) scan = mpd_scan_dash_xml_document_utf8;
    if (sparse && !projection)
        scan = characters_valid ? dash_scan_buffered_sparse_document : mpd_scan_dash_xml_sparse_document_utf8;
    return read_document(source, length, max_items, workspace, scan, projection, characters_valid,
        content_flags, result);
}
