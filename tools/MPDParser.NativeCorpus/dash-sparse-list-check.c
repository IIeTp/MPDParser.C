#include "mpdparser.h"

#include <stdio.h>
#include <string.h>

enum { entry_count = 64, row_capacity = 128, hash_capacity = 2 * row_capacity };

typedef struct {
    mpd_xml_token tokens[256];
    mpd_xml_resolved names[256];
    mpd_xml_name depth[16];
    mpd_xml_binding bindings[24];
    mpd_dash_track tracks[4];
} xml_storage;

typedef struct {
    mpd_dash_list_url rows[row_capacity];
    mpd_dash_list_range ranges[row_capacity];
    uint8_t urls[16384];
} list_storage;

static xml_storage ordinary_xml, sparse_xml;
static list_storage ordinary_list, sparse_list;
static uint32_t hash[hash_capacity];
static uint8_t document[16384], scratch[5 * 512], output[512], expected_output[512];
static const uint8_t effective_url[] = "https://example.test/a/b/manifest.mpd?token=u%2Fv#position";
static const mpd_dash_plan_options full = {
    .effective_url = effective_url, .effective_url_length = sizeof effective_url - 1,
    .max_references = row_capacity, .max_declarations = row_capacity
};

#define CHECK(condition)                                                                  \
    do {                                                                                  \
        if (!(condition)) {                                                               \
            fprintf(stderr, "DASH sparse list check failed at %d: %s\n", __LINE__, #condition); \
            return 1;                                                                     \
        }                                                                                 \
    } while (false)

static mpd_dash_workspace parse_space(xml_storage *storage)
{
    return (mpd_dash_workspace){
        .tokens = storage->tokens, .names = storage->names,
        .token_capacity = sizeof storage->tokens / sizeof *storage->tokens,
        .nesting = storage->depth, .max_depth = sizeof storage->depth / sizeof *storage->depth,
        .scope = storage->bindings, .scope_capacity = sizeof storage->bindings / sizeof *storage->bindings,
        .tracks = storage->tracks, .track_capacity = sizeof storage->tracks / sizeof *storage->tracks
    };
}

static mpd_dash_plan_workspace plan_space(list_storage *storage)
{
    return (mpd_dash_plan_workspace){
        .urls = storage->urls, .url_capacity = sizeof storage->urls,
        .scratch = scratch, .scratch_capacity = sizeof scratch
    };
}

static mpd_dash_compact_list_workspace list_space(list_storage *storage)
{
    return (mpd_dash_compact_list_workspace){
        .rows = storage->rows, .ranges = storage->ranges, .row_capacity = row_capacity
    };
}

static bool matching_location(mpd_dash_location a, const uint8_t *a_urls,
    mpd_dash_location b, const uint8_t *b_urls)
{
    return a.length == b.length && a.flags == b.flags &&
        a.first_byte == b.first_byte && a.last_byte == b.last_byte &&
        memcmp(a_urls + a.offset, b_urls + b.offset, (size_t)a.length) == 0;
}

static bool matching_row(mpd_dash_plan_segment a, mpd_dash_plan_segment b)
{
    return a.number == b.number && a.time == b.time && a.duration == b.duration &&
        a.resource.flags == b.resource.flags && a.resource.first_byte == b.resource.first_byte &&
        a.resource.last_byte == b.resource.last_byte;
}

static int build_compact(const mpd_dash_snapshot *snap, int32_t ordinal, const mpd_dash_plan_options *options,
    list_storage *storage, mpd_dash_compact_list_plan *plan)
{
    const mpd_dash_plan_workspace work = plan_space(storage);
    const mpd_dash_compact_list_workspace rows = list_space(storage);
    return mpd_dash_plan_compact_list_snapshot_track_utf8(snap, ordinal, options, &work, &rows,
        hash, hash_capacity, plan);
}

static int compact_parity(const mpd_dash_snapshot *ordinary, const mpd_dash_snapshot *sparse,
    int32_t ordinal, const mpd_dash_plan_options *options, int32_t count)
{
    mpd_dash_compact_list_plan reference, plan;
    CHECK(build_compact(ordinary, ordinal, options, &ordinary_list, &reference) == 0);
    CHECK(build_compact(sparse, ordinal, options, &sparse_list, &plan) == 0);
    CHECK(reference.packed.track.segment_count == count && plan.packed.track.segment_count == count);
    CHECK(reference.packed.track.kind == plan.packed.track.kind && reference.first_number == plan.first_number);
    CHECK(matching_location(reference.packed.track.base_url, ordinary_list.urls,
        plan.packed.track.base_url, sparse_list.urls));
    CHECK(matching_location(reference.packed.track.initialization, ordinary_list.urls,
        plan.packed.track.initialization, sparse_list.urls));

    const mpd_dash_compact_list_workspace reference_saved = list_space(&ordinary_list);
    const mpd_dash_compact_list_workspace sparse_saved = list_space(&sparse_list);
    for (int32_t i = 0; i < count; ++i) {
        mpd_dash_plan_segment expected, actual;
        CHECK(mpd_dash_compact_list_segment(&reference, &reference_saved, i, &expected) == 0);
        CHECK(mpd_dash_compact_list_segment(&plan, &sparse_saved, i, &actual) == 0);
        const int32_t expected_size = mpd_dash_write_packed_list_url_utf8(&reference.packed, ordinary_list.urls,
            &expected.resource, expected_output, sizeof expected_output);
        const int32_t size = mpd_dash_write_packed_list_url_utf8(&plan.packed, sparse_list.urls,
            &actual.resource, output, sizeof output);
        CHECK(size >= 0 && size == expected_size && matching_row(actual, expected));
        CHECK(memcmp(output, expected_output, (size_t)size) == 0);
    }
    return 0;
}

static int32_t make_document(bool ranges, bool mismatch)
{
    static const char header[] =
        "<?xml version='1.0'?><MPD xmlns='urn:mpeg:dash:schema:mpd:2011'"
        " xmlns:d='urn:mpeg:dash:schema:mpd:2011' xmlns:f='urn:foreign'><Period>"
        "<BaseURL>../assets/</BaseURL><SegmentList><Initialization sourceURL='init.m4s' range='0-31'/>";
    static const char footer[] =
        "</SegmentList><AdaptationSet><Representation id='a'/><Representation id='b'/></AdaptationSet>"
        "</Period></MPD>";
    size_t size = sizeof header - 1;
    memcpy(document, header, size);
    for (int32_t i = 0; i < entry_count; ++i) {
        const char *separator = i == 22 ? "\r\n<!-- between runs -->\t" : (i & 1 ? "\r\n\t" : "");
        const char *escape = i & 1 ? "&amp;" : "&#38;";
        const char *fragment = mismatch && i == entry_count - 1 ? "#different" : "#track";
        const char *format = ranges && (i & 1)
            ? "%s<SegmentURL mediaRange='32-63' media = \"video/%d.m4s?m=%%2F%d%sx=2%s\" />"
            : "%s<SegmentURL media='video/%d.m4s?m=%%2F%d%sx=2%s'/>";
        int written = snprintf((char *)document + size, sizeof document - size, format,
            separator, (int)i, (int)i, escape, fragment);
        if (written <= 0 || (size_t)written >= sizeof document - size)
            return -1;
        size += (size_t)written;
    }
    if (ranges) {
        static const char extra[] =
            "<f:SegmentURL media='foreign-prefixed.m4s'/>"
            "<SegmentURL xmlns='urn:foreign' media='foreign-default.m4s'/>"
            "<d:SegmentURL media='dash-prefixed.m4s'/>"
            "<SegmentURL media='additional-attribute.m4s' index='index.m4s'/>"
            "<SegmentURL media='explicit-close.m4s'></SegmentURL>";
        if (sizeof extra - 1 > sizeof document - size)
            return -1;
        memcpy(document + size, extra, sizeof extra - 1);
        size += sizeof extra - 1;
    }
    if (sizeof footer - 1 > sizeof document - size)
        return -1;
    memcpy(document + size, footer, sizeof footer - 1);
    return (int32_t)(size + sizeof footer - 1);
}

static int check_ranged(void)
{
    const int32_t size = make_document(true, false);
    CHECK(size > 0);
    mpd_dash_workspace legacy_work = parse_space(&ordinary_xml), sparse_work = parse_space(&sparse_xml);
    mpd_dash_snapshot legacy, sparse, reused, restored;
    CHECK(mpd_dash_read_snapshot_utf8(document, size, 16, &legacy_work, NULL, &legacy) == 0);
    CHECK(mpd_dash_read_sparse_snapshot_utf8(document, size, 16, &sparse_work, &legacy, &sparse) == 0);
    CHECK(legacy.document.track_count == 2 && sparse.document.track_count == 2);
    CHECK(sparse.document.token_count * 2 < legacy.document.token_count);
    for (int32_t i = 0; i < sparse.document.track_count; ++i) {
        CHECK(compact_parity(&legacy, &sparse, i, &full, entry_count + 3) == 0);
        mpd_dash_plan_options window = full;
        window.first = 18;
        window.last = 39;
        CHECK(compact_parity(&legacy, &sparse, i, &window, 22) == 0);
    }
    mpd_dash_plan_options limited = full;
    limited.first = 18;
    limited.last = 39;
    limited.max_declarations = entry_count - 1;
    mpd_dash_compact_list_plan refused;
    CHECK(build_compact(&legacy, 0, &limited, &ordinary_list, &refused) == MPD_DASH_ITEM_LIMIT);
    CHECK(build_compact(&sparse, 0, &limited, &sparse_list, &refused) == MPD_DASH_ITEM_LIMIT);

    CHECK(mpd_dash_read_sparse_snapshot_utf8(document, size, 16, &sparse_work, &sparse, &reused) ==
        MPD_DASH_SNAPSHOT_REUSED);
    CHECK(reused.tokens == sparse.tokens && reused.document.token_count == sparse.document.token_count);
    CHECK(mpd_dash_read_snapshot_utf8(document, size, 16, &legacy_work, &sparse, &restored) == 0);
    CHECK(restored.tokens == legacy.tokens && restored.document.token_count == legacy.document.token_count);

    mpd_dash_workspace tight = sparse_work;
    tight.token_capacity = sparse.document.token_count - 1;
    CHECK(mpd_dash_read_sparse_snapshot_utf8(document, size, 16, &tight, NULL, &restored) == MPD_DASH_CAPACITY);
    ++tight.token_capacity;
    CHECK(mpd_dash_read_sparse_snapshot_utf8(document, size, 16, &tight, NULL, &restored) == 0);
    CHECK(restored.document.token_count == tight.token_capacity);
    return 0;
}

static int check_affine(bool mismatch)
{
    const int32_t size = make_document(false, mismatch);
    CHECK(size > 0);
    const mpd_dash_workspace legacy_work = parse_space(&ordinary_xml), sparse_work = parse_space(&sparse_xml);
    mpd_dash_snapshot legacy, sparse;
    CHECK(mpd_dash_read_snapshot_utf8(document, size, 16, &legacy_work, NULL, &legacy) == 0);
    CHECK(mpd_dash_read_sparse_snapshot_utf8(document, size, 16, &sparse_work, NULL, &sparse) == 0);
    CHECK(sparse.document.token_count * 2 < legacy.document.token_count);

    const mpd_dash_plan_workspace reference_work = plan_space(&ordinary_list), work = plan_space(&sparse_list);
    mpd_dash_affine_list_plan reference, plan;
    if (mismatch) {
        CHECK(mpd_dash_plan_affine_list_snapshot_track_utf8(&sparse, 0, &full, &work, &plan) ==
            MPD_DASH_COMPACT_UNSUPPORTED);
        return compact_parity(&legacy, &sparse, 0, &full, entry_count);
    }

    mpd_dash_plan_options window = full;
    window.first = 18;
    window.last = 39;
    CHECK(mpd_dash_plan_affine_list_snapshot_track_utf8(&legacy, 0, &window, &reference_work, &reference) == 0);
    CHECK(mpd_dash_plan_affine_list_snapshot_track_utf8(&sparse, 0, &window, &work, &plan) == 0);
    CHECK(reference.track.segment_count == 22 && plan.track.segment_count == 22 && plan.first_number == 18);
    memset(document, 0x5c, (size_t)size);
    memset(&sparse_xml, 0x5c, sizeof sparse_xml);
    for (int32_t i = 0; i < 22; ++i) {
        mpd_dash_plan_segment actual, expected;
        const int32_t expected_size = mpd_dash_affine_list_segment_utf8(&reference, ordinary_list.urls, i,
            expected_output, sizeof expected_output, &expected);
        const int32_t length = mpd_dash_affine_list_segment_utf8(&plan, sparse_list.urls, i,
            output, sizeof output, &actual);
        CHECK(length >= 0 && length == expected_size && matching_row(actual, expected));
        CHECK(memcmp(output, expected_output, (size_t)length) == 0);
    }
    return 0;
}

static int rejected(const char *text, int32_t max_depth, int32_t expected)
{
    const int32_t size = (int32_t)strlen(text);
    mpd_dash_workspace legacy_work = parse_space(&ordinary_xml), sparse_work = parse_space(&sparse_xml);
    legacy_work.max_depth = sparse_work.max_depth = max_depth;
    mpd_dash_snapshot legacy, sparse;
    CHECK(mpd_dash_read_snapshot_utf8((const uint8_t *)text, size, 16, &legacy_work, NULL, &legacy) == expected);
    CHECK(mpd_dash_read_sparse_snapshot_utf8((const uint8_t *)text, size, 16, &sparse_work, NULL, &sparse) == expected);
    return 0;
}

int main(void)
{
    CHECK(check_ranged() == 0);
    CHECK(check_affine(false) == 0);
    CHECK(check_affine(true) == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='bad&bogus;'/>"
        "</SegmentList></Period></MPD>", 16, MPD_DASH_INVALID) == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='a' media='b'/>"
        "</SegmentList></Period></MPD>", 16, MPD_DASH_DUPLICATE_ATTRIBUTE) == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='ok2'/>"
        "</SegmentList></Wrong></MPD>", 16, MPD_DASH_INVALID) == 0);
    CHECK(rejected("<MPD><Period><SegmentList><SegmentURL media='ok'/><SegmentURL media='ok2'/>"
        "</SegmentList></Period></MPD>", 3, MPD_DASH_DEPTH) == 0);
    puts("DASH sparse XML index, list parity, ownership and fallback passed");
    return 0;
}
