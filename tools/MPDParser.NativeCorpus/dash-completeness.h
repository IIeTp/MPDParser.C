// Used by utf8-corpus --dash-completeness through the public DASH ABI.
#include "mpd-dash-sequence.h"

enum { completeness_window = 256, completeness_limit = 1048576 };

typedef int32_t (*ordered_list_planner)(const mpd_dash_snapshot *, int32_t,
    const mpd_dash_plan_options *, const mpd_dash_plan_workspace *, mpd_dash_track_plan *);
typedef typeof(&mpd_dash_visit_recipe_segments_utf8) recipe_visitor;

static struct {
    typeof(&mpd_dash_track_metadata_utf8) metadata;
    typeof(&mpd_dash_track_supplemental_codecs_utf8) supplemental_codecs;
    typeof(&mpd_dash_read_auxiliary_snapshot_track_utf8) auxiliary;
    typeof(&mpd_dash_visit_sequence_snapshot_track_utf8) sequences;
} completeness_apis;

typedef struct {
    mpd_dash_plan_workspace work;
    mpd_dash_list_plan_workspace list;
    mpd_dash_recipe_workspace recipe;
    uint8_t *url;
    int32_t url_capacity;
} completeness_storage;

static void completeness_text(const uint8_t *text, int32_t length)
{
    for (int32_t i = 0; i < length; ++i) {
        const uint8_t byte = text[i];
        if (byte == '\t' || byte == '\r' || byte == '\n' || byte == '\\')
            printf("\\x%02x", (unsigned)byte);
        else
            putchar(byte);
    }
}

static bool completeness_segment(void *context, int32_t position, const mpd_dash_plan_segment *segment,
    const uint8_t *url, int32_t length)
{
    const bool range = (segment->resource.flags & MPD_DASH_LOCATION_RANGE) != 0;
    printf("S\t%d\t%lld\t%lld\t%lld\t%lld\t%lld\t", *(const int32_t *)context + position,
        (long long)segment->number, (long long)segment->time, (long long)segment->duration,
        range ? (long long)segment->resource.first_byte : -1LL,
        range ? (long long)segment->resource.last_byte : -1LL);
    completeness_text(url, length);
    putchar('\n');
    return true;
}

static void completeness_location(char kind, const completeness_storage *storage, const mpd_dash_track_plan *plan,
    mpd_dash_location location)
{
    if (!location.length)
        return;
    if (!check_location(&storage->work, plan, location))
        fail("Invalid DASH plan resource bounds.");
    const bool range = (location.flags & MPD_DASH_LOCATION_RANGE) != 0;
    printf("%c\t%lld\t%lld\t", kind, range ? (long long)location.first_byte : -1LL,
        range ? (long long)location.last_byte : -1LL);
    completeness_text(storage->work.urls + location.offset, location.length);
    putchar('\n');
}

static void completeness_header(const completeness_storage *storage, const mpd_dash_track_plan *plan)
{
    if (plan->url_bytes < 0 || plan->url_bytes > storage->work.url_capacity)
        fail("Invalid DASH URL arena bounds.");
    printf("P\t%d\t%lld\t%lld\n", plan->kind, (long long)plan->timescale,
        (long long)plan->presentation_time_offset);
    completeness_location('B', storage, plan, plan->base_url);
    completeness_location('R', storage, plan, plan->media);
    completeness_location('I', storage, plan, plan->initialization);
    completeness_location('X', storage, plan, plan->index);
    if (plan->index.flags & MPD_DASH_LOCATION_PER_SEGMENT_INDEX)
        puts("D\tper-segment index has no singleton location");
}

static void completeness_track(const mpd_dash_snapshot *snapshot, int32_t ordinal)
{
    const mpd_dash_track track = snapshot->tracks[ordinal];
    printf("T\t%d\t%d\t%d\t%d\t", ordinal, track.period_ordinal, track.adaptation, track.representation);
    if (track.representation > 0) {
        for (int32_t i = track.representation + 1;
            i < snapshot->document.token_count && snapshot->tokens[i].kind == MPD_XML_ATTRIBUTE; ++i) {
            const mpd_xml_token token = snapshot->tokens[i];
            const uint8_t *source = snapshot->document.source;
            if (token.name_length == 2 && !memcmp(source + token.name_offset, "id", 2)) {
                completeness_text(source + token.offset, token.length);
                break;
            }
        }
    }
    putchar('\n');
}

static void completeness_attribute(const mpd_dash_snapshot *snapshot, int32_t index)
{
    if (index <= 0)
        return;
    if (index >= snapshot->document.token_count)
        fail("Metadata attribute token is out of bounds.");
    const mpd_xml_token token = snapshot->tokens[index];
    if (token.kind != MPD_XML_ATTRIBUTE || token.offset < 0 || token.length < 0 ||
        token.offset > snapshot->document.source_length - token.length)
        fail("Invalid DASH metadata attribute.");
    completeness_text(snapshot->document.source + token.offset, token.length);
}

