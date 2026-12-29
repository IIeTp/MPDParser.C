#include "hls-c/hls-compact-runs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(MPD_CORPUS_WORK)
static const char *observed[2];
static unsigned used;

void mpd_corpus_work(const char *op, size_t bytes)
{
    if (used == 2 || bytes || strncmp(op, "compact.", 8))
        abort();
    observed[used++] = op + 8;
}
#endif

static uint32_t state = 0x163758df;

static uint32_t next_bits(void)
{
    state = state * 1664525u + 1013904223u;
    return state;
}

static void check(unsigned differences, bool part, int bit)
{
    const mpd_hls_live_segment row = {
        .program_date_time = ((int64_t)(next_bits() >> 1) << 32) | next_bits(),
        .sequence = next_bits(), .discontinuity = (int32_t)next_bits(),
        .part_index = part ? (int32_t)(next_bits() >> 1) : -1,
        .map = (int32_t)next_bits(), .key = (int32_t)next_bits(),
        .flags = next_bits(), .declared_bitrate_kbps = next_bits()
    };
    mpd_hls_compact_run run = hls_compact_start_run(&row, 0);
    run.sequence = -1;
    run.part_index = ~row.part_index;
    const uint32_t mask = UINT32_C(1) << (bit % 32);
    if (differences & 1)
        run.program_date_time ^= (int64_t)(UINT64_C(1) << bit);
    if (differences & 2)
        run.discontinuity ^= (int32_t)mask;
    if (differences & 4)
        run.map ^= (int32_t)mask;
    if (differences & 8)
        run.key ^= (int32_t)mask;
    if (differences & 16)
        run.flags ^= mask;
    if (differences & 32)
        run.bitrate_kbps ^= mask;
    const unsigned significant = differences & (part ? 31u : 63u);
    if (hls_compact_metadata_matches(&run, &row) != (significant == 0)) {
        fprintf(stderr, "Metadata mismatch for changed fields %u, part %d, bit %d\n", differences, part, bit);
        exit(EXIT_FAILURE);
    }
#if defined(MPD_CORPUS_WORK)
    static const char *const fields[] = {"date", "discontinuity", "map", "key", "flags", "bitrate"};
    const char *reason = significant ? fields[__builtin_ctz(significant)] : part ? "same_part" : "same_segment";
    if (used != 2 || strcmp(observed[0], part ? "part" : "segment") || strcmp(observed[1], reason))
        abort();
    used = 0;
#endif
}

int main(void)
{
    unsigned count = 0;
    for (int seed = 0; seed < 32; ++seed)
        for (int bit = 0; bit < 64; ++bit)
            for (unsigned differences = 0; differences < 64; ++differences)
                for (int part = 0; part < 2; ++part) {
                    check(differences, part, bit);
                    ++count;
                }
    printf("%u HLS run metadata checks passed\n", count);
    return EXIT_SUCCESS;
}
