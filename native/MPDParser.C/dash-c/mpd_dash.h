#ifndef MPD_DASH_H
#define MPD_DASH_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int32_t kind, offset, length, name_offset, name_length, flags;
} mpd_xml_token;

typedef struct {
    int32_t offset, written;
} mpd_xml_progress;

typedef struct {
    int32_t offset, length;
} mpd_xml_name;

typedef struct {
    int32_t namespace_id, local_offset, local_length, kind, after_token;
} mpd_xml_resolved;

typedef struct {
    int32_t offset, length, namespace_id, opening_token;
} mpd_xml_binding;

enum {
    MPD_XML_TEXT = 0,
    MPD_XML_OPEN = 1,
    MPD_XML_CLOSE = 2,
    MPD_XML_ATTRIBUTE = 3,
    MPD_XML_COMMENT = 4,
    MPD_XML_CDATA = 5,
    MPD_XML_PI = 6,
    MPD_XML_DOCTYPE = 7,
    MPD_XML_EMPTY = 1
};

enum {
    MPD_XML_DASH_LIST_RUN = 2,
    MPD_XML_DASH_LIST_RANGE = 4,
    MPD_XML_DASH_LIST_RUN_SHIFT = 3,
    MPD_XML_DASH_LIST_VALUE_MAX = 512
};

enum {
    MPD_XML_DASH_TIMELINE_CYCLE = 2,
    MPD_XML_DASH_TIMELINE_RUN = 8,
    MPD_XML_DASH_TIMELINE_RUN_SHIFT = 4,
    MPD_XML_DASH_TIMELINE_REPEAT = 16,
    MPD_XML_DASH_TIMELINE_REPEAT_SHIFT = 5
};

enum mpd_dash_element {
    MPD_DASH_OTHER = 0,
    MPD_DASH_MPD,
    MPD_DASH_PERIOD,
    MPD_DASH_ADAPTATIONSET,
    MPD_DASH_REPRESENTATION,
    MPD_DASH_BASEURL,
    MPD_DASH_LOCATION,
    MPD_DASH_UTCTIMING,
    MPD_DASH_EVENTSTREAM,
    MPD_DASH_CONTENTPROTECTION,
    MPD_DASH_SEGMENTTEMPLATE,
    MPD_DASH_SEGMENTLIST,
    MPD_DASH_SEGMENTBASE,
    MPD_DASH_ROLE,
    MPD_DASH_ACCESSIBILITY,
    MPD_DASH_ESSENTIALPROPERTY,
    MPD_DASH_SUPPLEMENTALPROPERTY,
    MPD_DASH_AUDIOCHANNELCONFIGURATION,
    MPD_DASH_SEGMENTTIMELINE,
    MPD_DASH_INITIALIZATION,
    MPD_DASH_SEGMENTURL,
    MPD_DASH_TIMELINEENTRY,
    MPD_DASH_EVENT,
    MPD_DASH_REPRESENTATIONINDEX,
};

// UTF-8 token offsets and lengths are measured in bytes relative to the caller's source.
// Pass zero for resume on the initial call and NULL for progress for a one-shot scan.
// To resume after capacity is exhausted, reuse the same immutable input and pass
// progress.offset with bit 31 set. Resume offsets must be complete-token boundaries.
int32_t mpd_scan_dash_xml_utf8_resume(const uint8_t *source, int32_t length,
    mpd_xml_token *output, int32_t capacity, int32_t resume, mpd_xml_progress *progress);
int32_t mpd_validate_dash_nesting_utf8(const uint8_t *source, int32_t length,
    const mpd_xml_token *tokens, int32_t count, mpd_xml_name *stack, int32_t max_depth);

// Reads a row in a sparse SegmentList span. Position points to its opening '<'.
// Returns the first byte after the row, or zero when it is outside the sparse form.
// Present attributes have kind MPD_XML_ATTRIBUTE. Absent attributes have kind zero.
int32_t mpd_dash_sparse_list_row_utf8(const uint8_t *source, int32_t end, int32_t position,
    mpd_xml_token *media, mpd_xml_token *range);

static_assert(sizeof(mpd_xml_token) == 24, "Token ABI");
static_assert(sizeof(mpd_xml_progress) == 8, "Progress ABI");
static_assert(sizeof(mpd_xml_name) == 8, "Name ABI");
static_assert(sizeof(mpd_xml_resolved) == 20, "Resolved name ABI");
static_assert(sizeof(mpd_xml_binding) == 16, "Namespace binding ABI");

#endif