static void completeness_metadata(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const completeness_storage *storage)
{
    const mpd_dash_track track = snapshot->tracks[ordinal];
    const mpd_dash_document *document = &snapshot->document;
    mpd_dash_metadata data;
    int32_t roles[32];
    const int32_t status = completeness_apis.metadata(document->source, document->source_length,
        snapshot->tokens, snapshot->names, document->token_count, track.period, track.adaptation,
        track.representation, &data, roles, 32, storage->work.scratch, storage->work.scratch_capacity);
    printf("A\t%d", status);
    if (status == 0) {
        const int32_t supplemental = completeness_apis.supplemental_codecs ?
            completeness_apis.supplemental_codecs(snapshot, ordinal) : 0;
        const int32_t fields[] = {data.period_id, data.adaptation_id, data.representation_id,
            data.mime_type, data.content_type, data.codecs, data.language, data.label, supplemental};
        printf("\t%d\t%d\t%lld", data.width, data.height, (long long)data.bandwidth);
        for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
            putchar('\t');
            completeness_attribute(snapshot, fields[i]);
        }
    }
    putchar('\n');
    if (status != 0)
        return;
    if (data.role_count > 32)
        fail("More DASH roles than expected by the fixture audit.");
    for (int32_t i = 0; i < data.role_count; ++i) {
        fputs("L\t", stdout);
        completeness_attribute(snapshot, roles[i]);
        putchar('\n');
    }
}

static void completeness_switching(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const completeness_storage *storage)
{
    if (!completeness_apis.auxiliary)
        return;
    mpd_dash_location location;
    const int32_t status = completeness_apis.auxiliary(snapshot, ordinal, options, &storage->work,
        MPD_DASH_AUX_BITSTREAM_SWITCHING, NULL, &location);
    if (status < 0) {
        printf("W\t%d\n", status);
    } else if (location.length > 0) {
        const mpd_dash_track_plan saved = {.url_bytes = storage->work.url_capacity};
        completeness_location('W', storage, &saved, location);
    }
}

static bool completeness_sequence_property(void *context, const mpd_dash_sequence_property *property)
{
    const mpd_dash_document *document = context;
    printf("Q\t%u\t%u\t%u\t", property->sap_type, property->cadence, property->flags);
    if (property->alignment_length > 0) {
        if (property->alignment_offset < 0 ||
            property->alignment_offset > document->source_length - property->alignment_length)
            fail("Invalid SegmentSequenceProperties alignment span.");
        completeness_text(document->source + property->alignment_offset, property->alignment_length);
    }
    putchar('\n');
    return true;
}

static bool completeness_sequence_part(void *context, const mpd_dash_sequence_part *part,
    const uint8_t *url, int32_t length)
{
    (void)context;
    printf("U\t%lld\t%lld\t%lld\t%lld\t%lld\t%u\t%u\t",
        (long long)part->sequence_number, (long long)part->sequence_time, (long long)part->sequence_duration,
        (long long)part->time, (long long)part->duration, part->subnumber, part->part_count);
    completeness_text(url, length);
    putchar('\n');
    return true;
}

static void completeness_sequences(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, const completeness_storage *storage)
{
    if (!completeness_apis.sequences)
        return;
    mpd_dash_sequence_options window = {.plan = *options, .max_parts = completeness_limit};
    window.plan.now_utc_ticks = 0;
    const mpd_dash_sequence_workspace sequence = {
        .parents = storage->recipe, .url = storage->url, .url_capacity = storage->url_capacity
    };
    const mpd_dash_sequence_callbacks callbacks = {completeness_sequence_property, completeness_sequence_part};
    mpd_dash_sequence_plan plan;
    mpd_dash_document document = snapshot->document;
    const int32_t status = completeness_apis.sequences(
        snapshot, ordinal, &window, &storage->work, &sequence, &callbacks, &document, &plan);
    if (status == MPD_DASH_COMPACT_UNSUPPORTED)
        return;
    printf("G\t%d", status);
    if (status == 0)
        printf("\t%d\t%d\t%d\t%u\t%lld\t%lld", plan.track.segment_count, plan.parts, plan.properties,
            plan.flags, (long long)plan.track.timescale, (long long)plan.track.presentation_time_offset);
    putchar('\n');
    if (status == 0)
        completeness_location('J', storage, &plan.track, plan.track.initialization);
}

