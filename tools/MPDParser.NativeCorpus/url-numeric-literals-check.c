#include "mpd-url-numeric.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

static void check_row(const mpd_url_numeric_recipe *initial, const uint8_t *url, size_t length, bool valid)
{
    mpd_url_numeric_recipe recipe;
    memcpy(&recipe, initial, sizeof recipe);
    const bool trained = mpd_url_numeric_next(&recipe, url, length);
    // A failed row must leave the entire trained prefix available to the writer.
    if (trained != valid || (!trained && memcmp(&recipe, initial, sizeof recipe) != 0) ||
        (trained && (recipe.rows != 2 || recipe.rules[0].step != 1 || recipe.rules[0].descending))) {
        fprintf(stderr, "Unexpected numeric URL recipe after case %u, length %zu\n", checks, length);
        exit(EXIT_FAILURE);
    }
    ++checks;
}

// Move the number to either edge or the middle. Changing a trailing
// literal tests rejection after a potential rule update.
static void check_literals(size_t length, size_t field, size_t shift)
{
    uint8_t first[mpd_url_numeric_bytes];
    uint8_t *allocation = malloc(shift + length);
    if (!allocation)
        exit(EXIT_FAILURE);
    uint8_t *row = allocation + shift;
    for (size_t i = 0; i < length; ++i)
        first[i] = (uint8_t)('a' + i % 23);
    first[field] = '1';
    mpd_url_numeric_recipe initial = {0};
    if (!mpd_url_numeric_first(&initial, first, length) || initial.rows != 1 || initial.field_count != 1)
        exit(EXIT_FAILURE);
    memcpy(row, first, length);
    row[field] = '2';
    check_row(&initial, row, length, true);
    check_row(&initial, row, length - 1, false);
    for (size_t i = 0; i < length; ++i) {
        const uint8_t saved = row[i];
        row[i] = 0xff;
        check_row(&initial, row, length, false);
        row[i] = saved;
    }
    free(allocation);
}

int main(void)
{
    for (size_t n = 1; n <= mpd_url_numeric_bytes; ++n) {
        check_literals(n, 0, n % 16);
        check_literals(n, n / 2, (n + 7) % 16);
        check_literals(n, n - 1, (n + 11) % 16);
    }
    printf("%u numeric URL literal checks passed\n", checks);
    return 0;
}
