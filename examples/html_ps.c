/* Count <p> elements in an HTML file.
 *   fly script examples/html_ps.c [file.html]
 */
#include "fly/script.h"

static lxb_status_t on_p(lxb_dom_node_t *node, lxb_css_selector_specificity_t spec, void *ctx) {
    (void)node;
    (void)spec;
    (*(int *)ctx)++;
    return LXB_STATUS_OK;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "examples/data/sample.html";
    size_t len = 0;
    char *src = fly_script_read_file(path, &len);
    if (src == NULL) {
        fprintf(stderr, "html_ps: cannot read '%s'\n", path);
        return 1;
    }
    lxb_html_document_t *doc = lxb_html_document_create();
    if (doc == NULL || lxb_html_document_parse(doc, (const lxb_char_t *)src, len) != LXB_STATUS_OK) {
        fprintf(stderr, "html_ps: parse failed\n");
        free(src);
        return 1;
    }
    lxb_css_parser_t *parser = lxb_css_parser_create();
    lxb_selectors_t *sel = lxb_selectors_create();
    int n = 0;
    if (parser == NULL || sel == NULL ||
        lxb_css_parser_init(parser, NULL) != LXB_STATUS_OK ||
        lxb_selectors_init(sel) != LXB_STATUS_OK) {
        fprintf(stderr, "html_ps: selector init failed\n");
        free(src);
        return 1;
    }
    lxb_css_selector_list_t *list = lxb_css_selectors_parse(parser, (const lxb_char_t *)"p", 1);
    if (list == NULL ||
        lxb_selectors_find(sel, lxb_dom_interface_node(doc->body), list, on_p, &n) != LXB_STATUS_OK) {
        fprintf(stderr, "html_ps: query failed\n");
        free(src);
        return 1;
    }
    printf("%d\n", n);
    lxb_css_selector_list_destroy_memory(list);
    lxb_selectors_destroy(sel, true);
    lxb_css_parser_destroy(parser, true);
    lxb_html_document_destroy(doc);
    free(src);
    return 0;
}