static int32_t completeness_plan(const mpd_dash_snapshot *snapshot, int32_t ordinal,
    const mpd_dash_plan_options *options, completeness_storage *storage,
    ordered_list_planner ordered, recipe_visitor visit)
{
    mpd_dash_recipe_plan recipe;
    const int32_t status = api.dash_plan_recipe(snapshot, ordinal, options, &storage->work, &storage->recipe,
        NULL, 0, NULL, &recipe);
    if (status == 0) {
        completeness_header(storage, &recipe.track);
        const int32_t count = recipe.track.segment_count;
        if (recipe.max_url_bytes > storage->url_capacity || count < 0)
            return MPD_DASH_CAPACITY;
        int32_t first = 0;
        const int32_t visited = visit(&recipe, &storage->recipe, storage->work.urls, 0, count, storage->url,
            storage->url_capacity, NULL, 0, completeness_segment, &first);
        if (visited != count)
            return visited < 0 ? visited : MPD_DASH_INVALID;
        return count == options->max_references ? MPD_DASH_ITEM_LIMIT : 0;
    }
    if (status != MPD_DASH_COMPACT_UNSUPPORTED)
        return status;

    mpd_dash_plan_options window = *options;
    for (int32_t first = 0; first < options->max_references; first += completeness_window) {
        window.first = first + 1;
        window.last = first + completeness_window;
        mpd_dash_track_plan plan;
        int32_t result = ordered ? ordered(snapshot, ordinal, &window, &storage->work, &plan)
            : MPD_DASH_COMPACT_UNSUPPORTED;
        if (result == MPD_DASH_COMPACT_UNSUPPORTED)
            result = api.dash_plan_list(snapshot, ordinal, &window, &storage->work, &storage->list, &plan);
        if (result < 0)
            return result;
        if (first == 0)
            completeness_header(storage, &plan);
        if (plan.segment_count < 0 || plan.segment_count > completeness_window)
            return MPD_DASH_INVALID;
        for (int32_t i = 0; i < plan.segment_count; ++i) {
            const mpd_dash_plan_segment *segment = storage->work.segments + i;
            if (!check_location(&storage->work, &plan, segment->resource) || !segment->resource.length)
                return MPD_DASH_INVALID;
            completeness_segment(&first, i, segment, storage->work.urls + segment->resource.offset,
                segment->resource.length);
        }
        if (plan.segment_count < completeness_window)
            return 0;
    }
    return MPD_DASH_ITEM_LIMIT;
}

static void completeness_plans(const mpd_dash_snapshot *snapshot, const char *effective, int64_t clock,
    ordered_list_planner ordered, recipe_visitor visit)
{
    int32_t longest = 0;
    for (int32_t i = 0; i < snapshot->document.token_count; ++i)
        if (snapshot->tokens[i].kind == MPD_XML_ATTRIBUTE && snapshot->tokens[i].length > longest)
            longest = snapshot->tokens[i].length;
    if (longest > completeness_limit)
        fail("DASH audit URL buffer limit exceeded.");
    const int32_t span = longest > 4096 ? 2 * longest + 4096 : 12288;
    const int32_t records = snapshot->document.token_count + 64;
    const int32_t run_capacity = 2 * records;
    int32_t hash = 512;
    while (hash / 2 < completeness_limit && hash / 2 < records)
        hash *= 2;
    completeness_storage storage = {
        .work = {.segment_capacity = completeness_window, .url_capacity = span * (completeness_window + 4),
            .scratch_capacity = span * 5, .part_capacity = 256, .run_capacity = run_capacity},
        .recipe = {.part_capacity = 256, .run_capacity = run_capacity}, .url_capacity = span
    };
    storage.work.segments = array_malloc(completeness_window, sizeof(*storage.work.segments));
    storage.work.urls = array_malloc((size_t)storage.work.url_capacity, 1);
    storage.work.scratch = array_malloc((size_t)storage.work.scratch_capacity, 1);
    storage.work.parts = array_malloc(256, sizeof(*storage.work.parts));
    storage.work.runs = array_malloc((size_t)run_capacity, sizeof(*storage.work.runs));
    storage.recipe.runs = array_malloc((size_t)run_capacity, sizeof(*storage.recipe.runs));
    storage.recipe.parts = array_malloc(256, sizeof(*storage.recipe.parts));
    storage.url = array_malloc((size_t)span, 1);
    storage.list = (mpd_dash_list_plan_workspace){
        .references = array_malloc((size_t)records, sizeof(*storage.list.references)),
        .reference_capacity = records, .hash = array_malloc((size_t)hash, sizeof(*storage.list.hash)),
        .hash_capacity = hash
    };
    const mpd_dash_plan_options options = {
        .effective_url = (const uint8_t *)effective, .effective_url_length = (int32_t)strlen(effective),
        .max_references = completeness_limit, .max_declarations = completeness_limit, .now_utc_ticks = clock
    };
    for (int32_t i = 0; i < snapshot->document.track_count; ++i) {
        completeness_track(snapshot, i);
        completeness_metadata(snapshot, i, &storage);
        completeness_switching(snapshot, i, &options, &storage);
        const int32_t status = completeness_plan(snapshot, i, &options, &storage, ordered, visit);
        printf("E\t%d\n", status);
        completeness_sequences(snapshot, i, &options, &storage);
    }
    free(storage.list.hash);
    free(storage.list.references);
    free(storage.url);
    free(storage.recipe.parts);
    free(storage.recipe.runs);
    free(storage.work.runs);
    free(storage.work.parts);
    free(storage.work.scratch);
    free(storage.work.urls);
    free(storage.work.segments);
}

