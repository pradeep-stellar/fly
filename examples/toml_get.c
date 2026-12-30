/* Print a TOML value by dotted key.
 *   fly script examples/toml_get.c [file.toml] [key]
 */
#include "fly/script.h"

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "examples/data/sample.toml";
    const char *key = argc > 2 ? argv[2] : "pkg.name";
    fly_toml_doc_t doc;
    if (fly_toml_parse_file(&doc, path, NULL, 0) != FLY_OK) {
        fprintf(stderr, "toml_get: cannot parse '%s'\n", path);
        return 1;
    }
    const char *s = fly_toml_get_str(&doc, key, NULL);
    if (s != NULL) {
        puts(s);
    } else {
        printf("%lld\n", (long long)fly_toml_get_int(&doc, key, 0));
    }
    fly_toml_destroy(&doc);
    return 0;
}
