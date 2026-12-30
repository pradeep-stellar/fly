/* Print CSV header names and row count.
 *   fly script examples/csv_cols.c [file.csv]
 */
#include "fly/script.h"

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "examples/data/people.csv";
    size_t len = 0;
    char *src = fly_script_read_file(path, &len);
    if (src == NULL) {
        fprintf(stderr, "csv_cols: cannot read '%s'\n", path);
        return 1;
    }
    fly_csv_table_t t;
    if (!fly_csv_parse(src, len, ',', 0, &t) || t.row_count == 0) {
        fprintf(stderr, "csv_cols: parse failed\n");
        free(src);
        return 1;
    }
    printf("rows %zu\n", t.row_count > 0 ? t.row_count - 1 : 0);
    for (size_t i = 0; i < t.rows[0].count; i++) puts(t.rows[0].fields[i]);
    fly_csv_free(&t);
    free(src);
    return 0;
}