static void completeness_manifest(const char *path, const char *effective,
    ordered_list_planner ordered, recipe_visitor visit, bool clock_live)
{
    int32_t length;
    uint8_t *input = read_file(path, &length);
    uint8_t *clean = api.find_control(input, length) < length ? array_malloc((size_t)length, 1) : NULL;
    mpd_xml_name nesting[max_depth];
    mpd_dash_snapshot snapshot;
    mpd_dash_workspace parse = {.nesting = nesting, .max_depth = max_depth, .clean = clean,
        .clean_capacity = clean ? length : 0};
    int32_t status;
    for (int32_t capacity = 256;; capacity *= 2) {
        parse.tokens = array_malloc((size_t)capacity, sizeof(*parse.tokens));
        parse.names = array_malloc((size_t)capacity, sizeof(*parse.names));
        parse.scope = array_malloc((size_t)capacity, sizeof(*parse.scope));
        parse.tracks = array_malloc((size_t)capacity, sizeof(*parse.tracks));
        parse.token_capacity = parse.scope_capacity = parse.track_capacity = capacity;
        status = api.dash_snapshot(input, length, INT32_MAX, &parse, NULL, &snapshot);
        if (status != MPD_DASH_CAPACITY || capacity >= completeness_limit * 4)
            break;
        free(parse.tracks);
        free(parse.scope);
        free(parse.names);
        free(parse.tokens);
    }
    const bool parsed = status == 0;
    int64_t clock = 0;
    if (clock_live && parsed && (snapshot.live.flags & (MPD_DASH_LIVE_DYNAMIC | MPD_DASH_LIVE_AVAILABILITY_START)) ==
        (MPD_DASH_LIVE_DYNAMIC | MPD_DASH_LIVE_AVAILABILITY_START)) {
        const int64_t start = snapshot.live.availability_start_utc_ticks;
        const int64_t published = snapshot.live.publish_utc_ticks;
        clock = published > start ? published : start + 355000000;
    }
    printf("M\t%d\t%d\t%lld\t%s\n", status, parsed ? snapshot.document.track_count : 0, (long long)clock, path);
    if (parsed && snapshot.document.track_count)
        completeness_plans(&snapshot, effective, clock, ordered, visit);
    free(parse.tracks);
    free(parse.scope);
    free(parse.names);
    free(parse.tokens);
    free(clean);
    free(input);
}

static int completeness_corpus(const test_path_char *path, bool clock_live)
{
    FILE *manifest = test_path_open(path, TEST_PATH("rb"));
    if (!manifest)
        fail("Cannot open the DASH fixture list.");
    const ordered_list_planner ordered = (ordered_list_planner)test_library_symbol(api.candidate,
        "mpd_dash_plan_ordered_list_snapshot_track_utf8");
    const recipe_visitor visit = (recipe_visitor)get_export(api.candidate, "mpd_dash_visit_recipe_segments_utf8");
    completeness_apis.metadata = (typeof(completeness_apis.metadata))get_export(api.candidate,
        "mpd_dash_track_metadata_utf8");
    completeness_apis.supplemental_codecs = (typeof(completeness_apis.supplemental_codecs))
        test_library_symbol(api.candidate, "mpd_dash_track_supplemental_codecs_utf8");
    completeness_apis.auxiliary = (typeof(completeness_apis.auxiliary))
        test_library_symbol(api.candidate, "mpd_dash_read_auxiliary_snapshot_track_utf8");
    completeness_apis.sequences = (typeof(completeness_apis.sequences))
        test_library_symbol(api.candidate, "mpd_dash_visit_sequence_snapshot_track_utf8");
    printf("V\t%d\n", ordered != NULL);
    char row[4096];
    while (fgets(row, sizeof(row), manifest)) {
        row[strcspn(row, "\r\n")] = '\0';
        char *base = strchr(row, '\t');
        if (!base || base == row || !base[1])
            fail("Expected fixture path and effective URL separated by a tab.");
        *base++ = '\0';
        completeness_manifest(row, base, ordered, visit, clock_live);
    }
    fclose(manifest);
    return ferror(stdout) ? EXIT_FAILURE : EXIT_SUCCESS;
}
