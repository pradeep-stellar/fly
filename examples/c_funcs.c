/* List function names in a C file with tree-sitter.
 *   fly script examples/c_funcs.c [file.c]
 */
#include "fly/script.h"

static bool first_ident(TSNode n, const char *src) {
    if (strcmp(ts_node_type(n), "identifier") == 0) {
        uint32_t a = ts_node_start_byte(n), b = ts_node_end_byte(n);
        printf("%.*s\n", (int)(b - a), src + a);
        return true;
    }
    uint32_t nch = ts_node_named_child_count(n);
    for (uint32_t i = 0; i < nch; i++) {
        if (first_ident(ts_node_named_child(n, i), src)) return true;
    }
    return false;
}

static void walk(TSNode n, const char *src) {
    if (strcmp(ts_node_type(n), "function_definition") == 0) {
        uint32_t nch = ts_node_named_child_count(n);
        for (uint32_t i = 0; i < nch; i++) {
            TSNode c = ts_node_named_child(n, i);
            if (strcmp(ts_node_type(c), "function_declarator") == 0) {
                (void)first_ident(c, src);
                break;
            }
        }
        return;
    }
    uint32_t nch = ts_node_named_child_count(n);
    for (uint32_t i = 0; i < nch; i++) walk(ts_node_named_child(n, i), src);
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "examples/data/sample.c";
    size_t len = 0;
    char *src = fly_script_read_file(path, &len);
    if (src == NULL) {
        fprintf(stderr, "c_funcs: cannot read '%s'\n", path);
        return 1;
    }
    TSParser *p = ts_parser_new();
    if (p == NULL || !ts_parser_set_language(p, tree_sitter_c())) {
        fprintf(stderr, "c_funcs: parser init failed\n");
        free(src);
        return 1;
    }
    TSTree *t = ts_parser_parse_string(p, NULL, src, (uint32_t)len);
    if (t == NULL) {
        fprintf(stderr, "c_funcs: parse failed\n");
        ts_parser_delete(p);
        free(src);
        return 1;
    }
    walk(ts_tree_root_node(t), src);
    ts_tree_delete(t);
    ts_parser_delete(p);
    free(src);
    return 0;
}
