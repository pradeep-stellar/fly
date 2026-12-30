/* Print the top-level keys of a JSON object.
 *   fly script examples/json_keys.c [file.json]
 * Default file: examples/data/sample.json
 */
#include "fly/script.h"

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "examples/data/sample.json";
    size_t len = 0;
    char *owned = fly_script_read_file(path, &len);
    if (owned == NULL) {
        fprintf(stderr, "json_keys: cannot read '%s'\n", path);
        return 1;
    }
    const char *src = owned;

    yyjson_doc *doc = yyjson_read(src, len, 0);
    if (doc == NULL) {
        fprintf(stderr, "json_keys: invalid JSON\n");
        free(owned);
        return 1;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        fprintf(stderr, "json_keys: root is not an object\n");
        yyjson_doc_free(doc);
        return 1;
    }

    yyjson_obj_iter iter;
    yyjson_obj_iter_init(root, &iter);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&iter)) != NULL) {
        puts(yyjson_get_str(key));
    }
    yyjson_doc_free(doc);
    free(owned);
    return 0;
}
