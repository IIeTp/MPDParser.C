#include <assert.h>
#include <string.h>

#include "hls-expansion-lines.h"

static void replay_cr_and_borrowed_values(void)
{
    static const uint8_t input[] =
        "#EXTM3U\n"
        "#EXT-X-DEFINE:IMPORT=\"name\"\n"
        "#EXT-X-DEFINE:QUERYPARAM=\"ticket\"\n"
        "#EXT-X-DEFINE:NAME=\"literal\",VALUE=\"{$inner}\"\n"
        "#EXT-X-DEFINE:NAME=\"empty\",VALUE=\"\"\n"
        "{$empty}\n"
        "part/{$name}\r{$literal}/{$ticket}\r{$empty}\n"
        "#EXT-X-DATERANGE:ID=\"{$name}\",X-FIELD=ignored{$undeclared}";
    static const uint8_t expected[] =
        "#EXTM3U\n"
        "#EXT-X-DEFINE:IMPORT=\"name\"\n"
        "#EXT-X-DEFINE:QUERYPARAM=\"ticket\"\n"
        "#EXT-X-DEFINE:NAME=\"literal\",VALUE=\"{$inner}\"\n"
        "#EXT-X-DEFINE:NAME=\"empty\",VALUE=\"\"\n"
        "\n"
        "part/caf\xc3\xa9\r{$inner}/a%2Fb\r\n"
        "#EXT-X-DATERANGE:ID=\"caf\xc3\xa9\",X-FIELD=ignored{$undeclared}";
    static const uint8_t name[] = "name", value[] = "caf\xc3\xa9";
    static const uint8_t url[] = "https://example.test/a.m3u8?ticket=a%252Fb&ticket=second#fragment";
    const mpd_hls_variable imported = {name, sizeof name - 1, value, sizeof value - 1};
    mpd_hls_variable_options options = {
        .master_variables = &imported, .master_variable_count = 1, .effective_url = url,
        .effective_url_length = sizeof url - 1, .max_expanded_bytes = sizeof expected - 1
    };
    mpd_hls_variable variables[4];
    uint8_t query[5], scratch[128];
    mpd_hls_variable_workspace work = {
        .variables = variables, .variable_capacity = 4, .query_values = query, .query_capacity = sizeof query - 1
    };
    mpd_hls_expansion_lines replay;
    assert(mpd_hls_prepare_expansion_replay_utf8(input, sizeof input - 1, &options, &work, &replay) == MPD_HLS_CAPACITY);
    ++work.query_capacity;
    --options.max_expanded_bytes;
    assert(mpd_hls_prepare_expansion_replay_utf8(input, sizeof input - 1, &options, &work, &replay) ==
        MPD_HLS_EXPANDED_LIMIT);
    ++options.max_expanded_bytes;
    assert(mpd_hls_prepare_expansion_replay_utf8(input, sizeof input - 1, &options, &work, &replay) == 0);
    assert(replay.edit_count == 6 && replay.variable_count == 4);
    assert(memcmp(query, "a%2Fb", sizeof query) == 0);

    const uint8_t *cursor = expected;
    mpd_hls_expansion_line line;
    int32_t status;
    while ((status = mpd_hls_next_expansion_line_utf8(&replay, scratch, sizeof scratch, &line)) == 1) {
        const uint8_t *end = memchr(cursor, '\n', (size_t)(expected + sizeof expected - 1 - cursor));
        const uint8_t *line_end = end ? end : expected + sizeof expected - 1;
        assert(line.length == line_end - cursor && memcmp(line.bytes, cursor, (size_t)line.length) == 0);
        cursor = end ? end + 1 : line_end;
    }
    assert(status == 0 && cursor == expected + sizeof expected - 1);
}

static void reject_invalid_replay(void)
{
    static const char *const invalid[] = {
        "#EXTM3U\n{$late}\r#EXT-X-DEFINE:NAME=\"late\",VALUE=\"x\"",
        "#EXTM3U\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"a\"\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"b\"\n{$x}",
        "#EXTM3U\n#EXT-X-DEFINE:NAME=\"x\",VALUE=\"a\"\n{$x",
        "#EXTM3U\n#EXT-X-DEFINE:IMPORT=\"missing\"",
        "#EXTM3U\n#EXT-X-DEFINE:QUERYPARAM=\"missing\""
    };
    mpd_hls_variable variables[2];
    const mpd_hls_variable_workspace work = {.variables = variables, .variable_capacity = 2};
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        mpd_hls_expansion_lines lines;
        assert(mpd_hls_prepare_expansion_replay_utf8((const uint8_t *)invalid[i], (int32_t)strlen(invalid[i]),
            NULL, &work, &lines) == MPD_HLS_INVALID);
        assert(lines.edit_count == 0 && lines.offset == 0);
    }
}

int main(void)
{
    static const uint8_t input[] =
        "\xef\xbb\xbf#EXTM3U\r\n"
        "#EXT-X-DEFINE:NAME=\"tag\",VALUE=\"#EXT-\"\r\n"
        "#EXT-X-DEFINE:NAME=\"id\",VALUE=\"lengthened\"\r\n"
        "{$tag}X-STREAM-INF:BANDWIDTH=1\r\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"{$id}.key\"\r\n"
        "\nplay/{$id}{$id}.m3u8";
    static const uint8_t expected[] =
        "\xef\xbb\xbf#EXTM3U\r\n"
        "#EXT-X-DEFINE:NAME=\"tag\",VALUE=\"#EXT-\"\r\n"
        "#EXT-X-DEFINE:NAME=\"id\",VALUE=\"lengthened\"\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1\r\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"lengthened.key\"\r\n"
        "\nplay/lengthenedlengthened.m3u8";
    enum { scratch_bytes = sizeof("#EXT-X-KEY:METHOD=AES-128,URI=\"lengthened.key\"\r") - 1 };
    const int32_t input_length = sizeof input - 1;
    const int32_t expected_length = sizeof expected - 1;
    mpd_hls_line workspace_lines[5];
    variable_token tokens[6];
    variable_edit_utf8 edits[4];
    mpd_hls_variable variables[2];
    mpd_hls_variable_workspace work = {
        .lines = workspace_lines, .line_capacity = 5, .tokens = tokens, .token_capacity = 6,
        .edits = edits, .edit_capacity = 4, .variables = variables, .variable_capacity = 2,
    };
    const mpd_hls_variable_workspace replay_work = {.variables = variables, .variable_capacity = 2};
    mpd_hls_expansion_lines initial;
    assert(mpd_hls_prepare_expansion_replay_utf8(input, input_length, NULL, &replay_work, &initial) == 0);
    assert(initial.edit_count == 4 && initial.variable_count == 2);
    assert(mpd_hls_measure_expansion_line_scratch_utf8(initial) == scratch_bytes);

    uint8_t scratch[scratch_bytes];
    uint8_t expanded[sizeof expected - 1];
    mpd_hls_expansion result;
    work.expanded = expanded;
    work.expanded_capacity = sizeof expanded - 1;
    assert(mpd_hls_expand_with_context_utf8(input, input_length, NULL, &work, &result) == MPD_HLS_CAPACITY);
    ++work.expanded_capacity;
    assert(mpd_hls_expand_with_context_utf8(input, input_length, NULL, &work, &result) == 0);
    assert(result.source_length == expected_length && memcmp(result.source, expected, sizeof expanded) == 0);
    assert(mpd_classify_hls_playlist_utf8(input, input_length, MPD_HLS_CLASSIFY_MASTER) == 0);
    assert(mpd_classify_hls_playlist_utf8(expanded, expected_length, MPD_HLS_CLASSIFY_MASTER) == MPD_HLS_CLASSIFY_MASTER);

    for (int pass = 0; pass < 2; ++pass) {
        mpd_hls_expansion_lines lines = initial;
        const uint8_t *cursor = expected;
        int line_number = 0;
        mpd_hls_expansion_line line;
        int32_t status;
        while ((status = mpd_hls_next_expansion_line_utf8(&lines, scratch, sizeof scratch - 1, &line)) != 0) {
            if (line_number == 4) {
                assert(status == MPD_HLS_CAPACITY && line.length == scratch_bytes);
                status = mpd_hls_next_expansion_line_utf8(&lines, scratch, sizeof scratch, &line);
            }
            assert(status == 1);
            const uint8_t *end = memchr(cursor, '\n', (size_t)(expected + expected_length - cursor));
            const uint8_t *line_end = end ? end : expected + expected_length;
            assert(line.length == line_end - cursor && memcmp(line.bytes, cursor, (size_t)line.length) == 0);
            assert(line.scratch_backed == (line_number == 3 || line_number == 4 || line_number == 6));
            cursor = end ? end + 1 : line_end;
            ++line_number;
        }
        assert(line_number == 7 && cursor == expected + expected_length);
    }
    replay_cr_and_borrowed_values();
    reject_invalid_replay();
    return 0;
}